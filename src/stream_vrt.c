// SPDX-License-Identifier: MIT
/*
 * VITA 49.2 RX block source (datax_sdk_sdr#13, route (a)): a UDP socket
 * that receives the vrt49 framer's IF Data packets behind the stream block
 * seam (stream_src.h), so a datax_stream reads the ADRV9361-Z7035's timed
 * stream path without libiio buffers. Bind it with
 *     datax_internal_stream_bind_source(dev, DATAX_RX, &datax_internal_vrt_rx_ops, v);
 *
 * Wire format (the vrt49 framer; hopcap vrt.py is the reference decoder):
 * big-endian 32-bit words, a 7-word prologue (header, stream ID, class ID x2,
 * integer seconds, fractional picoseconds x2) and a payload of little-endian
 * CI16 I/Q pairs, one pair per 32-bit word. Context packets (type 4) and
 * packets of another stream ID are counted and skipped.
 *
 * Blocks. Enqueued blocks fill in enqueue order. dequeue(i) fills the
 * oldest queued block, which must be i (the stream takes blocks in ring
 * order), from the socket: a packet that straddles two blocks leaves its
 * tail for the next one. Each block records the stamp of its first sample:
 * the stamp of the packet that carries it plus the frames before it in
 * that packet (vrt_block_stamp). A gap in the 4-bit packet count, or a
 * malformed data packet, raises the sticky overflow the status op reports,
 * and marks the block it lands in as discontinuous.
 *
 * Time. The framer stamps a packet floor(k * q / 2^32) ps after the last PPS
 * edge (k beats since the edge, q = v49_tb_ps_per_sample_q32), and on the
 * hopcap adrv9361 image second N's PPS edge is Tick time N * tick_hz.
 * datax_internal_vrt_to_ticks inverts the stamp to k exactly and rescales it
 * with the measured beats per PPS period (hopcap timebase.py).
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <datax/datax_internal.h>

#include "stream_src.h"
#include "vrt.h"

#define VRT_PROLOGUE_WORDS 7u
#define VRT_PKT_IF_DATA_SID 0x1u
#define VRT_PKT_CONTEXT 0x4u
#define VRT_MAX_DATAGRAM 65536u
#define VRT_DEFAULT_RCVBUF (64 << 20)
#define VRT_DEFAULT_TIMEOUT_MS 1000

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int datax_internal_vrt_parse(const void *buf, size_t len, struct datax_vrt_packet *out)
{
	const uint8_t *b = buf;
	struct datax_vrt_packet p;
	uint32_t h;

	if (!b || !out || len < VRT_PROLOGUE_WORDS * 4 || len % 4)
		return -EINVAL;
	h = be32(b);
	memset(&p, 0, sizeof(p));
	p.type = h >> 28;
	p.class_id = (h >> 27) & 1;
	p.trailer = (h >> 26) & 1;
	p.tsi = (h >> 22) & 3;
	p.tsf = (h >> 20) & 3;
	p.pkt_count = (h >> 16) & 0xf;
	p.size_words = h & 0xffff;
	/* The vrt49 framer always sends a Class ID and a full prologue. */
	if (!p.class_id || p.size_words * 4u != len)
		return -EINVAL;
	p.stream_id = be32(b + 4);
	p.class_oui = be32(b + 8) & 0xffffff;
	p.info_class = be32(b + 12) >> 16;
	p.packet_class = be32(b + 12) & 0xffff;
	p.int_secs = be32(b + 16);
	p.frac_ps = (uint64_t)be32(b + 20) << 32 | be32(b + 24);
	p.payload = b + VRT_PROLOGUE_WORDS * 4;
	p.payload_bytes = len - VRT_PROLOGUE_WORDS * 4;
	if (p.trailer) {
		if (!p.payload_bytes)
			return -EINVAL;
		p.payload_bytes -= 4;
	}
	*out = p;
	return 0;
}

