// SPDX-License-Identifier: MIT
/*
 * VITA 49.2 RX block source (src/stream_vrt.c, datax_sdk_sdr#13).
 *
 *   test_stream_vrt vectors <vrt_packets.json>
 *       parse and time against hopcap's golden vectors (gen_vrt_vectors.py)
 *   test_stream_vrt source
 *       the ops over a loopback UDP socket: packets straddling blocks, block
 *       stamps, count gaps, foreign stream IDs, Context, drain at start,
 *       nonblocking and timed-out dequeues
 *   test_stream_vrt stream
 *       bound to a live ad936x device (DATAX_TEST_URI, emulator): recv
 *       delivers the packets' samples and an overflow on a lost packet
 *   test_stream_vrt stream_time
 *       the same, with framer-like stamps and time parameters: every block's
 *       timestamp_ticks is the Tick time of its first sample, across packet
 *       boundaries, a PPS second and a lost packet
 *
 * A test frame carries its own index n: I = n & 0x7fff, Q = n >> 15.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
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
#include "stream_src.h"

#define SID 0x01000000u

/* ---- vectors --------------------------------------------------------------- */

static const char *vkey(const char *line, const char *key)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\": ", key);
	p = strstr(line, pat);
	CHECK(p != NULL);
	return p + strlen(pat);
}

static unsigned long long vnum(const char *line, const char *key)
{
	return strtoull(vkey(line, key), NULL, 10);
}

static size_t vhex(const char *line, uint8_t *out, size_t max)
{
	const char *h = vkey(line, "bytes");
	size_t n = 0;
	unsigned int b;

	CHECK(*h == '"');
	for (h++; *h != '"'; h += 2) {
		CHECK(n < max && sscanf(h, "%2x", &b) == 1);
		out[n++] = (uint8_t)b;
	}
	return n;
}

static void test_vectors(const char *path)
{
	FILE *fp = fopen(path, "r");
	static char line[8192];
	static uint8_t buf[4096];
	unsigned int npos = 0, nneg = 0, ntime = 0, nbad = 0;

	CHECK(fp != NULL);
	while (fgets(line, sizeof(line), fp)) {
		bool pos = strstr(line, "\"positive\": true") != NULL;

		if (strstr(line, "\"kind\": \"packet\"")) {
			struct datax_vrt_packet p;
			size_t n = vhex(line, buf, sizeof(buf));

			if (!pos) {
				CHECK(datax_internal_vrt_parse(buf, n, &p) == -EINVAL);
				nneg++;
				continue;
			}
			CHECK(datax_internal_vrt_parse(buf, n, &p) == 0);
			CHECK(p.type == vnum(line, "type"));
			CHECK(p.tsi == vnum(line, "tsi"));
			CHECK(p.tsf == vnum(line, "tsf"));
			CHECK(p.pkt_count == vnum(line, "pkt_count"));
			CHECK(p.stream_id == vnum(line, "stream_id"));
			CHECK(p.class_oui == vnum(line, "class_oui"));
			CHECK(p.info_class == vnum(line, "info_class"));
			CHECK(p.packet_class == vnum(line, "packet_class"));
			CHECK(p.int_secs == vnum(line, "int_secs"));
			CHECK(p.frac_ps == vnum(line, "frac_ps"));
			CHECK(p.payload_bytes == 4 * vnum(line, "payload_words"));
			CHECK((const uint8_t *)p.payload == buf + 28);
			/* the payload is little-endian CI16: frame k is (k, -k - 1) */
			for (size_t k = 0; k < p.payload_bytes / 4; k++) {
				int16_t iq[2];

				memcpy(iq, (const uint8_t *)p.payload + 4 * k, 4);
				CHECK(iq[0] == (int16_t)k && iq[1] == (int16_t)(-(int)k - 1));
			}
			npos++;
		} else if (strstr(line, "\"kind\": \"time\"")) {
			uint64_t k, t;
			uint64_t frac = vnum(line, "frac_ps"), q = vnum(line, "q");

			if (!pos) {
				CHECK(datax_internal_vrt_beats(frac, q, &k) == -ERANGE);
				CHECK(datax_internal_vrt_to_ticks(0, frac, 0, q, 1, 1, &t) == -ERANGE);
				nbad++;
				continue;
			}
			CHECK(datax_internal_vrt_beats(frac, q, &k) == 0);
			CHECK(k == vnum(line, "k"));
			CHECK(datax_internal_vrt_to_ticks((uint32_t)vnum(line, "int_secs"), frac,
							  vnum(line, "extra_beats"), q,
							  vnum(line, "beats_per_pps"),
							  vnum(line, "tick_hz"), &t) == 0);
			if (t != vnum(line, "ticks")) {
				fprintf(stderr, "%s: %llu ticks, want %llu\n", line,
					(unsigned long long)t, vnum(line, "ticks"));
				exit(1);
			}
			ntime++;
		}
	}
	fclose(fp);
	CHECK(npos >= 4 && nneg >= 4 && ntime >= 6 && nbad >= 1);
	/* argument checks */
	CHECK(datax_internal_vrt_parse(NULL, 28, NULL) == -EINVAL);
	CHECK(datax_internal_vrt_beats(0, 0, &(uint64_t){ 0 }) == -EINVAL);
	CHECK(datax_internal_vrt_to_ticks(0, 0, 0, 1, 0, 1, &(uint64_t){ 0 }) == -EINVAL);
	printf("vectors: %u packets, %u refused, %u times, %u off-grid\n", npos, nneg, ntime, nbad);
}

