// SPDX-License-Identifier: MIT
/*
 * Test-only diagnostics. Not part of the documented API: these symbols carry
 * the datax_internal_ prefix and may change without notice.
 */
#ifndef DATAX_DATAX_INTERNAL_H
#define DATAX_DATAX_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <datax/datax.h>

#ifdef __cplusplus
extern "C" {
#endif

struct datax_internal_stream_stats {
	bool enabled;                    /* the hardware buffer is enabled */
	unsigned long long blocks_done;  /* RX blocks dequeued / TX blocks enqueued */
	unsigned long long overflows, underflows;
	unsigned long long status_polls; /* status-register polls */
	bool overflow_detect;            /* the status register is readable */
	unsigned long long tag_errors;   /* timed RX: block 0 tags that did not parse or anchor */
	unsigned long long short_blocks; /* RX blocks the DMA ended early (bytes_used < block) */
};

/* Snapshot of a stream's counters. 0, or -EINVAL for a NULL argument. */
int datax_internal_stream_stats(const struct datax_stream *s,
				struct datax_internal_stream_stats *out);

/* The streaming IIO device name of a direction (written to name), and
 * whether DMA overflow/underflow detection works on it: 1 yes, 0 no (no
 * status attribute, or a poll failed), -1 unknown (not probed: probing
 * happens when a stream starts). 0, -ENOENT without such a device. */
int datax_internal_device_stream_info(const struct datax_device *dev,
				      enum datax_direction dir, char *name,
				      size_t len, int *detect);

/* Stream block-I/O seam (ops in src/stream_src.h): replace the libiio
 * buffer and blocks of a direction's streams with ops/h, for tests driving
 * a fake DMA; NULL ops restore libiio. Streams copy the binding at create;
 * the mask, channel lookup and sample-size check still use the device's IIO
 * streaming device. 0, -EINVAL (bad direction, or ops missing a function
 * other than status) or -EBUSY while a stream exists in that direction. */
struct datax_stream_src_ops;
int datax_internal_stream_bind_source(struct datax_device *dev, enum datax_direction dir,
				      const struct datax_stream_src_ops *ops, void *h);

/* Tick ops seam (layout in src/tick_ops.h: two function pointers, read then
 * write). Replace the Tick access of a live device with ops/h, for tests
 * driving a fake Tick; NULL ops detaches Tick. Capabilities and limits are
 * re-probed through the new ops. 0, or -EINVAL. */
struct datax_tick_ops;
int datax_internal_tick_bind_fake(struct datax_device *dev,
				  const struct datax_tick_ops *ops, void *h);

/* FHM phy seam (same layout as the Tick ops): replace the adrv9009-phy TRX
 * LO channel attributes (frequency_hopping_mode_enable,
 * frequency_hopping_mode) of chip A with ops/h, for tests driving a fake
 * Talise FHM; NULL ops detaches. 0, -EINVAL (ops missing a function), or
 * -EBUSY while the device has a scheduler. */
int datax_internal_fhm_bind_fake(struct datax_device *dev,
				 const struct datax_tick_ops *ops, void *h);
/* The same for either chip: chip 0 is chip A (datax_internal_fhm_bind_fake),
 * chip 1 chip B (adrv9009-phy-b's TRX LO, triggered on Tick GPIO bit 1 when
 * the Tick's stream_gate_map names fhm-b). 0, -EINVAL (chip > 1, or ops
 * missing a function), or -EBUSY while the device has a scheduler. */
int datax_internal_fhm_bind_fake_chip(struct datax_device *dev, unsigned int chip,
				      const struct datax_tick_ops *ops, void *h);

/* FastLock phy seam (same layout as the Tick ops; names prefixed rx_lo/,
 * tx_lo/ or debug/, src/fastlock.h): replace ad9361-phy's FastLock access
 * with ops/h for tests driving a fake AD9361, and say whether Tick's GPIO
 * reaches CTRL_IN (wired). NULL ops detaches. 0, -EINVAL (ops missing a
 * function), or -EBUSY while the device has a scheduler. */
int datax_internal_fastlock_bind_fake(struct datax_device *dev,
				      const struct datax_tick_ops *ops, void *h, bool wired);

/* Pause (true) or resume (false) the scheduler's poller: while paused it
 * neither feeds the Tick queue nor drains completions (commit still accepts
 * batches). Pausing returns once the current poller iteration has finished.
 * 0, or -EINVAL for a NULL scheduler. */
int datax_internal_sched_pause(struct datax_sched *s, bool pause);

/* For tests that drive a fake device clock ahead of the poller: if the
 * poller has a wake target at or before hw_now (hardware ticks), or hw_now
 * is a poll period or more past its last time read, kick it and wait until
 * an iteration that started after this call has finished. A real clock
 * gives the poller that pass (an FHM staging write held until just after
 * an edge relies on it); a fake one can step past it in no host time.
 * 1 if it waited, 0 if nothing was due or the poller is paused or stopping,
 * -ETIMEDOUT after 3 s, -EDEADLK on the poller thread or with the io lock
 * held, -EINVAL for a NULL scheduler. */
int datax_internal_sched_catch_up(struct datax_sched *s, unsigned long long hw_now);

/* MCS diagnostics (doctor). Writes the live JESD204 FSM state of the phys
 * to state and the PHASE_COHERENT reason to reason. 1 when PHASE_COHERENT
 * holds, 0 when not, -ENOTSUP on a device without MCS. */
int datax_internal_mcs_info(const struct datax_device *dev, char *state, size_t slen,
			    char *reason, size_t rlen);

/* Test-only: set the RF PLL phase sync input of the PHASE_COHERENT rule
 * (always false in production on adrv9009; see src/mcs.c). */
void datax_internal_mcs_force_phase_sync(struct datax_device *dev, bool on);

/* Whether the Tick reports a fabric PPS: 1, 0, or -errno (-ENODEV without a
 * Tick). */
int datax_internal_pps_present(const struct datax_device *dev);

/* The RX ring depth the server keeps whatever block_count asks for, as
 * timed RX start_at sees it: -1 probe (the default: 4 for a libiio block
 * source over ip:, where a v0 iiod keeps a 4-block kernel ring and the
 * protocol cannot be told; 0 otherwise), 0 none, n a fixed n. 0, or -EINVAL. */
int datax_internal_device_set_server_ring(struct datax_device *dev, int depth);

/* Parse a Tick stream_gate_map text into out = {present, rx_level, tx_level,
 * rx_mode, tx_mode, fhm_b, tx_fullmask_only} (-1: role absent). 0, or
 * -EINVAL for a NULL text or a duplicated role (out then reads as absent). */
int datax_internal_gate_map_parse(const char *text, int out[7]);

/* Doctor: the stream gate map as parsed, which timed flags are set and why
 * the others are not, and the capture tag header size, as one line without a
 * prefix. 0, or -EINVAL. */
int datax_internal_gate_info(const struct datax_device *dev, char *buf, size_t len);

/* The in-band capture tag (Tick capture.py CaptureHeader), 32 bytes. */
struct datax_tag {
	uint32_t magic;
	uint16_t version;
	uint8_t header_words, flags;
	uint64_t capture_tick;
	uint32_t seq;
	uint16_t target, command;
	uint32_t tick_hz, burst;
};

/* Parse a capture tag. 0, or -EINVAL for a short buffer, a wrong magic or
 * an unsupported version. */
int datax_internal_tag_parse(const void *buf, size_t len, struct datax_tag *out);

/* Whole ticks of n sample frames at fs frames/s on a hz Hz timebase:
 * round-half-up of n * hz / fs, without overflowing 64 bits for the n of a
 * long capture. */
unsigned long long datax_internal_frames_to_ticks(unsigned long long n, unsigned long long fs,
						  unsigned long long hz);

/* VITA 49.2 RX block source (src/stream_vrt.c, datax_sdk_sdr#13): the vrt49
 * framer's IF Data over UDP behind the stream block seam. */
struct datax_vrt_packet {
	unsigned int type, class_id, trailer, tsi, tsf, pkt_count, size_words;
	uint32_t stream_id, class_oui;
	uint16_t info_class, packet_class;
	uint32_t int_secs;
	uint64_t frac_ps;
	const void *payload;            /* little-endian CI16 I/Q words */
	size_t payload_bytes;
};

/* Parse one datagram (the vrt49 framer's: Class ID present, header size =
 * datagram length). 0, or -EINVAL. */
int datax_internal_vrt_parse(const void *buf, size_t len, struct datax_vrt_packet *out);

/* The beat count k since the PPS edge whose stamp floor(k * q / 2^32) is
 * frac_ps. 0, -EINVAL (q 0) or -ERANGE (no k gives this stamp). */
int datax_internal_vrt_beats(uint64_t frac_ps, uint64_t ps_per_sample_q32, uint64_t *k);

/* Tick time of a stamp plus extra_beats sample beats: int_secs * tick_hz +
 * round-half-up((k + extra_beats) * tick_hz / beats_per_pps), with
 * beats_per_pps the framer's measured TB_PPS_PERIOD (hopcap timebase.py
 * vrt_to_tick_ticks). 0, -EINVAL or -ERANGE. */
int datax_internal_vrt_to_ticks(uint32_t int_secs, uint64_t frac_ps, uint64_t extra_beats,
				uint64_t ps_per_sample_q32, uint64_t beats_per_pps,
				uint64_t tick_hz, uint64_t *ticks);

struct datax_vrt_rx_config {
	const char *bind_addr;          /* IPv4 address to bind; NULL or "": any */
	uint16_t port;                  /* 0: an ephemeral port (tests) */
	bool match_stream_id;           /* skip packets of another stream ID */
	uint32_t stream_id;
	int rcvbuf_bytes;               /* SO_RCVBUF request; 0: 64 MiB */
	int timeout_ms;                 /* a blocking dequeue's wait; 0: 1000 */
	/* Block times (block_time op, datax_block_info.timestamp_ticks): the
	 * framer's v49_tb_ps_per_sample_q32, its measured beats per PPS
	 * (TB_PPS_PERIOD) and Tick's time_tick_hz, with Tick's epoch loaded on
	 * the framer's PPS edge (hopcap TickAligner). Any of them 0: blocks
	 * carry no time. datax_internal_vrt_rx_set_time changes them later. */
	uint64_t ps_per_sample_q32, beats_per_pps, tick_hz;
};

struct datax_vrt_rx_stats {
	unsigned long long datagrams, data_packets, context_packets;
	unsigned long long foreign, malformed, count_gaps, lost_packets, bytes;
};

/* The stamp of a block's first sample: the packet stamp (valid: the packet
 * carried TSI/TSF) plus offset_frames. discontinuous: a packet was lost or
 * malformed just before a sample of this block. */
struct datax_vrt_block_stamp {
	bool valid, discontinuous;
	uint32_t int_secs;
	uint64_t frac_ps;
	unsigned int offset_frames;
};

struct datax_vrt_rx;
/* The socket is bound here, before any stream exists, so a framer enabled
 * afterwards never sends to a closed port (hopcap#24). 0, or -errno. */
int datax_internal_vrt_rx_create(const struct datax_vrt_rx_config *cfg,
				 struct datax_vrt_rx **out);
/* Free after the streams bound to it are destroyed. */
void datax_internal_vrt_rx_free(struct datax_vrt_rx *v);
/* The bound UDP port, or -EINVAL. */
int datax_internal_vrt_rx_port(const struct datax_vrt_rx *v);
int datax_internal_vrt_rx_stats(const struct datax_vrt_rx *v, struct datax_vrt_rx_stats *out);
/* Set the block time parameters (see datax_vrt_rx_config): after the
 * framer's time base is armed and Tick aligned, once the socket is bound.
 * 0, or -EINVAL. */
int datax_internal_vrt_rx_set_time(struct datax_vrt_rx *v, uint64_t ps_per_sample_q32,
				   uint64_t beats_per_pps, uint64_t tick_hz);
/* Block i's stamp (stream ring index), valid once it has been dequeued. */
int datax_internal_vrt_rx_block_stamp(const struct datax_vrt_rx *v, unsigned int i,
				      struct datax_vrt_block_stamp *out);
/* Framer seam for datax_device_bind_vrt (ops of the Tick seam's shape over
 * the vrt49_framer attributes): bind a fake before binding VRT; NULL ops
 * restore the context's framer. 0, -EINVAL, or -EBUSY while bound. */
struct datax_tick_ops;
int datax_internal_vrt_bind_framer_fake(struct datax_device *dev,
					const struct datax_tick_ops *ops, void *h);
/* The ops to bind with datax_internal_stream_bind_source(dev, DATAX_RX, ...). */
extern const struct datax_stream_src_ops datax_internal_vrt_rx_ops;

#ifdef __cplusplus
}
#endif

#endif /* DATAX_DATAX_INTERNAL_H */
