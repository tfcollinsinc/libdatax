// SPDX-License-Identifier: MIT
/*
 * datax_device_bind_vrt: the vrt49 framer as a device's RX path
 * (tfcollins/datax_sdk_sdr#13). The sequence is hopcap's lablp bring-up
 * (hopcap.framer.configure, arm_time_base and timebase.TickAligner), run over
 * libiio:
 *
 *   1. bind the UDP receiver first, so a framer enabled later never sends to
 *      a closed port (hopcap#24);
 *   2. framer endpoint: MTU, stream ID, UDP addresses, MACs; apply; read the
 *      destination back;
 *   3. time base: disable, PPS source, clear the sticky status, arm the next
 *      edge with the host's next UTC second, enable strict; wait until it
 *      is LOCKED and the armed second has loaded;
 *   4. Tick on the same edge: wait for the framer's second to change (an
 *      edge just passed), then write the framer's next second N and align
 *      Tick to N * tick_hz on the next PPS (datax_device_set_time_next_pps).
 *      Both PPS consumers share one pulse on this image (tick_pps_gen), so
 *      the two loads land on the same edge unless the writes straddle one,
 *      which the check catches: framer second == device time / tick_hz;
 *   5. stamp conversion: v49_tb_ps_per_sample_q32 and the measured beats per
 *      PPS (v49_tb_pps_period, inside v49_tb_pps_margin of nominal);
 *   6. bind the receiver to the device's RX streams; stream start enables
 *      the framer, stop disables it.
 *
 * The framer is reached through ops of the Tick seam's shape, the libiio
 * ones on the context's vrt49_framer unless a test bound a fake first.
 */
/* getifaddrs and SIOCGIFHWADDR (struct ifreq) are outside POSIX. */
#undef _POSIX_C_SOURCE
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <inttypes.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <iio/iio.h>

#include "error.h"
#include "internal.h"
#include "scheduler.h"
#include "stream_src.h"
#include "tick_ops.h"
#include "vrt.h"

#define SUB "vrt"
#define VRT_DEFAULT_PORT 4991u
#define VRT_DEFAULT_SID 0x01000000u
#define VRT_DEFAULT_BOARD_MAC "02:00:00:00:00:01"
#define TB_MODE_ENABLE 0x1u
#define TB_MODE_STRICT 0x2u
#define TB_LOCKED 2u
#define LOCK_TIMEOUT_MS 6000u        /* a cold time base locks on its second real edge */
#define EDGE_TIMEOUT_MS 3000u
#define ALIGN_ATTEMPTS 3

static void nap_ms(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static unsigned long long ms_since(unsigned long long t0)
{
	return (datax_mono_ns() - t0) / 1000000ULL;
}

static int fr_write(struct datax_device *dev, const char *attr, const char *val)
{
	int ret = dev->vrt_fr_ops->write(dev->vrt_fr_h, attr, val);

	return ret ? datax_error_ret(dev->ctx, -ret, SUB, "framer %s <- %s: %s", attr, val,
				     strerror(-ret)) : 0;
}

static int fr_write_u64(struct datax_device *dev, const char *attr, unsigned long long v)
{
	char b[32];

	snprintf(b, sizeof(b), "%llu", v);
	return fr_write(dev, attr, b);
}

static int fr_read(struct datax_device *dev, const char *attr, char *buf, size_t len)
{
	int ret = dev->vrt_fr_ops->read(dev->vrt_fr_h, attr, buf, len);

	if (ret < 0)
		return datax_error_ret(dev->ctx, -ret, SUB, "framer %s: %s", attr,
				       ret == -ENOENT ? "no such attribute (vrt49 driver too old?)"
						      : strerror(-ret));
	return 0;
}

/* A numeric attribute: the last word (decimal or 0x), as the driver prints
 * some with a label. */
static int fr_read_u64(struct datax_device *dev, const char *attr, unsigned long long *v)
{
	char b[96], *w, *end;
	int ret = fr_read(dev, attr, b, sizeof(b));

	if (ret)
		return ret;
	b[strcspn(b, "\n")] = 0;
	w = strrchr(b, ' ');
	w = w ? w + 1 : b;
	errno = 0;
	*v = strtoull(w, &end, 0);
	if (errno || end == w)
		return datax_error_ret(dev->ctx, EINVAL, SUB, "framer %s: unparsable '%s'", attr, b);
	return 0;
}

/* The MAC of the interface that holds addr: "aa:bb:cc:dd:ee:ff". */
static int local_mac(const char *addr, char *out, size_t len)
{
	struct ifaddrs *ifs, *i;
	struct in_addr want;
	struct ifreq r;
	int fd, ret = -ENODEV;

	if (inet_pton(AF_INET, addr, &want) != 1)
		return -EINVAL;
	if (getifaddrs(&ifs))
		return -errno;
	memset(&r, 0, sizeof(r));
	for (i = ifs; i; i = i->ifa_next) {
		if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET &&
		    ((struct sockaddr_in *)(void *)i->ifa_addr)->sin_addr.s_addr == want.s_addr) {
			snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", i->ifa_name);
			ret = 0;
			break;
		}
	}
	freeifaddrs(ifs);
	if (ret)
		return ret;
	fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -errno;
	ret = ioctl(fd, SIOCGIFHWADDR, &r) ? -errno : 0;
	close(fd);
	if (ret)
		return ret;
	{
		const unsigned char *m = (const unsigned char *)r.ifr_hwaddr.sa_data;

		snprintf(out, len, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4],
			 m[5]);
	}
	return 0;
}

