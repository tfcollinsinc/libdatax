// SPDX-License-Identifier: MIT
/*
 * AD936x FastLock timed tunes (P4; SDK
 * specs/2026-12-06-libdatax-p4-ad936x-fastlock-design.md, decisions 1-7,
 * confirmed by the owner 2026-12-06).
 *
 * Mechanism (hopcap src/hopcap/fastlock.py, validated on lablp):
 * - Tick gpio_out[2:0] drives AD9361 CTRL_IN[3:1]. With Profile Pin Select
 *   (D1) and Fast Lock Mode Enable (D0) set in 0x25A (RX Fast Lock Setup)
 *   and 0x29A (TX Fast Lock Setup), one 3-bit code selects RX profile k and
 *   TX profile k together (decision 2: RX and TX hop together).
 * - Loading: the driver's pin control off (adi,{rx,tx}-fastlock-pincontrol-
 *   enable = 0) so fastlock_recall writes SPI profile select only; per
 *   profile k the RX LO then fastlock_store k, the TX LO then fastlock_store
 *   k; fastlock_recall 0 on both; 0x25A/0x29A read back as mode enable,
 *   profile 0, pin select off.
 * - Tick parks CTRL_IN at code 0 (the profile just recalled), then D1|D0 are
 *   set by read-modify-write through direct_reg_access and read back.
 * - After that nothing may write an LO or recall a profile: the driver
 *   rewrites the setup registers on either. So an immediate set_frequency
 *   returns -EBUSY while a table is staged (decision 6), and LO readback
 *   proves nothing about a hop (the driver caches what the host wrote).
 *
 * A tune is one Tick GPIO_WRITE (mask 0b111, value k) at its time: pin select
 * is a level, so there is no priming edge and no one-behind pipeline (the
 * FHM's, fhm.c). Tunes are unreported unless the caller marks them
 * (decision 4: on lablp a reported command waits for the previous
 * completion's ack, tick#38).
 *
 * Locks: io (held around every Tick and phy access while a scheduler
 * exists), then fl->lock, then s->lock, then ctx->lock.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <iio/iio.h>

#include <datax/datax.h>
#include <datax/datax_internal.h>

#include "error.h"
#include "fastlock.h"
#include "scheduler.h"
#include "tick_descriptor.h"

#define REG_RX_SETUP 0x25Au
#define REG_TX_SETUP 0x29Au
#define SETUP_MODE_ENABLE 0x01u        /* D0 */
#define SETUP_PIN_SELECT 0x02u         /* D1 */
#define SETUP_PROFILE_SHIFT 5u         /* D7:D5, the SPI-selected profile */
#define SETUP_PROFILE_MASK (0x7u << SETUP_PROFILE_SHIFT)

/* Spacing between consecutive tunes: hopcap measured every hop 2.2-13.4 us
 * after its Tick timestamp on lablp (window 1-15 us). Until the RF-measured
 * settle (REQ-TEST-031, datax_sdk_sdr#12) replaces it, the window's bound. */
#define FASTLOCK_SETTLE_US 15ULL

static const char *const PINCTRL[2] = {
	"debug/adi,rx-fastlock-pincontrol-enable",
	"debug/adi,tx-fastlock-pincontrol-enable",
};
static const char *const LO[2] = { "rx_lo", "tx_lo" };
static const unsigned int SETUP[2] = { REG_RX_SETUP, REG_TX_SETUP };

struct datax_fastlock {
	pthread_mutex_t lock;
	unsigned long long table[DATAX_FASTLOCK_PROFILES];  /* profile k = table[k] */
	size_t n;
	bool staged;                  /* pin select is on (read back) */
	bool saved;                   /* pinctrl[] holds the driver's switches */
	char pinctrl[2][16];
};

/* ---- the phy seam ------------------------------------------------------------- */

static const struct iio_attr *seam_attr(void *h, const char *name)
{
	const char *slash = strchr(name, '/');
	struct iio_channel *ch;
	size_t pre;

	if (!h || !slash)
		return NULL;
	pre = (size_t)(slash - name);
	if (pre == 5 && !strncmp(name, "debug", 5))
		return iio_device_find_debug_attr(h, slash + 1);
	if (pre == 5 && !strncmp(name, "rx_lo", 5))
		ch = iio_device_find_channel(h, "altvoltage0", true);
	else if (pre == 5 && !strncmp(name, "tx_lo", 5))
		ch = iio_device_find_channel(h, "altvoltage1", true);
	else
		return NULL;
	return ch ? iio_channel_find_attr(ch, slash + 1) : NULL;
}