/* ---- a fake framer ------------------------------------------------------------ */

struct framer {
	int fd;
	struct sockaddr_in to;
	unsigned int count;   /* next pkt_count */
	uint64_t next;        /* next frame index */
	bool timed;           /* stamp like the framer (T_SPS beats per PPS second) */
};

/* stream_time: a 1 kHz sample beat, so frame i is k = i % 1000 beats after
 * PPS second i / 1000, and the framer's fraction floor(k * q / 2^32) with
 * q = 1 ms in ps (Q32) is exactly k * 1e9 ps. On a 50 MHz Tick that is
 * i * 50000 ticks. */
#define T_SPS 1000ull
#define T_Q32 (1000000000ull << 32)
#define T_TICK_HZ 50000000ull

static void put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static struct framer framer_new(int port)
{
	struct framer f = { .fd = socket(AF_INET, SOCK_DGRAM, 0) };

	CHECK(f.fd >= 0);
	f.to.sin_family = AF_INET;
	f.to.sin_port = htons((uint16_t)port);
	f.to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	return f;
}

/* Packet type 1 (or 4 for type == 4) of n frames from f->next, stamped
 * (secs = frame index, frac = 0) so a block stamp names its packet. */
static void framer_send(struct framer *f, unsigned int type, uint32_t sid, unsigned int n,
			bool send)
{
	uint8_t pkt[28 + 4 * 512];
	size_t words = 7 + n;

	CHECK(n <= 512);
	put32(pkt, type << 28 | 1u << 27 | 1u << 22 | 2u << 20 | (f->count & 0xf) << 16 |
		   (uint32_t)words);
	put32(pkt + 4, sid);
	put32(pkt + 8, 0x00a0c6);
	put32(pkt + 12, 0xadc00010);
	if (f->timed) {
		uint64_t frac = (f->next % T_SPS) * (T_Q32 >> 32);

		put32(pkt + 16, (uint32_t)(f->next / T_SPS));
		put32(pkt + 20, (uint32_t)(frac >> 32));
		put32(pkt + 24, (uint32_t)frac);
	} else {
		put32(pkt + 16, (uint32_t)f->next);
		put32(pkt + 20, 0);
		put32(pkt + 24, 0);
	}
	for (unsigned int k = 0; k < n; k++) {
		uint64_t i = f->next + k;
		int16_t iq[2] = { (int16_t)(i & 0x7fff), (int16_t)(i >> 15) };

		memcpy(pkt + 28 + 4 * k, iq, 4);
	}
	if (send)
		CHECK(sendto(f->fd, pkt, 4 * words, 0, (struct sockaddr *)&f->to,
			     sizeof(f->to)) == (ssize_t)(4 * words));
	if (type == 1 && sid == SID) {
		f->count++;
		f->next += n;
	}
}

static void frames(const uint8_t *p, size_t n, uint64_t first)
{
	for (size_t k = 0; k < n; k++) {
		int16_t iq[2];
		uint64_t i = first + k;

		memcpy(iq, p + 4 * k, 4);
		if (iq[0] != (int16_t)(i & 0x7fff) || iq[1] != (int16_t)(i >> 15)) {
			fprintf(stderr, "frame %zu: (%d, %d), want index %llu\n", k, iq[0], iq[1],
				(unsigned long long)i);
			exit(1);
		}
	}
}

static void settle(void)
{
	struct timespec ts = { 0, 20 * 1000 * 1000 };

	nanosleep(&ts, NULL);
}

/* ---- the ops ---------------------------------------------------------------- */

#define BF 10u   /* frames per block */
#define NB 4u

