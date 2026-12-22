// SPDX-License-Identifier: MIT
/*
 * datax_device_bind_vrt (src/vrt_bind.c) on the emulated ad936x with a fake
 * Tick and a fake vrt49 framer that share one PPS: a thread plays the pulse
 * (one "second" every EDGE_MS of wall time), advancing Tick by a second of
 * ticks and feeding both PPS consumers on the same edge, as tick_pps_gen does
 * on hopcap's adrv9361 image.
 *
 *   test_vrt_bind              (under emu.sh, DATAX_TEST_URI set)
 *   test_vrt_bind one <name>
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <datax/datax.h>
#include <datax/datax_internal.h>

#include "check.h"
#include "fake_tick.h"
#include "tick_ops.h"

#define HZ 50000000ull          /* Tick */
#define NOMINAL 1000ull         /* sample beats per second (nominal) */
#define PERIOD 1002ull          /* measured beats per PPS */
#define MARGIN 10ull
#define Q32 (1000000000ull << 32)   /* 1 ms per beat, in ps (Q32) */
#define SID 0x01000000u
#define EDGE_MS 150

/* ---- the fake framer ----------------------------------------------------------- */

struct fake_framer {
	pthread_mutex_t m;
	char dest_ip[32], src_ip[32], dest_mac[32], src_mac[32], pps_source[16];
	unsigned long long dest_port, src_port, mtu, sid, mode, status, cur, pending, edges;
	unsigned long long period, nominal, margin;
	bool pending_set, enabled, applied, has_period;
	int writes_enable;
};

static void ff_init(struct fake_framer *x)
{
	memset(x, 0, sizeof(*x));
	pthread_mutex_init(&x->m, NULL);
	x->period = PERIOD;
	x->nominal = NOMINAL;
	x->margin = MARGIN;
	x->has_period = true;
	x->mtu = 1024;
	snprintf(x->pps_source, sizeof(x->pps_source), "disabled");
}

static void ff_edge(struct fake_framer *x)
{
	pthread_mutex_lock(&x->m);
	if (x->mode & 1) {
		if (x->pending_set) {
			x->cur = x->pending;
			x->pending_set = false;
		} else {
			x->cur++;
		}
		if (++x->edges >= 2)
			x->status = (x->status & ~3ull) | 2;   /* LOCKED */
	}
	pthread_mutex_unlock(&x->m);
}

static int ff_read(void *h, const char *a, char *buf, size_t len)
{
	struct fake_framer *x = h;
	int n = -ENOENT;

	pthread_mutex_lock(&x->m);
#define U(name, v) else if (!strcmp(a, name)) n = snprintf(buf, len, "%llu\n", (unsigned long long)(v))
#define S(name, v) else if (!strcmp(a, name)) n = snprintf(buf, len, "%s\n", v)
	if (0) {}
	S("v49_udp_dest_ip", x->dest_ip);
	S("v49_udp_dest_mac", x->dest_mac);
	U("v49_tb_seconds", x->cur);
	U("v49_tb_status", x->status);
	U("v49_tb_mode", x->mode);
	U("v49_tb_ps_per_sample_q32", Q32);
	U("v49_tb_nominal_sps", x->nominal);
	U("v49_tb_pps_margin", x->margin);
	else if (!strcmp(a, "v49_tb_pps_period") && x->has_period)
		n = snprintf(buf, len, "%llu\n", x->period);
	U("v49_enable", x->enabled);
#undef U
#undef S
	pthread_mutex_unlock(&x->m);
	return n;
}