static int iio_fl_read(void *h, const char *attr, char *buf, size_t len)
{
	const struct iio_attr *a;
	ssize_t n;

	if (!h || !attr || !buf || !len)
		return -EINVAL;
	a = seam_attr(h, attr);
	if (!a)
		return -ENOENT;
	n = iio_attr_read_raw(a, buf, len - 1);
	if (n < 0)
		return (int)n;
	if ((size_t)n > len - 1)
		n = (ssize_t)(len - 1);
	buf[n] = '\0';
	return (int)n;
}

static int iio_fl_write(void *h, const char *attr, const char *val)
{
	const struct iio_attr *a;
	ssize_t n;

	if (!h || !attr || !val)
		return -EINVAL;
	a = seam_attr(h, attr);
	if (!a)
		return -ENOENT;
	n = iio_attr_write_string(a, val);
	return n < 0 ? (int)n : 0;
}

const struct datax_tick_ops datax_fastlock_iio_ops = { iio_fl_read, iio_fl_write };

/* Carriers whose Tick image routes gpio_out[2:0] to CTRL_IN[3:1] (decision
 * 7). Matched against the context's hw_carrier attribute. */
static const char *const WIRED_CARRIERS[] = {
	"ADRV9361-Z7035",   /* hopcap adrv9361 image on ADRV1CRR-FMC (lablp) */
};

bool datax_fastlock_carrier_wired(const char *hw_carrier)
{
	if (!hw_carrier)
		return false;
	for (size_t i = 0; i < sizeof(WIRED_CARRIERS) / sizeof(WIRED_CARRIERS[0]); i++)
		if (strstr(hw_carrier, WIRED_CARRIERS[i]))
			return true;
	return false;
}

int datax_fastlock_bind(struct datax_device *dev, const struct datax_tick_ops *ops, void *h,
			bool wired)
{
	bool busy;

	if (!dev || (ops && (!ops->read || !ops->write)))
		return -EINVAL;
	pthread_mutex_lock(&dev->ctx->lock);
	busy = dev->sched != NULL;
	pthread_mutex_unlock(&dev->ctx->lock);
	if (busy)
		return -EBUSY;
	dev->fl_ops = ops;
	dev->fl_h = ops ? h : NULL;
	dev->caps.fl_wired = ops && wired;
	datax_caps_fastlock_rebound(dev);
	return 0;
}

int datax_internal_fastlock_bind_fake(struct datax_device *dev,
				      const struct datax_tick_ops *ops, void *h, bool wired)
{
	int ret = datax_fastlock_bind(dev, ops, h, wired);

	if (ret == -EBUSY)
		return datax_error_ret(dev->ctx, EBUSY, "fastlock",
				       "fastlock_bind_fake: the device has a scheduler; destroy "
				       "it first");
	if (ret && dev)
		return datax_error_ret(dev->ctx, -ret, "fastlock",
				       "fastlock_bind_fake: ops need read and write");
	return ret;
}

static int phy_write(const struct datax_device *dev, const char *attr, const char *val)
{
	return dev->fl_ops ? dev->fl_ops->write(dev->fl_h, attr, val) : -ENODEV;
}

static int phy_read(const struct datax_device *dev, const char *attr, char *buf, size_t len)
{
	return dev->fl_ops ? dev->fl_ops->read(dev->fl_h, attr, buf, len) : -ENODEV;
}

static int phy_write_ull(const struct datax_device *dev, const char *lo, const char *attr,
			 unsigned long long v)
{
	char name[64], val[32];

	snprintf(name, sizeof(name), "%s/%s", lo, attr);
	snprintf(val, sizeof(val), "%llu", v);
	return phy_write(dev, name, val);
}

/* AD9361 register through the PHY's direct_reg_access: writing the address
 * selects it, reading returns its value (iio core: "0x%X" or decimal). */