static void expect_stamp(struct datax_vrt_rx *v, unsigned int i, uint32_t secs,
			 unsigned int off, bool disc)
{
	struct datax_vrt_block_stamp st;

	CHECK(datax_internal_vrt_rx_block_stamp(v, i, &st) == 0);
	if (!st.valid || st.int_secs != secs || st.frac_ps != 0 || st.offset_frames != off ||
	    st.discontinuous != disc) {
		fprintf(stderr, "block %u stamp: valid %d secs %u off %u disc %d, want %u %u %d\n",
			i, st.valid, st.int_secs, st.offset_frames, st.discontinuous, secs, off,
			disc);
		exit(1);
	}
}

static void test_source(void)
{
	const struct datax_stream_src_ops *o = &datax_internal_vrt_rx_ops;
	struct datax_vrt_rx_config c = { .match_stream_id = true, .stream_id = SID,
					 .timeout_ms = 100 };
	struct datax_vrt_rx *v;
	struct datax_vrt_rx_stats st;
	struct framer f;
	bool ovf, unf;

	CHECK(datax_internal_vrt_rx_create(NULL, &v) == -EINVAL);
	CHECK(datax_internal_vrt_rx_create(&c, &v) == 0);
	CHECK(datax_internal_vrt_rx_port(v) > 0);
	f = framer_new(datax_internal_vrt_rx_port(v));

	/* two CI16 channels: not what the framer carries */
	CHECK(o->open(v, 8 * BF, NB, 8) == -ENOTSUP);
	CHECK(o->open(v, 4 * BF, NB, 4) == 0);
	for (unsigned int i = 0; i < NB; i++)
		CHECK(o->enqueue(v, i, false) == 0);
	CHECK(o->enqueue(v, 0, false) == -EINVAL);           /* already queued */

	/* sent before start: drained, not delivered */
	framer_send(&f, 1, SID, 5, true);
	settle();
	CHECK(o->start(v) == 0);
	CHECK(o->dequeue(v, 0, true) == -EBUSY);
	CHECK(o->dequeue(v, 1, false) == -EINVAL);           /* not the oldest */
	CHECK(o->dequeue(v, 0, false) == -ETIMEDOUT);        /* 100 ms, nothing */

	/* 7-frame packets: block 0 = frames 5..14 (packet 5: 0 off, packet 12: 3 off) */
	framer_send(&f, 4, SID, 3, true);                    /* Context: skipped */
	framer_send(&f, 1, 0xdead, 7, true);                 /* another stream: skipped */
	for (unsigned int p = 0; p < 4; p++)
		framer_send(&f, 1, SID, 7, true);            /* frames 5..32 */
	settle();
	CHECK(o->dequeue(v, 0, false) == 0);
	frames(o->data(v, 0), BF, 5);
	expect_stamp(v, 0, 5, 0, false);
	CHECK(o->dequeue(v, 1, true) == 0);
	frames(o->data(v, 1), BF, 15);
	expect_stamp(v, 1, 12, 3, false);
	CHECK(o->status(v, &ovf, &unf) == 0 && !ovf && !unf);

	/* lose the packet of frames 33..39: frames 26..32 then 40.. */
	framer_send(&f, 1, SID, 7, false);
	framer_send(&f, 1, SID, 7, true);                    /* frames 40..46 */
	settle();
	CHECK(o->dequeue(v, 2, false) == 0);                 /* 25..32, 40, 41 */
	frames(o->data(v, 2), 8, 25);
	frames((const uint8_t *)o->data(v, 2) + 32, 2, 40);
	expect_stamp(v, 2, 19, 6, true);
	CHECK(o->status(v, &ovf, &unf) == 0 && ovf);
	CHECK(o->status(v, &ovf, &unf) == 0 && !ovf);        /* sticky until read */
	CHECK(o->enqueue(v, 0, false) == 0);                 /* re-arm, ring order */
	CHECK(o->enqueue(v, 2, false) == -EINVAL);           /* not next in the ring */
	CHECK(o->dequeue(v, 3, true) == -EBUSY);             /* 42..46 only */
	framer_send(&f, 1, SID, 7, true);                    /* 47..53 */
	settle();
	CHECK(o->dequeue(v, 3, true) == 0);
	frames(o->data(v, 3), BF, 42);
	expect_stamp(v, 3, 40, 2, false);

	CHECK(datax_internal_vrt_rx_stats(v, &st) == 0);
	CHECK(st.data_packets == 6 && st.context_packets == 1 && st.foreign == 1);
	CHECK(st.count_gaps == 1 && st.lost_packets == 1 && st.malformed == 0);

	/* a malformed datagram (no Class ID) also reads as a gap */
	{
		uint8_t junk[28] = { 0x10, 0, 0, 7 };

		CHECK(sendto(f.fd, junk, sizeof(junk), 0, (struct sockaddr *)&f.to,
			     sizeof(f.to)) == sizeof(junk));
	}
	framer_send(&f, 1, SID, 7, true);                    /* 54..60 */
	framer_send(&f, 1, SID, 7, true);                    /* 61..67 */
	settle();
	CHECK(o->dequeue(v, 0, false) == 0);                 /* 52..61 */
	frames(o->data(v, 0), BF, 52);
	expect_stamp(v, 0, 47, 5, true);
	CHECK(o->status(v, &ovf, NULL) == 0 && ovf);
	CHECK(datax_internal_vrt_rx_stats(v, &st) == 0 && st.malformed == 1);

	/* stop drops the packet in hand; cancel unqueues every block */
	CHECK(o->stop(v) == 0);
	CHECK(o->dequeue(v, 1, true) == -EPERM);             /* never re-armed */
	o->cancel(v);
	CHECK(o->dequeue(v, 0, true) == -EPERM);
	o->close(v);
	close(f.fd);
	datax_internal_vrt_rx_free(v);
	datax_internal_vrt_rx_free(NULL);
	printf("source: ok\n");
}