static int program_endpoint(struct datax_device *dev, const struct datax_vrt_config *c,
			    unsigned int port, const char *lmac)
{
	char b[64];
	int ret;

	ret = fr_write(dev, "v49_enable", "0");
	/* Context is the hop controller's (fabric) or absent: never software's;
	 * a framer without software Context has no such attribute. */
	if (!ret)
		(void)dev->vrt_fr_ops->write(dev->vrt_fr_h, "v49_context_enable", "0");
	if (!ret && c->mtu)
		ret = fr_write_u64(dev, "v49_packet_mtu", c->mtu);
	if (!ret) {
		snprintf(b, sizeof(b), "0x%08x", c->stream_id ? c->stream_id : VRT_DEFAULT_SID);
		ret = fr_write(dev, "v49_stream_id", b);
	}
	if (!ret)
		ret = fr_write(dev, "v49_udp_dest_ip", c->local_addr);
	if (!ret)
		ret = fr_write(dev, "v49_udp_source_ip", c->board_addr);
	if (!ret)
		ret = fr_write_u64(dev, "v49_udp_dest_port", port);
	if (!ret)
		ret = fr_write_u64(dev, "v49_udp_source_port", c->board_port ? c->board_port : port);
	if (!ret)
		ret = fr_write(dev, "v49_udp_dest_mac", lmac);
	if (!ret)
		ret = fr_write(dev, "v49_udp_source_mac",
			       c->board_mac ? c->board_mac : VRT_DEFAULT_BOARD_MAC);
	if (!ret)
		ret = fr_write(dev, "v49_udp_apply", "1");
	if (!ret)
		ret = fr_read(dev, "v49_udp_dest_ip", b, sizeof(b));
	if (ret)
		return ret;
	b[strcspn(b, " \n")] = 0;
	if (strcmp(b, c->local_addr))
		return datax_error_ret(dev->ctx, EIO, SUB,
				       "framer destination reads %s after writing %s", b,
				       c->local_addr);
	return 0;
}

/* Step 3: arm the time base and wait for LOCKED with the armed second loaded. */
static int arm_time_base(struct datax_device *dev, const char *pps_source)
{
	unsigned long long armed, st = 0, sec = 0, t0;
	int ret;

	ret = fr_write(dev, "v49_tb_mode", "0");     /* the source is EBUSY while enabled */
	if (!ret && pps_source)
		ret = fr_write(dev, "v49_tb_pps_source", pps_source);
	if (!ret)
		ret = fr_write(dev, "v49_tb_status", "1");   /* clear the resync sticky bit */
	armed = (unsigned long long)time(NULL) + 1;
	if (!ret)
		ret = fr_write_u64(dev, "v49_tb_seconds", armed);
	if (!ret)
		ret = fr_write_u64(dev, "v49_tb_mode", TB_MODE_ENABLE | TB_MODE_STRICT);
	if (ret)
		return ret;
	t0 = datax_mono_ns();
	for (;;) {
		ret = fr_read_u64(dev, "v49_tb_status", &st);
		if (!ret)
			ret = fr_read_u64(dev, "v49_tb_seconds", &sec);
		if (ret)
			return ret;
		/* Loaded: the counter took the armed second (and may have moved on). */
		if ((st & 3) == TB_LOCKED && sec >= armed && sec - armed < 3600)
			return 0;
		if (ms_since(t0) > LOCK_TIMEOUT_MS)
			return datax_error_ret(dev->ctx, ETIMEDOUT, SUB,
					       "framer time base not locked %u ms after arming second %llu "
					       "(status 0x%llx, second %llu): is its PPS source running?",
					       LOCK_TIMEOUT_MS, armed, st, sec);
		nap_ms(20);
	}
}