static int reg_read(const struct datax_device *dev, unsigned int reg, unsigned int *v)
{
	char buf[32], *end;
	unsigned long r;
	int ret;

	snprintf(buf, sizeof(buf), "0x%X", reg);
	ret = phy_write(dev, "debug/direct_reg_access", buf);
	if (ret)
		return ret;
	ret = phy_read(dev, "debug/direct_reg_access", buf, sizeof(buf));
	if (ret < 0)
		return ret;
	errno = 0;
	r = strtoul(buf, &end, 0);
	if (errno || end == buf || r > 0xFF)
		return -EINVAL;
	*v = (unsigned int)r;
	return 0;
}

static int reg_write(const struct datax_device *dev, unsigned int reg, unsigned int v)
{
	char buf[32];

	snprintf(buf, sizeof(buf), "0x%X 0x%X", reg, v);
	return phy_write(dev, "debug/direct_reg_access", buf);
}

/* Set and clear bits in both setup registers; read each back. 0, -EIO when
 * the readback does not hold the change (other bits must be kept), or the
 * access error. */
static int setup_update(const struct datax_device *dev, unsigned int set, unsigned int clear)
{
	for (unsigned int i = 0; i < 2; i++) {
		unsigned int before, after, want;
		int ret = reg_read(dev, SETUP[i], &before);

		if (ret)
			return ret;
		want = (before & ~clear) | set;
		ret = reg_write(dev, SETUP[i], want);
		if (!ret)
			ret = reg_read(dev, SETUP[i], &after);
		if (ret)
			return ret;
		if (after != want)
			return -EIO;
	}
	return 0;
}

/* ---- state -------------------------------------------------------------------- */

static struct datax_fastlock *fl_get(struct datax_device *dev, bool create)
{
	struct datax_fastlock *m;

	pthread_mutex_lock(&dev->ctx->lock);
	m = dev->fastlock;
	if (!m && create) {
		m = calloc(1, sizeof(*m));
		if (m && pthread_mutex_init(&m->lock, NULL)) {
			free(m);
			m = NULL;
		}
		dev->fastlock = m;
	}
	pthread_mutex_unlock(&dev->ctx->lock);
	return m;
}

bool datax_fastlock_staged(const struct datax_device *dev)
{
	struct datax_fastlock *m = dev ? dev->fastlock : NULL;
	bool on;

	if (!m)
		return false;
	pthread_mutex_lock(&m->lock);
	on = m->staged;
	pthread_mutex_unlock(&m->lock);
	return on;
}

/* Tunes of this table still in the scheduler (queued, committed or written
 * and not yet due). Caller holds m->lock. */
static size_t outstanding(struct datax_sched *s, const struct datax_fastlock *m)
{
	size_t n = 0;

	if (!s)
		return 0;
	pthread_mutex_lock(&s->lock);
	for (size_t i = 0; i < s->ncmds; i++)
		n += s->cmds[i].user == m && s->cmds[i].state != CMD_DONE;
	pthread_mutex_unlock(&s->lock);
	return n;
}

static int index_of(const struct datax_fastlock *m, unsigned long long hz)
{
	for (size_t k = 0; k < m->n; k++)
		if (m->table[k] == hz)
			return (int)k;
	return -1;
}

/* Pin select off and profile 0 recalled: the driver's own state again.
 * Caller holds m->lock (and io when a scheduler exists). */
static int unstage(struct datax_device *dev, struct datax_fastlock *m)
{
	int ret = setup_update(dev, 0, SETUP_PIN_SELECT);

	m->staged = false;
	return ret;
}

/* ---- stage_hop_table ---------------------------------------------------------- */

