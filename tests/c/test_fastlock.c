// SPDX-License-Identifier: MIT
/*
 * AD936x FastLock timed tunes (P4, fastlock.c) against the fake Tick and a
 * fake AD9361 FastLock seam, on the emulator's ad936x context.
 *
 * The fake phy keeps the state the real driver and chip do: the two LOs,
 * eight stored profiles per LO, the pin-control switches, and the RX/TX
 * Fast Lock Setup registers (0x25A/0x29A) behind direct_reg_access. Like
 * the driver, an LO write or a fastlock_recall rewrites the setup register
 * (pin select off unless the pin-control switch is on). A gpio hook on the
 * fake Tick plays CTRL_IN[3:1]: while D1|D0 are set, each GPIO change
 * selects profile gpio[2:0] on both LOs, and the test records the RF
 * frequency it selected and the tick it happened at.
 *
 * Usage: test_fastlock [one <name>]
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <datax/datax.h>
#include <datax/datax_internal.h>

#include "check.h"
#include "fake_tick.h"

#define HZ        100000000ULL
#define MS        (HZ / 1000)
#define US        (HZ / 1000000)

#define F0 2400000000ULL
#define F1 2410000000ULL
#define F2 2420000000ULL
#define F3 2430000000ULL

#define REG_RX 0x25Au
#define REG_TX 0x29Au
#define D0 0x01u
#define D1 0x02u

static void msleep(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

#define WAIT_FOR(cond)                                                       \
	do {                                                                 \
		int w_;                                                      \
		for (w_ = 0; w_ < 3000 && !(cond); w_++)                     \
			msleep(1);                                           \
		CHECK(cond);                                                 \
	} while (0)

/* ---- fake AD9361 FastLock seam --------------------------------------------- */

struct hop { unsigned int code; unsigned long long rx, tx, tick; };

struct fphy {
	pthread_mutex_t mu;
	unsigned long long lo[2];
	unsigned long long prof[2][8];
	unsigned int reg[2];              /* 0x25A, 0x29A */
	unsigned int sel;                 /* direct_reg_access selection */
	int pinctrl[2];
	unsigned int pinsel_ignored;      /* fault: writes setting D1 do not stick */
	unsigned long lo_writes, recalls;
	struct hop hops[64];
	size_t nhops;
};

static int lo_index(const char *attr, const char **rest)
{
	if (!strncmp(attr, "rx_lo/", 6)) {
		*rest = attr + 6;
		return 0;
	}
	if (!strncmp(attr, "tx_lo/", 6)) {
		*rest = attr + 6;
		return 1;
	}
	return -1;
}

static int reg_index(unsigned int reg)
{
	return reg == REG_RX ? 0 : reg == REG_TX ? 1 : -1;
}

/* The driver after an LO write or a recall of profile k (caller holds mu). */
static void driver_rewrites_setup(struct fphy *p, int i, unsigned int k)
{
	p->reg[i] = (k << 5) | D0 | (p->pinctrl[i] ? D1 : 0u);
}

static int fphy_read(void *h, const char *attr, char *buf, size_t len)
{
	struct fphy *p = h;
	const char *rest;
	int i, n = -ENOENT;

	pthread_mutex_lock(&p->mu);
	if (!strcmp(attr, "debug/adi,rx-fastlock-pincontrol-enable"))
		n = snprintf(buf, len, "%d\n", p->pinctrl[0]);
	else if (!strcmp(attr, "debug/adi,tx-fastlock-pincontrol-enable"))
		n = snprintf(buf, len, "%d\n", p->pinctrl[1]);
	else if (!strcmp(attr, "debug/direct_reg_access")) {
		i = reg_index(p->sel);
		n = snprintf(buf, len, "0x%X\n", i < 0 ? 0u : p->reg[i]);
	} else if ((i = lo_index(attr, &rest)) >= 0 && !strcmp(rest, "frequency"))
		n = snprintf(buf, len, "%llu\n", p->lo[i]);
	pthread_mutex_unlock(&p->mu);
	return n;
}