/* Step 4: framer second N and Tick N * tick_hz on one PPS edge. */
static int align_tick(struct datax_device *dev, unsigned long long tick_hz)
{
	unsigned long long s0, s1, a, b, t, hz, t0;
	enum datax_time_source src;
	int ret;

	ret = fr_read_u64(dev, "v49_tb_seconds", &s0);
	if (ret)
		return ret;
	t0 = datax_mono_ns();
	do {
		if (ms_since(t0) > EDGE_TIMEOUT_MS)
			return datax_error_ret(dev->ctx, ETIMEDOUT, SUB,
					       "no PPS edge on the framer time base within %u ms",
					       EDGE_TIMEOUT_MS);
		nap_ms(1);
		ret = fr_read_u64(dev, "v49_tb_seconds", &s1);
		if (ret)
			return ret;
	} while (s1 == s0);
	/* An edge just passed: the next is about a second away. */
	ret = fr_write_u64(dev, "v49_tb_seconds", s1 + 1);
	if (ret)
		return ret;
	ret = datax_device_set_time_next_pps(dev, (s1 + 1) * tick_hz);
	if (ret)
		return ret;
	ret = datax_device_get_time_source(dev, &src);
	if (ret)
		return ret;
	if (src != DATAX_TIME_PPS_ALIGNED)
		return datax_error_ret(dev->ctx, EIO, SUB,
				       "Tick did not align on a PPS edge (time source %d): the framer "
				       "and Tick must share a PPS", (int)src);
	for (int i = 0; i < ALIGN_ATTEMPTS; i++) {
		ret = fr_read_u64(dev, "v49_tb_seconds", &a);
		if (!ret)
			ret = datax_device_get_time(dev, &t, &hz);
		if (!ret)
			ret = fr_read_u64(dev, "v49_tb_seconds", &b);
		if (ret)
			return ret;
		if (a != b)
			continue;            /* the reads straddled an edge */
		if (a < s1 + 1)
			return datax_error_ret(dev->ctx, EIO, SUB,
					       "framer second %llu < armed %llu after Tick aligned",
					       a, s1 + 1);
		if (t / tick_hz != a)
			return datax_error_ret(dev->ctx, EIO, SUB,
					       "device time %llu is second %llu but the framer reads "
					       "second %llu: the two loads landed on different PPS edges",
					       t, t / tick_hz, a);
		return 0;
	}
	return datax_error_ret(dev->ctx, EIO, SUB,
			       "framer second changed during every one of %d checks",
			       ALIGN_ATTEMPTS);
}

/* Step 5: the stamp conversion parameters, checked. */
static int read_time_params(struct datax_device *dev, unsigned long long *q,
			    unsigned long long *beats)
{
	unsigned long long nominal = 0, margin = 0;
	int ret = fr_read_u64(dev, "v49_tb_ps_per_sample_q32", q);

	if (!ret)
		ret = fr_read_u64(dev, "v49_tb_pps_period", beats);
	if (!ret)
		ret = fr_read_u64(dev, "v49_tb_nominal_sps", &nominal);
	if (!ret)
		ret = fr_read_u64(dev, "v49_tb_pps_margin", &margin);
	if (ret)
		return ret;
	if (!*q || !*beats)
		return datax_error_ret(dev->ctx, EIO, SUB,
				       "framer reports ps_per_sample_q32 %llu, PPS period %llu beats: "
				       "no sample beats or no PPS measured", *q, *beats);
	if ((*beats > nominal ? *beats - nominal : nominal - *beats) > margin)
		return datax_error_ret(dev->ctx, EIO, SUB,
				       "measured %llu beats per PPS, nominal %llu +/- %llu: are all "
				       "RX channels and the RX buffer enabled on the board?",
				       *beats, nominal, margin);
	return 0;
}

int datax_internal_vrt_bind_framer_fake(struct datax_device *dev,
					const struct datax_tick_ops *ops, void *h)
{
	if (!dev || (ops && (!ops->read || !ops->write)))
		return -EINVAL;
	if (dev->vrt)
		return -EBUSY;
	dev->vrt_fr_ops = ops;
	dev->vrt_fr_h = ops ? h : NULL;
	return 0;
}