static int load_bank(struct datax_device *dev, struct datax_fastlock *m,
		     const unsigned long long *freqs, size_t n)
{
	char buf[16];
	int ret;

	/* The driver's switches as found, once: restored at context destroy. */
	if (!m->saved) {
		for (unsigned int i = 0; i < 2; i++) {
			ret = phy_read(dev, PINCTRL[i], buf, sizeof(buf));
			if (ret < 0)
				return datax_error_ret(dev->ctx, -ret, "fastlock",
						       "stage_hop_table: reading %s failed (%d)",
						       PINCTRL[i] + 6, ret);
			buf[strcspn(buf, "\r\n")] = '\0';
			snprintf(m->pinctrl[i], sizeof(m->pinctrl[i]), "%s", buf);
		}
		m->saved = true;
	}
	for (unsigned int i = 0; i < 2; i++) {
		ret = phy_write(dev, PINCTRL[i], "0");
		if (ret)
			return datax_error_ret(dev->ctx, -ret, "fastlock",
					       "stage_hop_table: writing %s failed (%d)",
					       PINCTRL[i] + 6, ret);
	}
	for (size_t k = 0; k < n; k++)
		for (unsigned int i = 0; i < 2; i++) {
			ret = phy_write_ull(dev, LO[i], "frequency", freqs[k]);
			if (!ret)
				ret = phy_write_ull(dev, LO[i], "fastlock_store", k);
			if (ret)
				return datax_error_ret(dev->ctx, -ret, "fastlock",
						       "stage_hop_table: storing %llu Hz as %s "
						       "profile %zu failed (%d)", freqs[k], LO[i], k,
						       ret);
		}
	for (unsigned int i = 0; i < 2; i++) {
		unsigned int v = 0;

		ret = phy_write_ull(dev, LO[i], "fastlock_recall", 0);
		if (ret)
			return datax_error_ret(dev->ctx, -ret, "fastlock",
					       "stage_hop_table: %s fastlock_recall 0 failed (%d)",
					       LO[i], ret);
		ret = reg_read(dev, SETUP[i], &v);
		if (ret)
			return datax_error_ret(dev->ctx, -ret, "fastlock",
					       "stage_hop_table: reading register 0x%X failed (%d)",
					       SETUP[i], ret);
		if (!(v & SETUP_MODE_ENABLE) || (v & SETUP_PIN_SELECT) ||
		    (v & SETUP_PROFILE_MASK))
			return datax_error_ret(dev->ctx, EIO, "fastlock",
					       "stage_hop_table: after recall 0, register 0x%X = "
					       "0x%02X (expected Fast Lock Mode Enable, profile 0, "
					       "pin select off)", SETUP[i], v);
	}
	return 0;
}

int datax_fastlock_stage(struct datax_device *dev, const unsigned long long *freqs_hz,
			 size_t count)
{
	struct datax_fastlock *m;
	struct datax_sched *s;
	struct datax_io_hold h;
	size_t busy;
	int ret;

	if (!freqs_hz || !count)
		return datax_error_ret(dev->ctx, EINVAL, "fastlock", "stage_hop_table: empty table");
	if (count > DATAX_FASTLOCK_PROFILES)
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "stage_hop_table: %zu entries exceed the %u FastLock profiles",
				       count, DATAX_FASTLOCK_PROFILES);
	for (size_t i = 0; i < count; i++)
		for (size_t k = 0; k < i; k++)
			if (freqs_hz[k] == freqs_hz[i])
				return datax_error_ret(dev->ctx, EINVAL, "fastlock",
						       "stage_hop_table: %llu Hz is listed twice "
						       "(each entry is one profile)", freqs_hz[i]);
	if (!datax_tick_present(dev))
		return datax_error_ret(dev->ctx, ENOTSUP, "fastlock",
				       "no Tick scheduler in this context (it selects the profiles)");
	if (!dev->fl_ops || !dev->caps.fl_attrs)
		return datax_error_ret(dev->ctx, ENOTSUP, "fastlock",
				       "stage_hop_table: ad9361-phy has no FastLock attributes");
	if (!dev->caps.fl_wired)
		return datax_error_ret(dev->ctx, ENOTSUP, "fastlock",
				       "stage_hop_table: Tick's GPIO is not wired to CTRL_IN on "
				       "this board (no FastLock hops)");
	m = fl_get(dev, true);
	if (!m)
		return datax_error_ret(dev->ctx, ENOMEM, "fastlock", "out of memory");

	s = datax_device_sched_get(dev);
	if (s && datax_sched_holds_io(s)) {
		datax_sched_put(s);
		return datax_error_ret(dev->ctx, EDEADLK, "fastlock",
				       "stage_hop_table from a scheduler hook would deadlock");
	}
	if (s)
		datax_sched_io_lock(s, &h);
	pthread_mutex_lock(&m->lock);
	busy = outstanding(s, m);
	if (busy) {
		ret = datax_error_ret(dev->ctx, EBUSY, "fastlock",
				      "stage_hop_table: %zu timed tunes are queued; flush them first",
				      busy);
		goto out;
	}
	if (m->staged) {
		ret = unstage(dev, m);
		if (ret) {
			ret = datax_error_ret(dev->ctx, -ret, "fastlock",
					      "stage_hop_table: turning pin select off failed (%d)",
					      ret);
			goto out;
		}
	}
	m->n = 0;
	ret = load_bank(dev, m, freqs_hz, count);
	if (ret)
		goto out;
	/* CTRL_IN at code 0, the profile just recalled, before pin select. */
	ret = datax_tick_gpio_now(dev, s, DATAX_FASTLOCK_LINES, 0);
	if (ret) {
		ret = datax_error_ret(dev->ctx, -ret, "fastlock",
				      "stage_hop_table: parking CTRL_IN at code 0 failed (%d)", ret);
		goto out;
	}
	ret = setup_update(dev, SETUP_PIN_SELECT | SETUP_MODE_ENABLE, 0);
	if (ret) {
		ret = datax_error_ret(dev->ctx, ret == -EIO ? EIO : -ret, "fastlock",
				      "stage_hop_table: profile pin select did not turn on in "
				      "0x%X/0x%X (%d)", REG_RX_SETUP, REG_TX_SETUP, ret);
		goto out;
	}
	memcpy(m->table, freqs_hz, count * sizeof(freqs_hz[0]));
	m->n = count;
	m->staged = true;
	pthread_mutex_lock(&dev->ctx->lock);
	dev->caps.limits[DATAX_LIMIT_HOP_STAGE_US] = FASTLOCK_SETTLE_US;
	dev->caps.measured |= 1u << DATAX_LIMIT_HOP_STAGE_US;
	pthread_mutex_unlock(&dev->ctx->lock);
	ret = 0;
