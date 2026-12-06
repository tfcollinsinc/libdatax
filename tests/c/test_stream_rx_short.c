// SPDX-License-Identifier: MIT
/*
 * Short RX blocks end to end (libdatax#39): libiio with
 * iio_block_get_bytes_used() (tfcollins/libiio#8) reports how much of a
 * dequeued RX block was filled, through iiod.
 *
 * Run through tests/emu/emu_pattern.sh with the 1-channel RX counting
 * pattern on cf-ad9361-lpc (32768 instants, I = k mod 32768) and
 * IIO_EMU_RX_SHORT_EOF set, so iiod-emu ends the block that reaches the end
 * of the file early, as a DMA does when a gate closes, and starts the next
 * block over from instant 0. Blocks of 1000 instants: blocks 0..31 are full,
 * block 32 holds 768 (32000..32767), block 33 starts over at 0.
 *
 * Usage: test_stream_rx_short recv|get_block
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <datax/datax.h>
#include <datax/datax_internal.h>

#include "check.h"

#define BS     1000u
#define NB     4u
#define FILE_N 32768u

static int16_t first_i(const void *p)
{
	int16_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

/* Instants k0.. are consecutive in n frames. */
static void consecutive(const int16_t *p, size_t n, unsigned int k0)
{
	for (size_t k = 0; k < n; k++)
		if (p[2 * k] != (int16_t)((k0 + k) % 32768)) {
			fprintf(stderr, "frame %zu: I %d, want %u\n", k, p[2 * k],
				(unsigned int)((k0 + k) % 32768));
			exit(1);
		}
}

static struct datax_stream *open_rx(struct datax_context **ctx)
{
	const char *uri = getenv("DATAX_TEST_URI");
	struct datax_stream_config c = { .direction = DATAX_RX, .channel_mask = 0x1,
					 .block_samples = BS, .block_count = NB };
	struct datax_device *dev;
	struct datax_stream *s = NULL;

	CHECK(uri != NULL);
	CHECK(datax_context_create_from_uri(uri, ctx) == 0);
	CHECK(datax_context_get_device(*ctx, 0, &dev) == 0);
	CHECK(datax_stream_create(dev, &c, &s) == 0);
	CHECK(datax_stream_start(s) == 0);
	return s;
}

static void short_stats(struct datax_stream *s, unsigned long long want)
{
	struct datax_internal_stream_stats st;

	CHECK(datax_internal_stream_stats(s, &st) == 0);
	if (st.short_blocks != want) {
		fprintf(stderr, "short_blocks %llu, want %llu\n", st.short_blocks, want);
		exit(1);
	}
}

static void test_recv(void)
{
	static int16_t buf[2 * 40000];
	struct datax_context *ctx;
	struct datax_stream *s = open_rx(&ctx);
	struct datax_block_info info;
	int n;

	/* one call stops at the end of the short block: the whole file */
	n = datax_stream_recv(s, buf, 40000, &info, 5000);
	if (n != (int)FILE_N) {
		fprintf(stderr, "recv: %d (%s)\n", n, datax_context_get_last_error(ctx));
		exit(1);
	}
	CHECK(!info.discontinuous && info.valid_samples == BS);
	consecutive(buf, FILE_N, 0);
	/* the next block starts over and reads discontinuous */
	n = datax_stream_recv(s, buf, BS, &info, 5000);
	CHECK(n == (int)BS && info.discontinuous && info.valid_samples == BS);
	consecutive(buf, BS, 0);
	short_stats(s, 1);
	CHECK(datax_stream_stop(s) == 0);
	datax_context_destroy(ctx);
}

static void test_get_block(void)
{
	struct datax_context *ctx;
	struct datax_stream *s = open_rx(&ctx);
	struct datax_block_info info;
	void *p;

	for (unsigned int b = 0; b < 34; b++) {
		size_t want = b == 32 ? FILE_N - 32 * BS : BS;
		unsigned int k0 = b == 33 ? 0 : b * BS;

		CHECK(datax_stream_get_block(s, &p, &info, 5000) == 0);
		if (info.valid_samples != want || (int16_t)k0 != first_i(p)) {
			fprintf(stderr, "block %u: %zu valid from %d, want %zu from %u\n", b,
				info.valid_samples, first_i(p), want, k0);
			exit(1);
		}
		CHECK(info.discontinuous == (b == 33));
		consecutive(p, want, k0);
		CHECK(datax_stream_put_block(s, p) == 0);
	}
	short_stats(s, 1);
	CHECK(datax_stream_stop(s) == 0);
	datax_context_destroy(ctx);
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "recv"))
		test_recv();
	else if (argc == 2 && !strcmp(argv[1], "get_block"))
		test_get_block();
	else {
		fprintf(stderr, "usage: test_stream_rx_short recv|get_block\n");
		return 2;
	}
	printf("%s: ok\n", argv[1]);
	return 0;
}