static int fphy_write(void *h, const char *attr, const char *val)
{
	struct fphy *p = h;
	unsigned long long v = strtoull(val, NULL, 0);
	const char *rest;
	int i, ret = 0;

	pthread_mutex_lock(&p->mu);
	if (!strcmp(attr, "debug/adi,rx-fastlock-pincontrol-enable"))
		p->pinctrl[0] = (int)v;
	else if (!strcmp(attr, "debug/adi,tx-fastlock-pincontrol-enable"))
		p->pinctrl[1] = (int)v;
	else if (!strcmp(attr, "debug/direct_reg_access")) {
		unsigned int reg, data;

		if (sscanf(val, "%i %i", (int *)&reg, (int *)&data) == 2) {
			i = reg_index(reg);
			if (i >= 0) {
				if (p->pinsel_ignored)
					data &= ~D1;
				p->reg[i] = data & 0xFFu;
			}
		} else {
			p->sel = (unsigned int)v;
		}
	} else if ((i = lo_index(attr, &rest)) >= 0) {
		if (!strcmp(rest, "frequency")) {
			p->lo[i] = v;
			p->lo_writes++;
			driver_rewrites_setup(p, i, (p->reg[i] >> 5) & 7u);
		} else if (!strcmp(rest, "fastlock_store") && v < 8) {
			p->prof[i][v] = p->lo[i];
		} else if (!strcmp(rest, "fastlock_recall") && v < 8) {
			p->lo[i] = p->prof[i][v];
			p->recalls++;
			driver_rewrites_setup(p, i, (unsigned int)v);
		} else {
			ret = -EINVAL;
		}
	} else {
		ret = -ENOENT;
	}
	pthread_mutex_unlock(&p->mu);
	return ret;
}

static const struct datax_tick_ops fphy_ops = { fphy_read, fphy_write };

/* CTRL_IN[3:1] = gpio_out[2:0] (fake Tick lock held). */
static void ctrl_in(void *user, uint32_t old_gpio, uint32_t new_gpio, uint64_t ticks)
{
	struct fphy *p = user;
	unsigned int code = new_gpio & 7u;

	if ((old_gpio & 7u) == code)
		return;
	pthread_mutex_lock(&p->mu);
	if ((p->reg[0] & (D1 | D0)) == (D1 | D0) && (p->reg[1] & (D1 | D0)) == (D1 | D0) &&
	    p->nhops < sizeof(p->hops) / sizeof(p->hops[0])) {
		p->hops[p->nhops].code = code;
		p->hops[p->nhops].rx = p->prof[0][code];
		p->hops[p->nhops].tx = p->prof[1][code];
		p->hops[p->nhops].tick = ticks;
		p->nhops++;
	}
	pthread_mutex_unlock(&p->mu);
}

static size_t nhops(struct fphy *p)
{
	size_t n;

	pthread_mutex_lock(&p->mu);
	n = p->nhops;
	pthread_mutex_unlock(&p->mu);
	return n;
}

/* ---- fixture ---------------------------------------------------------------- */

struct fx {
	struct datax_context *ctx;
	struct datax_device *dev;
	struct fake_tick *f;
	struct fphy p;
	struct datax_sched *s;
};

static void fx_open(struct fx *x, bool wired, bool create)
{
	const char *uri = getenv("DATAX_TEST_URI");
	struct fake_tick_config cfg = { .tick_hz = HZ, .queue_depth = 16 };

	memset(x, 0, sizeof(*x));
	CHECK(uri != NULL);
	CHECK(pthread_mutex_init(&x->p.mu, NULL) == 0);
	x->p.pinctrl[0] = x->p.pinctrl[1] = 1;   /* the driver's default */
	x->p.lo[0] = x->p.lo[1] = 2450000000ULL;
	x->f = fake_tick_new(&cfg);
	CHECK(x->f != NULL);
	CHECK(fake_tick_add_gpio_hook(x->f, ctrl_in, &x->p) == 0);
	CHECK(datax_context_create_from_uri(uri, &x->ctx) == 0);
	CHECK(datax_context_get_device(x->ctx, 0, &x->dev) == 0);
	CHECK(datax_internal_tick_bind_fake(x->dev, &fake_tick_ops, x->f) == 0);
	CHECK(datax_internal_fastlock_bind_fake(x->dev, &fphy_ops, &x->p, wired) == 0);
	fake_tick_advance(x->f, 1000 * MS);
	if (create)
		CHECK(datax_sched_create(x->dev, &x->s) == 0);
}