out:
	pthread_mutex_unlock(&m->lock);
	if (s)
		datax_sched_io_unlock(s, &h);
	datax_sched_put(s);
	return ret;
}

/* ---- queue_tune --------------------------------------------------------------- */

/* Channel and table; *k is the profile. */
static int check_tune(struct datax_device *dev, unsigned int ch, unsigned long long hz,
		      const char *verb, int *k)
{
	struct datax_fastlock *m;
	bool staged = false;

	if (ch >= dev->rx_channels + dev->tx_channels)
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "%s: channel %u out of range (device has %u)", verb, ch,
				       dev->rx_channels + dev->tx_channels);
	*k = -1;
	if (!datax_tick_present(dev) || !dev->fl_ops || !dev->caps.fl_attrs ||
	    !dev->caps.fl_wired)
		return datax_error_ret(dev->ctx, ENOTSUP, "fastlock",
				       "%s: no FastLock hops on this device (%s)", verb,
				       !datax_tick_present(dev) ? "no Tick scheduler" :
				       dev->caps.fl_wired ? "ad9361-phy has no FastLock attributes" :
				       "Tick's GPIO is not wired to CTRL_IN on this board");
	m = fl_get(dev, false);
	if (m) {
		pthread_mutex_lock(&m->lock);
		staged = m->staged;
		*k = index_of(m, hz);
		pthread_mutex_unlock(&m->lock);
	}
	if (!staged)
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "%s: no FastLock table is staged (stage_hop_table first)",
				       verb);
	if (*k < 0)
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "%s: frequency not staged: %llu Hz is not in the hop table "
				       "(stage_hop_table first)", verb, hz);
	return 0;
}