int datax_device_bind_vrt(struct datax_device *dev, const struct datax_vrt_config *cfg)
{
	struct datax_vrt_rx_config rc = { 0 };
	unsigned long long tick_hz = 0, q = 0, beats = 0;
	struct datax_vrt_rx *v = NULL;
	char lmac[32];
	unsigned int port;
	struct in_addr ia;
	int ret;

	if (!dev)
		return -EINVAL;
	if (!cfg || !cfg->local_addr || !cfg->board_addr ||
	    inet_pton(AF_INET, cfg->local_addr, &ia) != 1 ||
	    inet_pton(AF_INET, cfg->board_addr, &ia) != 1 || cfg->port > 65535 ||
	    cfg->board_port > 65535)
		return datax_error_ret(dev->ctx, EINVAL, SUB,
				       "bind_vrt: needs IPv4 local_addr and board_addr, ports <= 65535");
	if (dev->vrt)
		return datax_error_ret(dev->ctx, EBUSY, SUB, "bind_vrt: already bound");
	if (dev->stream[DATAX_RX])
		return datax_error_ret(dev->ctx, EBUSY, SUB, "bind_vrt: an RX stream exists");
	if (!datax_tick_present(dev))
		return datax_error_ret(dev->ctx, ENOTSUP, SUB,
				       "bind_vrt: no Tick scheduler in this context (VRT stamps are "
				       "converted to Tick time)");
	ret = datax_tick_read_limits(dev, &tick_hz, NULL, NULL);
	if (ret || !tick_hz)
		return datax_error_ret(dev->ctx, ret ? -ret : EIO, SUB, "bind_vrt: Tick rate unreadable");
	if (!dev->vrt_fr_ops) {
		struct iio_device *fr = iio_context_find_device(dev->ctx->iio, DATAX_VRT_FRAMER_NAME);

		if (!fr)
			return datax_error_ret(dev->ctx, ENOTSUP, SUB,
					       "bind_vrt: no %s device in this context",
					       DATAX_VRT_FRAMER_NAME);
		dev->vrt_fr_ops = &datax_tick_iio_ops;
		dev->vrt_fr_h = fr;
	}
	if (cfg->local_mac) {
		snprintf(lmac, sizeof(lmac), "%s", cfg->local_mac);
	} else {
		ret = local_mac(cfg->local_addr, lmac, sizeof(lmac));
		if (ret)
			return datax_error_ret(dev->ctx, -ret, SUB,
					       "bind_vrt: no interface on this host holds %s (%s); give "
					       "local_mac", cfg->local_addr, strerror(-ret));
	}
	port = cfg->port ? cfg->port : VRT_DEFAULT_PORT;

	/* 1. the receiver first */
	rc.bind_addr = cfg->local_addr;
	rc.port = (uint16_t)port;
	rc.match_stream_id = true;
	rc.stream_id = cfg->stream_id ? cfg->stream_id : VRT_DEFAULT_SID;
	rc.timeout_ms = cfg->timeout_ms;
	ret = datax_internal_vrt_rx_create(&rc, &v);
	if (ret)
		return datax_error_ret(dev->ctx, -ret, SUB, "bind_vrt: receiving on %s:%u: %s",
				       cfg->local_addr, port, strerror(-ret));
	/* 2-5 */
	ret = program_endpoint(dev, cfg, port, lmac);
	if (!ret)
		ret = arm_time_base(dev, cfg->pps_source);
	if (!ret)
		ret = align_tick(dev, tick_hz);
	if (!ret)
		ret = read_time_params(dev, &q, &beats);
	if (!ret)
		ret = datax_internal_vrt_rx_set_time(v, q, beats, tick_hz);
	/* 6 */
	if (!ret) {
		datax_vrt_rx_set_framer(v, dev->vrt_fr_ops, dev->vrt_fr_h);
		ret = datax_internal_stream_bind_source(dev, DATAX_RX, &datax_internal_vrt_rx_ops, v);
		if (ret)
			ret = datax_error_ret(dev->ctx, -ret, SUB, "bind_vrt: binding the RX streams");
	}
	if (ret) {
		datax_internal_vrt_rx_free(v);
		return ret;
	}
	dev->vrt = v;
	return 0;
}

int datax_device_unbind_vrt(struct datax_device *dev)
{
	int ret;

	if (!dev)
		return -EINVAL;
	if (!dev->vrt)
		return 0;
	ret = datax_internal_stream_bind_source(dev, DATAX_RX, NULL, NULL);
	if (ret)
		return datax_error_ret(dev->ctx, -ret, SUB, "unbind_vrt: an RX stream exists");
	(void)dev->vrt_fr_ops->write(dev->vrt_fr_h, "v49_enable", "0");
	datax_internal_vrt_rx_free(dev->vrt);
	dev->vrt = NULL;
	return 0;
}

void datax_vrt_free(struct datax_device *dev)
{
	if (!dev || !dev->vrt)
		return;
	(void)dev->vrt_fr_ops->write(dev->vrt_fr_h, "v49_enable", "0");
	datax_internal_vrt_rx_free(dev->vrt);
	dev->vrt = NULL;
}