static int ff_write(void *h, const char *a, const char *v)
{
	struct fake_framer *x = h;
	unsigned long long u = strtoull(v, NULL, 0);
	int ret = 0;

	pthread_mutex_lock(&x->m);
	if (!strcmp(a, "v49_enable")) {
		x->enabled = u != 0;
		x->writes_enable++;
	} else if (!strcmp(a, "v49_context_enable")) {
		ret = -ENOENT;                      /* no software Context on this image */
	} else if (!strcmp(a, "v49_packet_mtu")) {
		x->mtu = u;
	} else if (!strcmp(a, "v49_stream_id")) {
		x->sid = u;
	} else if (!strcmp(a, "v49_udp_dest_ip")) {
		snprintf(x->dest_ip, sizeof(x->dest_ip), "%s", v);
	} else if (!strcmp(a, "v49_udp_source_ip")) {
		snprintf(x->src_ip, sizeof(x->src_ip), "%s", v);
	} else if (!strcmp(a, "v49_udp_dest_port")) {
		x->dest_port = u;
	} else if (!strcmp(a, "v49_udp_source_port")) {
		x->src_port = u;
	} else if (!strcmp(a, "v49_udp_dest_mac")) {
		snprintf(x->dest_mac, sizeof(x->dest_mac), "%s", v);
	} else if (!strcmp(a, "v49_udp_source_mac")) {
		snprintf(x->src_mac, sizeof(x->src_mac), "%s", v);
	} else if (!strcmp(a, "v49_udp_apply")) {
		x->applied = true;
	} else if (!strcmp(a, "v49_tb_mode")) {
		if (!(u & 1))
			x->edges = 0, x->status &= ~3ull;
		x->mode = u;
	} else if (!strcmp(a, "v49_tb_pps_source")) {
		if (x->mode & 1)
			ret = -EBUSY;
		else
			snprintf(x->pps_source, sizeof(x->pps_source), "%s", v);
	} else if (!strcmp(a, "v49_tb_status")) {
		x->status &= ~0x10ull;
	} else if (!strcmp(a, "v49_tb_seconds")) {
		x->pending = u;
		x->pending_set = true;
	} else {
		ret = -ENOENT;
	}
	pthread_mutex_unlock(&x->m);
	return ret;
}

static const struct datax_tick_ops ff_ops = { ff_read, ff_write };

/* ---- the shared PPS ------------------------------------------------------------ */

struct fx {
	struct fake_tick *f;
	struct fake_framer fr;
	struct datax_context *ctx;
	struct datax_device *dev;
	pthread_t pps;
	atomic_bool stop, pps_on;
};

static void msleep(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };

	nanosleep(&ts, NULL);
}

static void *pps_thread(void *p)
{
	struct fx *x = p;

	while (!atomic_load(&x->stop)) {
		msleep(EDGE_MS);
		if (!atomic_load(&x->pps_on))
			continue;
		/* One second of Tick time, then the edge for both consumers. */
		fake_tick_advance(x->f, HZ);
		fake_tick_pps_edge(x->f);
		ff_edge(&x->fr);
	}
	return NULL;
}

static void fx_open(struct fx *x)
{
	const char *uri = getenv("DATAX_TEST_URI");
	struct fake_tick_config cfg = { .tick_hz = HZ };

	memset(x, 0, sizeof(*x));
	CHECK(uri != NULL);
	x->f = fake_tick_new(&cfg);
	CHECK(x->f != NULL);
	ff_init(&x->fr);
	CHECK(datax_context_create_from_uri(uri, &x->ctx) == 0);
	CHECK(datax_context_get_device(x->ctx, 0, &x->dev) == 0);
	CHECK(datax_internal_tick_bind_fake(x->dev, &fake_tick_ops, x->f) == 0);
	CHECK(datax_internal_vrt_bind_framer_fake(x->dev, &ff_ops, &x->fr) == 0);
	fake_tick_advance(x->f, 123456789);           /* not on a second */
	atomic_store(&x->pps_on, true);
	CHECK(pthread_create(&x->pps, NULL, pps_thread, x) == 0);
}

static void fx_close(struct fx *x)
{
	atomic_store(&x->stop, true);
	pthread_join(x->pps, NULL);
	datax_context_destroy(x->ctx);
	fake_tick_free(x->f);
	pthread_mutex_destroy(&x->fr.m);
}