/* ---- bound to a device --------------------------------------------------------- */

static void test_stream(void)
{
	const char *uri = getenv("DATAX_TEST_URI");
	struct datax_vrt_rx_config c = { .match_stream_id = true, .stream_id = SID,
					 .timeout_ms = 200 };
	struct datax_stream_config sc = { .direction = DATAX_RX, .channel_mask = 0x1,
					  .block_samples = 100, .block_count = 4 };
	struct datax_internal_stream_stats st;
	struct datax_block_info info;
	static int16_t buf[2 * 1000];
	struct datax_context *ctx;
	struct datax_device *dev;
	struct datax_stream *s;
	struct datax_vrt_rx *v;
	struct framer f;
	long n;

	CHECK(uri != NULL);
	CHECK(datax_context_create_from_uri(uri, &ctx) == 0);
	CHECK(datax_context_get_device(ctx, 0, &dev) == 0);
	CHECK(datax_internal_vrt_rx_create(&c, &v) == 0);
	CHECK(datax_internal_stream_bind_source(dev, DATAX_RX, &datax_internal_vrt_rx_ops, v) == 0);
	f = framer_new(datax_internal_vrt_rx_port(v));
	CHECK(datax_stream_create(dev, &sc, &s) == 0);
	CHECK(datax_stream_start(s) == 0);

	for (unsigned int p = 0; p < 10; p++)
		framer_send(&f, 1, SID, 49, true);           /* frames 0..489 */
	settle();
	n = datax_stream_recv(s, buf, 400, &info, 1000);
	if (n != 400) {
		fprintf(stderr, "recv %ld: %s\n", n, datax_context_get_last_error(ctx));
		exit(1);
	}
	frames((const uint8_t *)buf, 400, 0);
	CHECK(!info.discontinuous);

	/* lose one packet: the stream reports the overflow */
	framer_send(&f, 1, SID, 49, false);                  /* 490..538 lost */
	for (unsigned int p = 0; p < 8; p++)
		framer_send(&f, 1, SID, 49, true);
	settle();
	n = datax_stream_recv(s, buf, 400, &info, 1000);
	CHECK(n == 400);
	frames((const uint8_t *)buf, 90, 400);
	frames((const uint8_t *)buf + 4 * 90, 310, 539);
	{
		struct timespec ts = { 0, 150 * 1000 * 1000 };  /* past the 100 ms poll limit */

		nanosleep(&ts, NULL);
	}
	n = datax_stream_recv(s, buf, 100, &info, 1000);
	CHECK(n == 100);
	CHECK(datax_internal_stream_stats(s, &st) == 0);
	if (st.overflows < 1 || !st.overflow_detect) {
		fprintf(stderr, "overflows %llu detect %d\n", st.overflows, st.overflow_detect);
		exit(1);
	}
	CHECK(datax_stream_stop(s) == 0);
	datax_stream_destroy(s);
	CHECK(datax_internal_stream_bind_source(dev, DATAX_RX, NULL, NULL) == 0);
	datax_context_destroy(ctx);
	datax_internal_vrt_rx_free(v);
	close(f.fd);
	printf("stream: ok\n");
}