static void fx_close(struct fx *x)
{
	datax_sched_destroy(x->s);
	x->s = NULL;
	datax_context_destroy(x->ctx);
	x->ctx = NULL;
	fake_tick_free(x->f);
	pthread_mutex_destroy(&x->p.mu);
}

static const char *lasterr(struct fx *x)
{
	return datax_context_get_last_error(x->ctx);
}

static unsigned long long now(struct fx *x)
{
	return fake_tick_now(x->f);
}

/* Wait for the poller to write n more descriptors, then move time to t. */
static void run_to(struct fx *x, unsigned long base, unsigned long n, unsigned long long t)
{
	WAIT_FOR(fake_tick_access_count(x->f, "command_descriptor", true) >= base + n);
	while (now(x) < t)
		fake_tick_advance(x->f, t - now(x) < MS ? t - now(x) : MS);
	msleep(5);
}

static unsigned long ndesc(struct fx *x)
{
	return fake_tick_access_count(x->f, "command_descriptor", true);
}

static const unsigned long long TABLE4[4] = { F0, F1, F2, F3 };

/* ---- tests ------------------------------------------------------------------ */

/* Staging loads every profile on both LOs, recalls 0, parks CTRL_IN at code
 * 0 and turns pin select on; the capability and the stage limit follow. */
static void test_stage_loads_bank(void)
{
	const struct datax_caps *caps;
	unsigned long long v = 0;
	struct fx x;

	fx_open(&x, true, true);
	caps = datax_device_get_caps(x.dev);
	CHECK(datax_caps_has(caps, DATAX_CAP_FASTLOCK_HOP));
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	for (unsigned int k = 0; k < 4; k++) {
		CHECK(x.p.prof[0][k] == TABLE4[k]);
		CHECK(x.p.prof[1][k] == TABLE4[k]);
	}
	CHECK(x.p.pinctrl[0] == 0 && x.p.pinctrl[1] == 0);
	CHECK(x.p.reg[0] == (D1 | D0) && x.p.reg[1] == (D1 | D0));   /* profile 0 */
	CHECK(x.p.lo[0] == F0 && x.p.lo[1] == F0);                    /* recalled */
	CHECK((fake_tick_gpio(x.f) & 7u) == 0);
	CHECK(datax_caps_get_limit(caps, DATAX_LIMIT_HOP_STAGE_US, &v) == 0 && v == 15);
	fx_close(&x);
}

/* The full table: eight profiles; a ninth entry or a repeat is refused. */
static void test_stage_refusals(void)
{
	unsigned long long nine[9], dup[3] = { F0, F1, F0 };
	struct fx x;

	for (unsigned int i = 0; i < 9; i++)
		nine[i] = F0 + i * 1000000ULL;
	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, nine, 9) == -EINVAL);
	CHECK(strstr(lasterr(&x), "8 FastLock profiles") != NULL);
	CHECK(datax_device_stage_hop_table(x.dev, dup, 3) == -EINVAL);
	CHECK(strstr(lasterr(&x), "listed twice") != NULL);
	CHECK(x.p.lo_writes == 0);
	CHECK(datax_device_stage_hop_table(x.dev, nine, 8) == 0);
	CHECK(x.p.prof[0][7] == nine[7] && x.p.prof[1][7] == nine[7]);
	fx_close(&x);
}