static int free_port(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof(a);
	int fd = socket(AF_INET, SOCK_DGRAM, 0), p;

	CHECK(fd >= 0);
	CHECK(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
	CHECK(getsockname(fd, (struct sockaddr *)&a, &al) == 0);
	p = ntohs(a.sin_port);
	close(fd);
	return p;
}

static struct datax_vrt_config cfg_for(int port)
{
	struct datax_vrt_config c = {
		.local_addr = "127.0.0.1", .port = (unsigned int)port,
		.local_mac = "68:05:ca:00:00:01", .board_addr = "192.0.2.211",
		.pps_source = "tick", .mtu = 1024, .timeout_ms = 500,
	};

	return c;
}

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

/* An IF Data packet of n frames whose first sample is beat k of second sec. */
static void send_pkt(int fd, int port, unsigned int count, uint32_t sec, uint64_t k,
		     unsigned int n)
{
	uint8_t pkt[28 + 4 * 256];
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
				  .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	uint64_t frac = k * (Q32 >> 32);     /* floor(k * q / 2^32), exact here */

	CHECK(n <= 256);
	put32(pkt, 1u << 28 | 1u << 27 | 1u << 22 | 2u << 20 | (count & 0xf) << 16 | (7 + n));
	put32(pkt + 4, SID);
	put32(pkt + 8, 0x00a0c6);
	put32(pkt + 12, 0xadc00010);
	put32(pkt + 16, sec);
	put32(pkt + 20, (uint32_t)(frac >> 32));
	put32(pkt + 24, (uint32_t)frac);
	memset(pkt + 28, 0, 4 * n);
	CHECK(sendto(fd, pkt, 28 + 4 * n, 0, (struct sockaddr *)&to, sizeof(to)) ==
	      (ssize_t)(28 + 4 * n));
}

/* ---- tests ----------------------------------------------------------------------- */

static void test_bind_aligns_and_times_blocks(void)
{
	struct datax_stream_config sc = { .direction = DATAX_RX, .channel_mask = 0x1,
					  .block_samples = 100, .block_count = 4 };
	static int16_t buf[2 * 100];
	struct datax_block_info info;
	enum datax_time_source src;
	unsigned long long t, hz, sec, want;
	struct datax_stream *s;
	struct fx x;
	int port = free_port(), fd;
	struct datax_vrt_config c = cfg_for(port);

	fx_open(&x);
	if (datax_device_bind_vrt(x.dev, &c)) {
		fprintf(stderr, "bind: %s\n", datax_context_get_last_error(x.ctx));
		exit(1);
	}
	/* the endpoint and time base as hopcap programs them */
	CHECK(!strcmp(x.fr.dest_ip, "127.0.0.1") && !strcmp(x.fr.src_ip, "192.0.2.211"));
	CHECK(!strcmp(x.fr.dest_mac, "68:05:ca:00:00:01"));
	CHECK(!strcmp(x.fr.src_mac, "02:00:00:00:00:01"));
	CHECK(x.fr.dest_port == (unsigned long long)port && x.fr.src_port == x.fr.dest_port);
	CHECK(x.fr.sid == SID && x.fr.mtu == 1024 && x.fr.applied);
	CHECK(x.fr.mode == 3 && !strcmp(x.fr.pps_source, "tick"));
	CHECK(!x.fr.enabled);                        /* only a stream start enables it */
	/* device time is PPS-aligned with framer second N = time / tick_hz */
	CHECK(datax_device_get_time_source(x.dev, &src) == 0 && src == DATAX_TIME_PPS_ALIGNED);
	atomic_store(&x.pps_on, false);
	msleep(2 * EDGE_MS);
	CHECK(datax_device_get_time(x.dev, &t, &hz) == 0);
	pthread_mutex_lock(&x.fr.m);
	sec = x.fr.cur;
	pthread_mutex_unlock(&x.fr.m);
	if (t != sec * HZ) {
		fprintf(stderr, "device time %llu, framer second %llu\n", t, sec);
		exit(1);
	}

	/* RX over VRT: start enables the framer; blocks carry Tick time from the
	 * measured period (1002 beats per second, not the nominal 1000). */
	CHECK(datax_stream_create(x.dev, &sc, &s) == 0);
	CHECK(datax_stream_start(s) == 0);
	CHECK(x.fr.enabled);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(fd >= 0);
	for (unsigned int p = 0; p < 4; p++)
		send_pkt(fd, port, p, (uint32_t)sec, 900 + 50ull * p, 50);   /* beats 900..1099 */
	msleep(20);
	CHECK(datax_stream_recv(s, buf, 100, &info, 1000) == 100);
	want = sec * HZ + (900 * HZ + PERIOD / 2) / PERIOD;
	if (info.timestamp_ticks != want) {
		fprintf(stderr, "block 0: %llu, want %llu\n", info.timestamp_ticks, want);
		exit(1);
	}
	CHECK(datax_stream_recv(s, buf, 100, &info, 1000) == 100);
	want = sec * HZ + (1000 * HZ + PERIOD / 2) / PERIOD;   /* past 1000 beats: still second sec */
	if (info.timestamp_ticks != want) {
		fprintf(stderr, "block 1: %llu, want %llu\n", info.timestamp_ticks, want);
		exit(1);
	}
	CHECK(datax_stream_stop(s) == 0);
	CHECK(!x.fr.enabled);
	/* no unbind while a stream exists */
	CHECK(datax_device_unbind_vrt(x.dev) == -EBUSY);
	datax_stream_destroy(s);
	CHECK(datax_device_unbind_vrt(x.dev) == 0);
	CHECK(datax_device_unbind_vrt(x.dev) == 0);
	close(fd);
	fx_close(&x);
	printf("bind_aligns_and_times_blocks: ok\n");
}

static void expect_bind_fails(struct fx *x, int err, const char *text)
{
	struct datax_vrt_config c = cfg_for(free_port());
	int ret = datax_device_bind_vrt(x->dev, &c);
	const char *why = datax_context_get_last_error(x->ctx);

	if (ret != err || !strstr(why, text)) {
		fprintf(stderr, "bind: %d '%s', want %d '%s'\n", ret, why, err, text);
		exit(1);
	}
}

static void test_refusals(void)
{
	struct datax_vrt_config bad = { .local_addr = "nope", .board_addr = "192.0.2.1" };
	struct datax_stream_config sc = { .direction = DATAX_RX, .channel_mask = 0x1,
					  .block_samples = 100, .block_count = 4 };
	struct datax_stream *s;
	struct fx x;

	fx_open(&x);
	CHECK(datax_device_bind_vrt(x.dev, NULL) == -EINVAL);
	CHECK(datax_device_bind_vrt(x.dev, &bad) == -EINVAL);
	/* an older vrt49 driver: no measured PPS period */
	x.fr.has_period = false;
	expect_bind_fails(&x, -ENOENT, "v49_tb_pps_period");
	x.fr.has_period = true;
	/* the measured period far from nominal (one RX pair: the beat rate halves) */
	x.fr.period = NOMINAL / 2;
	expect_bind_fails(&x, -EIO, "beats per PPS");
	x.fr.period = PERIOD;
	/* no PPS at all: the time base never locks */
	atomic_store(&x.pps_on, false);
	expect_bind_fails(&x, -ETIMEDOUT, "not locked");
	atomic_store(&x.pps_on, true);
	/* an RX stream already open on libiio */
	CHECK(datax_stream_create(x.dev, &sc, &s) == 0);
	expect_bind_fails(&x, -EBUSY, "RX stream exists");
	datax_stream_destroy(s);
	/* without a Tick */
	CHECK(datax_internal_tick_bind_fake(x.dev, NULL, NULL) == 0);
	expect_bind_fails(&x, -ENOTSUP, "no Tick");
	fx_close(&x);
	printf("refusals: ok\n");
}

/* Bound at context destroy: the binding is freed and the framer disabled. */
static void test_destroy_while_bound(void)
{
	struct datax_vrt_config c = cfg_for(free_port());
	struct fx x;

	fx_open(&x);
	CHECK(datax_device_bind_vrt(x.dev, &c) == 0);
	x.fr.enabled = true;
	atomic_store(&x.stop, true);
	pthread_join(x.pps, NULL);
	datax_context_destroy(x.ctx);
	CHECK(!x.fr.enabled);
	fake_tick_free(x.f);
	pthread_mutex_destroy(&x.fr.m);
	printf("destroy_while_bound: ok\n");
}

int main(int argc, char **argv)
{
	static const struct { const char *name; void (*fn)(void); } t[] = {
		{ "bind_aligns_and_times_blocks", test_bind_aligns_and_times_blocks },
		{ "refusals", test_refusals },
		{ "destroy_while_bound", test_destroy_while_bound },
	};

	for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		if (argc > 2 && !strcmp(argv[1], "one") && strcmp(argv[2], t[i].name))
			continue;
		t[i].fn();
	}
	return 0;
}