static long queue_tune(struct datax_sched *s, datax_time when, unsigned int ch,
		       unsigned long long hz, const char *verb)
{
	struct datax_device *dev = s->dev;
	unsigned long long tick_hz = dev->caps.limits[DATAX_LIMIT_TICK_HZ];
	unsigned long long gap = tick_hz ? (FASTLOCK_SETTLE_US * tick_hz + 999999ULL) / 1000000ULL
					 : 0;
	struct datax_sched_cmd_spec spec = {
		.when = when,
		.command_id = DATAX_TICK_COMMAND_ID_GPIO_WRITE,
		.target_id = DATAX_TICK_TARGET_FAMILY_GPIO,
	};
	struct datax_fastlock *m;
	unsigned long long near = 0;
	bool close = false;
	long seq;
	int k, ret;

	ret = check_tune(dev, ch, hz, verb, &k);
	if (ret)
		return ret;
	m = fl_get(dev, false);
	pthread_mutex_lock(&m->lock);
	/* The table may have been restaged since check_tune. */
	k = m->staged ? index_of(m, hz) : -1;
	if (k < 0) {
		pthread_mutex_unlock(&m->lock);
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "%s: the hop table changed; %llu Hz is not staged", verb, hz);
	}
	pthread_mutex_lock(&s->lock);
	for (size_t i = 0; i < s->ncmds && !close; i++) {
		const struct sched_cmd *c = &s->cmds[i];

		if (c->user != m || c->state == CMD_DONE)
			continue;
		near = c->api_ts;
		close = (when > near ? when - near : near - when) < gap;
	}
	pthread_mutex_unlock(&s->lock);
	if (close) {
		pthread_mutex_unlock(&m->lock);
		return datax_error_ret(dev->ctx, EINVAL, "fastlock",
				       "%s: tune at %llu is closer than %llu us to the tune at %llu "
				       "(FastLock settle)", verb, (unsigned long long)when,
				       FASTLOCK_SETTLE_US, near);
	}
	spec.args[0] = DATAX_FASTLOCK_LINES;
	spec.args[1] = (uint32_t)k;
	spec.user = m;
	seq = datax_sched_enqueue(s, &spec);
	pthread_mutex_unlock(&m->lock);
	return seq;
}

long datax_fastlock_queue_tune(struct datax_sched *s, datax_time when, unsigned int ch,
			       unsigned long long hz)
{
	return queue_tune(s, when, ch, hz, "queue_tune");
}

/* ---- timed set_frequency ------------------------------------------------------ */

int datax_fastlock_timed_set_frequency(struct datax_device *dev, unsigned int ch,
				       unsigned long long hz, datax_time when)
{
	struct datax_sched *s, *made = NULL;
	size_t nb = 0;
	long seq;
	int k, ret;

	/* Validate first: a refused call must not leave a scheduler behind. */
	ret = check_tune(dev, ch, hz, "set_frequency", &k);
	if (ret)
		return ret;
	s = datax_device_sched_get(dev);
	if (!s) {
		ret = datax_sched_create(dev, &made);
		if (ret && ret != -EBUSY)
			return ret;
		s = datax_device_sched_get(dev);
		if (!s)
			return datax_error_ret(dev->ctx, EAGAIN, "fastlock",
					       "set_frequency: the device's scheduler went away");
	}
	if (datax_sched_holds_io(s)) {
		datax_sched_put(s);
		return datax_error_ret(dev->ctx, EDEADLK, "fastlock",
				       "set_frequency from a scheduler hook would deadlock");
	}
	/* Committing would also commit the caller's own uncommitted batch. */
	pthread_mutex_lock(&s->lock);
	for (size_t i = 0; i < s->ncmds; i++)
		nb += s->cmds[i].state == CMD_BUILD;
	pthread_mutex_unlock(&s->lock);
	if (nb) {
		datax_sched_put(s);
		return datax_error_ret(dev->ctx, EBUSY, "fastlock",
				       "set_frequency: the device's scheduler has %zu uncommitted "
				       "commands; use datax_sched_queue_tune and commit", nb);
	}
	seq = queue_tune(s, when, ch, hz, "set_frequency");
	ret = seq < 0 ? (int)seq : datax_sched_commit(s);
	datax_sched_put(s);
	return ret;
}

/* ---- teardown ----------------------------------------------------------------- */

void datax_fastlock_free(struct datax_device *dev)
{
	struct datax_fastlock *m;

	if (!dev || !dev->fastlock)
		return;
	m = dev->fastlock;
	/* After the scheduler was destroyed (its queue flushed). Best effort:
	 * pin select off, profile 0, the driver's switches as found. */
	if (m->staged) {
		(void)unstage(dev, m);
		for (unsigned int i = 0; i < 2; i++)
			(void)phy_write_ull(dev, LO[i], "fastlock_recall", 0);
	}
	for (unsigned int i = 0; m->saved && i < 2; i++)
		(void)phy_write(dev, PINCTRL[i], m->pinctrl[i]);
	pthread_mutex_destroy(&m->lock);
	free(m);
	dev->fastlock = NULL;
}