/* A carrier without CTRL_IN routed: no capability, staging is ENOTSUP. */
static void test_not_wired_enotsup(void)
{
	struct fx x;

	fx_open(&x, false, false);
	CHECK(!datax_caps_has(datax_device_get_caps(x.dev), DATAX_CAP_FASTLOCK_HOP));
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == -ENOTSUP);
	CHECK(strstr(lasterr(&x), "not wired to CTRL_IN") != NULL);
	CHECK(x.p.lo_writes == 0 && x.p.pinctrl[0] == 1);
	/* and lines 0-2 stay free for queue_gpio */
	CHECK(datax_sched_create(x.dev, &x.s) == 0);
	CHECK(datax_sched_queue_gpio(x.s, now(&x) + 100 * MS, 0x1, 0x1) > 0);
	fx_close(&x);
}

/* Pin select that does not read back fails the stage; nothing is staged. */
static void test_pin_select_readback(void)
{
	struct fx x;

	fx_open(&x, true, true);
	x.p.pinsel_ignored = 1;
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == -EIO);
	CHECK(strstr(lasterr(&x), "pin select did not turn on") != NULL);
	CHECK(datax_sched_queue_tune(x.s, now(&x) + 100 * MS, 0, F1) == -EINVAL);
	CHECK(strstr(lasterr(&x), "no FastLock table is staged") != NULL);
	x.p.pinsel_ignored = 0;
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	fx_close(&x);
}

/* Each tune is one GPIO write of profile k at its time; RX and TX hop
 * together to the staged frequency. */
static void test_tunes_hop_at_time(void)
{
	static const unsigned long long seq[4] = { F2, F1, F3, F0 };
	unsigned long long t0;
	struct fx x;
	unsigned long w;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	t0 = now(&x) + 100 * MS;
	for (unsigned int i = 0; i < 4; i++)
		CHECK(datax_sched_queue_tune(x.s, t0 + i * 20 * US, i % 2, seq[i]) > 0);
	w = ndesc(&x);
	CHECK(datax_sched_commit(x.s) == 0);
	run_to(&x, w, 4, t0 + 1 * MS);
	CHECK(nhops(&x.p) == 4);
	for (unsigned int i = 0; i < 4; i++) {
		CHECK(x.p.hops[i].rx == seq[i]);
		CHECK(x.p.hops[i].tx == seq[i]);
		CHECK(x.p.hops[i].tick == t0 + i * 20 * US);
	}
	CHECK((fake_tick_gpio(x.f) & 7u) == 0);   /* F0 is profile 0 */
	/* no LO write, no recall behind the scheduler's back */
	CHECK(x.p.reg[0] == (D1 | D0) && x.p.reg[1] == (D1 | D0));
	fx_close(&x);
}

/* Tunes closer than the settle window are refused; the window itself is
 * accepted. */
static void test_tune_spacing(void)
{
	unsigned long long t;
	struct fx x;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	t = now(&x) + 100 * MS;
	CHECK(datax_sched_queue_tune(x.s, t, 0, F1) > 0);
	CHECK(datax_sched_queue_tune(x.s, t + 10 * US, 0, F2) == -EINVAL);
	CHECK(strstr(lasterr(&x), "FastLock settle") != NULL);
	CHECK(datax_sched_queue_tune(x.s, t + 15 * US, 0, F2) > 0);
	fx_close(&x);
}

/* Unstaged frequency, bad channel, and the reserved profile lines. */
static void test_tune_refusals(void)
{
	unsigned long long t;
	struct fx x;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	t = now(&x) + 100 * MS;
	CHECK(datax_sched_queue_tune(x.s, t, 0, 2440000000ULL) == -EINVAL);
	CHECK(strstr(lasterr(&x), "not in the hop table") != NULL);
	CHECK(datax_sched_queue_tune(x.s, t, 99, F1) == -EINVAL);
	CHECK(strstr(lasterr(&x), "out of range") != NULL);
	for (unsigned int b = 0; b < 3; b++)
		CHECK(datax_sched_queue_gpio(x.s, t, 1u << b, 1u << b) == -EINVAL);
	CHECK(strstr(lasterr(&x), "reserved") != NULL);
	CHECK(datax_sched_queue_gpio(x.s, t, 0x8, 0x8) > 0);
	fx_close(&x);
}