static void expect_block_ticks(struct datax_stream *s, uint64_t first, bool disc)
{
	static int16_t buf[2 * 100];
	struct datax_block_info info;
	long n = datax_stream_recv(s, buf, 100, &info, 1000);

	CHECK(n == 100);
	frames((const uint8_t *)buf, 100, first);
	if (info.timestamp_ticks != first * (T_TICK_HZ / T_SPS) || info.discontinuous != disc) {
		fprintf(stderr, "block at frame %llu: ticks %llu disc %d, want %llu %d\n",
			(unsigned long long)first, info.timestamp_ticks, info.discontinuous,
			(unsigned long long)(first * (T_TICK_HZ / T_SPS)), disc);
		exit(1);
	}
}

static void test_stream_time(void)
{
	const char *uri = getenv("DATAX_TEST_URI");
	struct datax_vrt_rx_config c = { .match_stream_id = true, .stream_id = SID,
					 .timeout_ms = 200 };
	struct datax_stream_config sc = { .direction = DATAX_RX, .channel_mask = 0x1,
					  .block_samples = 100, .block_count = 4 };
	static int16_t buf[2 * 100];
	struct datax_block_info info;
	struct datax_context *ctx;
	struct datax_device *dev;
	struct datax_stream *s;
	struct datax_vrt_rx *v;
	struct framer f;

	CHECK(uri != NULL);
	CHECK(datax_context_create_from_uri(uri, &ctx) == 0);
	CHECK(datax_context_get_device(ctx, 0, &dev) == 0);
	CHECK(datax_internal_vrt_rx_create(&c, &v) == 0);
	CHECK(datax_internal_stream_bind_source(dev, DATAX_RX, &datax_internal_vrt_rx_ops, v) == 0);
	f = framer_new(datax_internal_vrt_rx_port(v));
	f.timed = true;
	f.next = 1734;            /* PPS second 1, beat 734: the third block crosses second 2 */
	CHECK(datax_stream_create(dev, &sc, &s) == 0);
	CHECK(datax_stream_start(s) == 0);

	/* No time parameters yet: blocks carry no time. */
	for (unsigned int p = 0; p < 3; p++)
		framer_send(&f, 1, SID, 49, true);           /* 1734..1880 */
	settle();
	CHECK(datax_stream_recv(s, buf, 100, &info, 1000) == 100);
	frames((const uint8_t *)buf, 100, 1734);
	CHECK(info.timestamp_ticks == 0);
	/* From here every block is timed from its own first sample's packet. */
	CHECK(datax_internal_vrt_rx_set_time(v, T_Q32, T_SPS, T_TICK_HZ) == 0);
	for (unsigned int p = 0; p < 6; p++)
		framer_send(&f, 1, SID, 49, true);           /* ..2174 */
	settle();
	expect_block_ticks(s, 1834, false);                  /* starts 2 frames into a packet */
	expect_block_ticks(s, 1934, false);                  /* crosses PPS second 2 */
	expect_block_ticks(s, 2034, false);

	/* A lost packet: the block that takes the next sample is discontinuous,
	 * and its time is still its own first sample's. */
	framer_send(&f, 1, SID, 59, true);                   /* 2175..2233: block 2134 ends */
	framer_send(&f, 1, SID, 49, false);                  /* 2234..2282 lost */
	for (unsigned int p = 0; p < 5; p++)
		framer_send(&f, 1, SID, 49, true);           /* 2283..2527 */
	settle();
	expect_block_ticks(s, 2134, false);
	{
		struct timespec ts = { 0, 150 * 1000 * 1000 };  /* past the 100 ms poll limit */

		nanosleep(&ts, NULL);
	}
	expect_block_ticks(s, 2283, true);
	expect_block_ticks(s, 2383, false);

	CHECK(datax_stream_stop(s) == 0);
	datax_stream_destroy(s);
	CHECK(datax_internal_stream_bind_source(dev, DATAX_RX, NULL, NULL) == 0);
	datax_context_destroy(ctx);
	datax_internal_vrt_rx_free(v);
	close(f.fd);
	printf("stream_time: ok\n");
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "vectors"))
		test_vectors(argv[2]);
	else if (argc == 2 && !strcmp(argv[1], "source"))
		test_source();
	else if (argc == 2 && !strcmp(argv[1], "stream"))
		test_stream();
	else if (argc == 2 && !strcmp(argv[1], "stream_time"))
		test_stream_time();
	else {
		fprintf(stderr, "usage: %s vectors <json> | source | stream | stream_time\n", argv[0]);
		return 2;
	}
	return 0;
}