int datax_internal_vrt_beats(uint64_t frac_ps, uint64_t ps_per_sample_q32, uint64_t *k)
{
	unsigned __int128 num, kk;

	if (!k || !ps_per_sample_q32)
		return -EINVAL;
	/* k = ceil(frac * 2^32 / q); the stamp is floor(k * q / 2^32). */
	num = (unsigned __int128)frac_ps << 32;
	kk = (num + ps_per_sample_q32 - 1) / ps_per_sample_q32;
	if (kk > UINT64_MAX || (uint64_t)((kk * ps_per_sample_q32) >> 32) != frac_ps)
		return -ERANGE;          /* not a stamp made with this q */
	*k = (uint64_t)kk;
	return 0;
}

int datax_internal_vrt_to_ticks(uint32_t int_secs, uint64_t frac_ps, uint64_t extra_beats,
				uint64_t ps_per_sample_q32, uint64_t beats_per_pps,
				uint64_t tick_hz, uint64_t *ticks)
{
	unsigned __int128 t;
	uint64_t k;
	int ret;

	if (!ticks || !beats_per_pps || !tick_hz)
		return -EINVAL;
	ret = datax_internal_vrt_beats(frac_ps, ps_per_sample_q32, &k);
	if (ret)
		return ret;
	k += extra_beats;
	/* round-half-up(k * tick_hz / beats_per_pps) */
	t = ((unsigned __int128)k * tick_hz + beats_per_pps / 2) / beats_per_pps;
	t += (unsigned __int128)int_secs * tick_hz;
	if (t > UINT64_MAX)
		return -ERANGE;
	*ticks = (uint64_t)t;
	return 0;
}

struct vrt_block {
	uint8_t *data;
	size_t fill;                         /* bytes filled so far */
	bool queued;
	struct datax_vrt_block_stamp stamp;
};

struct datax_vrt_rx {
	int fd;
	uint16_t port;
	struct datax_vrt_rx_config cfg;
	struct vrt_block *blk;
	unsigned int nblocks, head, count;   /* the FIFO of queued blocks */
	size_t block_bytes, frame_bytes;
	bool started;
	/* The packet being consumed: its payload, how far, and its stamp. */
	uint8_t *dgram;
	size_t pay_off, pay_len;
	uint32_t pkt_secs;
	uint64_t pkt_frac;
	bool pkt_stamped;
	int last_count;                      /* -1: no data packet yet */
	bool ovf;                            /* sticky, cleared by status */
	bool gap_pending;                    /* mark the block taking the next sample */
	struct datax_vrt_rx_stats st;
	/* The framer start/stop enable and disable (datax_vrt_rx_set_framer). */
	const struct datax_tick_ops *fr_ops;
	void *fr_h;
};

void datax_vrt_rx_set_framer(struct datax_vrt_rx *v, const struct datax_tick_ops *ops, void *h)
{
	if (!v)
		return;
	v->fr_ops = ops;
	v->fr_h = ops ? h : NULL;
}