/* Spec decision 6: an immediate LO write while staged is -EBUSY and does
 * not touch the phy; a timed set_frequency hops. */
static void test_set_frequency(void)
{
	unsigned long long t;
	unsigned long writes, w;
	struct fx x;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	writes = x.p.lo_writes;
	CHECK(datax_device_set_frequency(x.dev, 0, F1, DATAX_TIME_NOW) == -EBUSY);
	CHECK(strstr(lasterr(&x), "FastLock hop table is staged") != NULL);
	CHECK(x.p.lo_writes == writes);
	t = now(&x) + 100 * MS;
	w = ndesc(&x);
	CHECK(datax_device_set_frequency(x.dev, 1, F3, t) == 0);
	run_to(&x, w, 1, t + MS);
	CHECK(nhops(&x.p) == 1 && x.p.hops[0].rx == F3 && x.p.hops[0].tx == F3);
	CHECK(x.p.hops[0].tick == t);
	fx_close(&x);
}

/* Restaging while tunes are queued is -EBUSY; after a flush it reloads. */
static void test_restage_busy(void)
{
	static const unsigned long long other[2] = { F3, F2 };
	struct fx x;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	CHECK(datax_sched_queue_tune(x.s, now(&x) + 200 * MS, 0, F1) > 0);
	CHECK(datax_sched_commit(x.s) == 0);
	CHECK(datax_device_stage_hop_table(x.dev, other, 2) == -EBUSY);
	CHECK(strstr(lasterr(&x), "flush them first") != NULL);
	CHECK(datax_sched_flush(x.s) == 0);
	CHECK(datax_device_stage_hop_table(x.dev, other, 2) == 0);
	CHECK(x.p.prof[0][0] == F3 && x.p.prof[1][1] == F2);
	CHECK(x.p.lo[0] == F3);                                   /* recall 0 */
	CHECK(x.p.reg[0] == (D1 | D0) && x.p.reg[1] == (D1 | D0));
	CHECK(datax_sched_queue_tune(x.s, now(&x) + 200 * MS, 0, F1) == -EINVAL);
	fx_close(&x);
}

/* Context destroy: pin select off, profile 0, the switches as found. */
static void test_destroy_restores(void)
{
	struct fx x;

	fx_open(&x, true, true);
	CHECK(datax_device_stage_hop_table(x.dev, TABLE4, 4) == 0);
	CHECK(x.p.pinctrl[0] == 0);
	datax_sched_destroy(x.s);
	x.s = NULL;
	datax_context_destroy(x.ctx);
	x.ctx = NULL;
	CHECK(x.p.pinctrl[0] == 1 && x.p.pinctrl[1] == 1);
	CHECK(!(x.p.reg[0] & D1) && !(x.p.reg[1] & D1));
	CHECK(x.p.lo[0] == F0 && x.p.lo[1] == F0);
	fake_tick_free(x.f);
	pthread_mutex_destroy(&x.p.mu);
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*fn)(void); } t[] = {
		{ "stage_loads_bank", test_stage_loads_bank },
		{ "stage_refusals", test_stage_refusals },
		{ "not_wired_enotsup", test_not_wired_enotsup },
		{ "pin_select_readback", test_pin_select_readback },
		{ "tunes_hop_at_time", test_tunes_hop_at_time },
		{ "tune_spacing", test_tune_spacing },
		{ "tune_refusals", test_tune_refusals },
		{ "set_frequency", test_set_frequency },
		{ "restage_busy", test_restage_busy },
		{ "destroy_restores", test_destroy_restores },
	};
	const char *one = argc > 2 && !strcmp(argv[1], "one") ? argv[2] : NULL;

	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		if (one && strcmp(one, t[i].name))
			continue;
		printf("  %s\n", t[i].name);
		fflush(stdout);
		t[i].fn();
	}
	printf("test_fastlock: all ok\n");
	return 0;
}
