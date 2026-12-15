# SPDX-License-Identifier: MIT
"""The ADRV9361-Z7035's timed RX path: the vrt49 framer's VITA 49.2 stream
received by libdatax's VRT source (src/stream_vrt.c) and timed in Tick ticks
(tfcollins/datax_sdk_sdr#13).

The lab session sets the board up first (scripts/hw/lablp_session.py, through
hopcap.lab.lablp): the framer's UDP endpoint toward this host, the framer time
base armed on Tick's PPS, Tick's epoch loaded on the same edge, and the RX DMA
held open on the board so the framer's tap sees samples. Then it exports:

    DATAX_HW_VRT=1
    DATAX_HW_VRT_BIND           this host's address on the SFP link
    DATAX_HW_VRT_PORT           the framer's UDP destination port
    DATAX_HW_VRT_STREAM_ID      the framer's stream ID
    DATAX_HW_VRT_PS_Q32         the framer's v49_tb_ps_per_sample_q32
    DATAX_HW_VRT_BEATS_PER_PPS  the framer's measured TB_PPS_PERIOD

The binding is through the internal (test) API for now: the framer setup lives
in the lab session, not in libdatax's public API.
"""
import ctypes as C
import os
import subprocess

import pytest

from datax._lib import get_lib

pytestmark = pytest.mark.vrt

BLOCK_SAMPLES = 4096
BLOCK_COUNT = 8
BLOCKS = 200            # about 53 ms at 15.36 MSPS
FRAMER = "vrt49_framer"


class VrtRxConfig(C.Structure):
    _fields_ = [("bind_addr", C.c_char_p), ("port", C.c_uint16),
                ("match_stream_id", C.c_bool), ("stream_id", C.c_uint32),
                ("rcvbuf_bytes", C.c_int), ("timeout_ms", C.c_int),
                ("ps_per_sample_q32", C.c_uint64), ("beats_per_pps", C.c_uint64),
                ("tick_hz", C.c_uint64)]


class VrtRxStats(C.Structure):
    _fields_ = [(n, C.c_ulonglong) for n in
                ("datagrams", "data_packets", "context_packets", "foreign", "malformed",
                 "count_gaps", "lost_packets", "bytes")]


def _env():
    if os.environ.get("DATAX_HW_VRT") != "1":
        pytest.skip("the lab session did not bring the VRT link up (DATAX_HW_VRT != 1)")
    e = os.environ
    return {"bind": e["DATAX_HW_VRT_BIND"], "port": int(e["DATAX_HW_VRT_PORT"]),
            "sid": int(e["DATAX_HW_VRT_STREAM_ID"], 0), "q": int(e["DATAX_HW_VRT_PS_Q32"]),
            "beats": int(e["DATAX_HW_VRT_BEATS_PER_PPS"])}


def _lib():
    lib = get_lib()
    P = C.POINTER
    lib.datax_internal_vrt_rx_create.restype = C.c_int
    lib.datax_internal_vrt_rx_create.argtypes = [P(VrtRxConfig), P(C.c_void_p)]
    lib.datax_internal_vrt_rx_free.restype = None
    lib.datax_internal_vrt_rx_free.argtypes = [C.c_void_p]
    lib.datax_internal_vrt_rx_stats.restype = C.c_int
    lib.datax_internal_vrt_rx_stats.argtypes = [C.c_void_p, P(VrtRxStats)]
    lib.datax_internal_stream_bind_source.restype = C.c_int
    lib.datax_internal_stream_bind_source.argtypes = [C.c_void_p, C.c_int, C.c_void_p,
                                                     C.c_void_p]
    return lib


def _framer_enable(on):
    subprocess.run(["iio_attr", "-u", os.environ["DATAX_HW_URI"], "-d", FRAMER, "v49_enable",
                    "1" if on else "0"], check=True, capture_output=True, timeout=20)


@pytest.fixture
def vrt_rx(dev):
    """A VRT source bound to the device's RX streams; unbound and freed after."""
    env = _env()
    lib = _lib()
    tick_hz = dev.time.tick_hz
    cfg = VrtRxConfig(env["bind"].encode(), env["port"], True, env["sid"], 0, 2000,
                      env["q"], env["beats"], tick_hz)
    v = C.c_void_p()
    rc = lib.datax_internal_vrt_rx_create(C.byref(cfg), C.byref(v))
    assert rc == 0, f"binding {env['bind']}:{env['port']}: {os.strerror(-rc)}"
    ops = C.c_void_p.in_dll(lib, "datax_internal_vrt_rx_ops")
    ops_addr = C.addressof(ops)
    assert lib.datax_internal_stream_bind_source(dev._ptr, 0, ops_addr, v) == 0
    try:
        yield {"lib": lib, "v": v, "tick_hz": tick_hz, **env}
    finally:
        _framer_enable(False)
        lib.datax_internal_stream_bind_source(dev._ptr, 0, None, None)
        lib.datax_internal_vrt_rx_free(v)


def test_vrt_rx_block_times(dev, vrt_rx, record):
    """Every block is timed from the framer's own stamp: consecutive blocks
    with no loss between them are exactly BLOCK_SAMPLES beats apart in Tick
    time, and the stream sits at Tick's current time (the epoch was loaded on
    the framer's PPS edge)."""
    lib, v = vrt_rx["lib"], vrt_rx["v"]
    step = BLOCK_SAMPLES * vrt_rx["tick_hz"] / vrt_rx["beats"]
    times, disc = [], []
    rx = dev.rx_stream(channels=(0,), block_samples=BLOCK_SAMPLES, block_count=BLOCK_COUNT)
    with rx:
        _framer_enable(True)        # the socket is already bound (hopcap#24)
        now0 = dev.time.now
        for _ in range(BLOCKS):
            _, info = rx.recv_raw(BLOCK_SAMPLES, timeout_ms=2000)
            times.append(info.timestamp_ticks)
            disc.append(info.discontinuous)
        now1 = dev.time.now
    st = VrtRxStats()
    assert lib.datax_internal_vrt_rx_stats(v, C.byref(st)) == 0
    stats = {n: getattr(st, n) for n, _ in VrtRxStats._fields_}
    off = [t - p - step for p, t, d in zip(times, times[1:], disc[1:]) if not d]
    record("vrt_rx", {"blocks": BLOCKS, "block_samples": BLOCK_SAMPLES,
                      "first_ticks": times[0], "last_ticks": times[-1],
                      "device_now": [now0, now1], "discontinuous_blocks": sum(disc),
                      "step_ticks": step, "max_step_error_ticks": max(map(abs, off), default=None),
                      "beats_per_pps": vrt_rx["beats"], "ps_per_sample_q32": vrt_rx["q"],
                      "stats": stats})
    assert all(times), "a block came without a time: the framer stamps were not usable"
    assert stats["data_packets"] > 0 and stats["malformed"] == 0, stats
    # Contiguous blocks: exactly BLOCK_SAMPLES beats apart (rounding: 1 tick).
    assert off and max(map(abs, off)) <= 1, off[:10]
    # The stream is now: received between the two time reads, allowing the
    # socket's buffered backlog (BLOCK_COUNT blocks) before the first.
    backlog = (BLOCK_COUNT + 1) * step
    assert now0 - backlog - vrt_rx["tick_hz"] // 10 <= times[0] <= now1, (now0, times[0], now1)
    assert times[-1] <= now1