int datax_internal_vrt_rx_create(const struct datax_vrt_rx_config *cfg, struct datax_vrt_rx **out)
{
	struct datax_vrt_rx *v;
	struct sockaddr_in a;
	socklen_t al = sizeof(a);
	int rcv;

	if (!cfg || !out)
		return -EINVAL;
	v = calloc(1, sizeof(*v));
	if (!v)
		return -ENOMEM;
	v->cfg = *cfg;
	v->last_count = -1;
	v->dgram = malloc(VRT_MAX_DATAGRAM);
	v->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (!v->dgram || v->fd < 0)
		goto fail;
	rcv = cfg->rcvbuf_bytes > 0 ? cfg->rcvbuf_bytes : VRT_DEFAULT_RCVBUF;
	/* Best effort: the kernel caps it at net.core.rmem_max. */
	(void)setsockopt(v->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons(cfg->port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (cfg->bind_addr && cfg->bind_addr[0] &&
	    inet_pton(AF_INET, cfg->bind_addr, &a.sin_addr) != 1) {
		errno = EINVAL;
		goto fail;
	}
	if (bind(v->fd, (struct sockaddr *)&a, sizeof(a)) ||
	    getsockname(v->fd, (struct sockaddr *)&a, &al))
		goto fail;
	v->port = ntohs(a.sin_port);
	*out = v;
	return 0;
fail:
	rcv = errno ? -errno : -EIO;
	if (v->fd >= 0)
		close(v->fd);
	free(v->dgram);
	free(v);
	return rcv;
}

void datax_internal_vrt_rx_free(struct datax_vrt_rx *v)
{
	if (!v)
		return;
	for (unsigned int i = 0; v->blk && i < v->nblocks; i++)
		free(v->blk[i].data);
	free(v->blk);
	if (v->fd >= 0)
		close(v->fd);
	free(v->dgram);
	free(v);
}

int datax_internal_vrt_rx_port(const struct datax_vrt_rx *v)
{
	return v ? v->port : -EINVAL;
}

int datax_internal_vrt_rx_stats(const struct datax_vrt_rx *v, struct datax_vrt_rx_stats *out)
{
	if (!v || !out)
		return -EINVAL;
	*out = v->st;
	return 0;
}

int datax_internal_vrt_rx_block_stamp(const struct datax_vrt_rx *v, unsigned int i,
				      struct datax_vrt_block_stamp *out)
{
	if (!v || !out || i >= v->nblocks || !v->blk)
		return -EINVAL;
	*out = v->blk[i].stamp;
	return 0;
}

int datax_internal_vrt_rx_set_time(struct datax_vrt_rx *v, uint64_t ps_per_sample_q32,
				   uint64_t beats_per_pps, uint64_t tick_hz)
{
	if (!v)
		return -EINVAL;
	v->cfg.ps_per_sample_q32 = ps_per_sample_q32;
	v->cfg.beats_per_pps = beats_per_pps;
	v->cfg.tick_hz = tick_hz;
	return 0;
}

/* The Tick time of block i's first sample: its packet's stamp plus the
 * frames before it in that packet, one sample beat each. -ENODATA when the
 * block's packet carried no stamp or no time parameters are set; -ERANGE
 * when the stamp was not made with this ps_per_sample_q32. */
static int vrt_block_time(void *h, unsigned int i, unsigned long long *hw_ticks)
{
	struct datax_vrt_rx *v = h;
	const struct datax_vrt_block_stamp *st;
	uint64_t t;
	int ret;

	if (i >= v->nblocks || !hw_ticks)
		return -EINVAL;
	st = &v->blk[i].stamp;
	if (!st->valid || !v->cfg.ps_per_sample_q32 || !v->cfg.beats_per_pps || !v->cfg.tick_hz)
		return -ENODATA;
	ret = datax_internal_vrt_to_ticks(st->int_secs, st->frac_ps, st->offset_frames,
					  v->cfg.ps_per_sample_q32, v->cfg.beats_per_pps,
					  v->cfg.tick_hz, &t);
	if (ret)
		return ret;
	*hw_ticks = t;
	return 0;
}

static void vrt_close(void *h)
{
	struct datax_vrt_rx *v = h;

	for (unsigned int i = 0; v->blk && i < v->nblocks; i++)
		free(v->blk[i].data);
	free(v->blk);
	v->blk = NULL;
	v->nblocks = v->head = v->count = 0;
	v->started = false;
}

static int vrt_open(void *h, size_t block_bytes, unsigned int nblocks, size_t frame_bytes)
{
	struct datax_vrt_rx *v = h;

	/* The framer carries one CI16 channel: a frame is one I/Q word. */
	if (frame_bytes != 4 || !nblocks || !block_bytes || block_bytes % frame_bytes)
		return -ENOTSUP;
	v->blk = calloc(nblocks, sizeof(*v->blk));
	if (!v->blk)
		return -ENOMEM;
	v->nblocks = nblocks;
	for (unsigned int i = 0; i < nblocks; i++) {
		v->blk[i].data = calloc(1, block_bytes);
		if (!v->blk[i].data) {
			vrt_close(v);
			return -ENOMEM;
		}
	}
	v->block_bytes = block_bytes;
	v->frame_bytes = frame_bytes;
	v->head = v->count = 0;
	return 0;
}

static void *vrt_data(void *h, unsigned int i)
{
	struct datax_vrt_rx *v = h;

	return i < v->nblocks ? v->blk[i].data : NULL;
}

static int vrt_enqueue(void *h, unsigned int i, bool cyclic)
{
	struct datax_vrt_rx *v = h;

	if (cyclic || i >= v->nblocks || v->blk[i].queued)
		return -EINVAL;
	/* Blocks fill in enqueue order: i must be the next slot of the ring. */
	if (v->count && (v->head + v->count) % v->nblocks != i)
		return -EINVAL;
	if (!v->count)
		v->head = i;
	v->blk[i].queued = true;
	v->blk[i].fill = 0;
	memset(&v->blk[i].stamp, 0, sizeof(v->blk[i].stamp));
	v->count++;
	return 0;
}

/* Drop the packet in hand (a stop, or a cancel): the next block starts at
 * the next packet. */
static void vrt_drop_packet(struct datax_vrt_rx *v)
{
	v->pay_off = v->pay_len = 0;
}

/* Receive one datagram into v->dgram and make it the packet in hand when it
 * is an IF Data packet of our stream. 0 (a datagram was read, whatever it
 * was), -EAGAIN (nothing within wait_ms) or -errno. */
static int vrt_recv_one(struct datax_vrt_rx *v, int wait_ms)
{
	struct pollfd pf = { .fd = v->fd, .events = POLLIN };
	struct datax_vrt_packet p;
	ssize_t n;
	int ret;

	ret = poll(&pf, 1, wait_ms);
	if (ret < 0)
		return errno == EINTR ? -EAGAIN : -errno;
	if (ret == 0)
		return -EAGAIN;
	n = recv(v->fd, v->dgram, VRT_MAX_DATAGRAM, MSG_DONTWAIT);
	if (n < 0)
		return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR ? -EAGAIN : -errno;
	v->st.datagrams++;
	if (!v->started)
		return 0;                    /* stopped: drained, not delivered */
	if (datax_internal_vrt_parse(v->dgram, (size_t)n, &p)) {
		v->st.malformed++;
		v->ovf = v->gap_pending = true;
		return 0;
	}
	if (v->cfg.match_stream_id && p.stream_id != v->cfg.stream_id) {
		v->st.foreign++;
		return 0;
	}
	if (p.type == VRT_PKT_CONTEXT) {
		v->st.context_packets++;
		return 0;
	}
	if (p.type != VRT_PKT_IF_DATA_SID || p.payload_bytes % v->frame_bytes) {
		v->st.malformed++;
		v->ovf = v->gap_pending = true;
		return 0;
	}
	v->st.data_packets++;
	if (v->last_count >= 0 && p.pkt_count != (unsigned int)((v->last_count + 1) & 0xf)) {
		v->st.count_gaps++;
		v->st.lost_packets += (p.pkt_count - (unsigned int)v->last_count - 1) & 0xf;
		v->ovf = v->gap_pending = true;
	}
	v->last_count = (int)p.pkt_count;
	v->pay_off = (size_t)((const uint8_t *)p.payload - v->dgram);
	v->pay_len = v->pay_off + p.payload_bytes;
	v->pkt_secs = p.int_secs;
	v->pkt_frac = p.frac_ps;
	v->pkt_stamped = p.tsi != 0 || p.tsf != 0;
	return 0;
}

/* Copy from the packet in hand into the head block; stamp its first sample. */
static void vrt_fill(struct datax_vrt_rx *v, struct vrt_block *b)
{
	size_t n = v->pay_len - v->pay_off, room = v->block_bytes - b->fill;
	size_t hdr = VRT_PROLOGUE_WORDS * 4;

	if (n > room)
		n = room;
	if (!n)
		return;
	if (b->fill == 0) {
		b->stamp.valid = v->pkt_stamped;
		b->stamp.int_secs = v->pkt_secs;
		b->stamp.frac_ps = v->pkt_frac;
		b->stamp.offset_frames = (v->pay_off - hdr) / v->frame_bytes;
	}
	if (v->gap_pending) {
		b->stamp.discontinuous = true;
		v->gap_pending = false;
	}
	memcpy(b->data + b->fill, v->dgram + v->pay_off, n);
	b->fill += n;
	v->pay_off += n;
	v->st.bytes += n;
}

static int vrt_dequeue(void *h, unsigned int i, bool nonblock)
{
	struct datax_vrt_rx *v = h;
	int tmo = v->cfg.timeout_ms > 0 ? v->cfg.timeout_ms : VRT_DEFAULT_TIMEOUT_MS;
	struct vrt_block *b;
	int ret;

	if (i >= v->nblocks || !v->blk[i].queued)
		return -EPERM;
	if (i != v->head)
		return -EINVAL;
	b = &v->blk[i];
	if (!v->started)
		return nonblock ? -EBUSY : -ETIMEDOUT;
	while (b->fill < v->block_bytes) {
		if (v->pay_off < v->pay_len) {
			vrt_fill(v, b);
			continue;
		}
		ret = vrt_recv_one(v, nonblock ? 0 : tmo);
		if (ret == -EAGAIN)
			return nonblock ? -EBUSY : -ETIMEDOUT;
		if (ret)
			return ret;
	}
	b->queued = false;
	v->head = (v->head + 1) % v->nblocks;
	v->count--;
	return 0;
}

static int vrt_start(void *h)
{
	struct datax_vrt_rx *v = h;
	int ret;

	/* Datagrams that arrived before the stream started are not its data:
	 * drain them, then begin at the next packet. */
	v->started = false;
	do
		ret = vrt_recv_one(v, 0);
	while (ret == 0);
	vrt_drop_packet(v);
	v->last_count = -1;
	v->gap_pending = false;
	v->ovf = false;
	/* The socket is bound and drained: now the framer may send. */
	if (v->fr_ops) {
		ret = v->fr_ops->write(v->fr_h, "v49_enable", "1");
		if (ret)
			return ret;
	}
	v->started = true;
	return 0;
}

static int vrt_stop(void *h)
{
	struct datax_vrt_rx *v = h;

	v->started = false;
	vrt_drop_packet(v);
	return v->fr_ops ? v->fr_ops->write(v->fr_h, "v49_enable", "0") : 0;
}

static void vrt_cancel(void *h)
{
	struct datax_vrt_rx *v = h;

	for (unsigned int i = 0; i < v->nblocks; i++)
		v->blk[i].queued = false;
	v->count = 0;
	vrt_drop_packet(v);
}

static int vrt_status(void *h, bool *ovf, bool *unf)
{
	struct datax_vrt_rx *v = h;

	if (ovf)
		*ovf = v->ovf;
	if (unf)
		*unf = false;
	v->ovf = false;
	return 0;
}

const struct datax_stream_src_ops datax_internal_vrt_rx_ops = {
	.open = vrt_open, .close = vrt_close, .data = vrt_data,
	.enqueue = vrt_enqueue, .dequeue = vrt_dequeue,
	.start = vrt_start, .stop = vrt_stop, .cancel = vrt_cancel,
	.status = vrt_status, .bytes_used = NULL, .block_time = vrt_block_time,
};
