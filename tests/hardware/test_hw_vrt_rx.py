# SPDX-License-Identifier: MIT
"""The ADRV9361-Z7035's timed RX path through libdatax's public VITA 49 API
(datax_device_bind_vrt, tfcollins/datax_sdk_sdr#13): libdatax points the
vrt49 framer at this host, arms its time base on the PPS it shares with Tick,
loads Tick's epoch on the same edge, and receives the stream with every
block's timestamp_ticks taken from the framer stamps.

The lab session (scripts/hw/lablp_session.py, hopcap.lab.lablp) only does
what is outside libdatax: the radio settings, the RX DMA held open on the
board (all four converter channels, so the framer's tap sees every sample),
and the receiver address on this host's SFP-side NIC. It exports:

    DATAX_HW_VRT=1
    DATAX_HW_VRT_BIND        this host's address on the SFP link
    DATAX_HW_VRT_BOARD       the framer's source address
    DATAX_HW_VRT_PORT        the UDP port
    DATAX_HW_VRT_MTU         the framer MTU of this image
    DATAX_HW_VRT_PPS_SOURCE  the framer PPS source of this image ("tick")

Needs the vrt49 driver with v49_tb_pps_period (images.json pins the module).
"""
import os

import pytest

import datax

pytestmark = pytest.mark.vrt

BLOCK_SAMPLES = 4096
BLOCK_COUNT = 8
BLOCKS = 200            # about 53 ms at 15.36 MSPS


def _env():
    if os.environ.get("DATAX_HW_VRT") != "1":
        pytest.skip("the lab session did not bring the VRT link up (DATAX_HW_VRT != 1)")
    e = os.environ
    return {"local_addr": e["DATAX_HW_VRT_BIND"], "board_addr": e["DATAX_HW_VRT_BOARD"],
            "port": int(e["DATAX_HW_VRT_PORT"]), "mtu": int(e["DATAX_HW_VRT_MTU"]),
            "pps_source": e["DATAX_HW_VRT_PPS_SOURCE"]}


@pytest.fixture
def vrt(dev):
    """The device bound to the framer through the public API; unbound after."""
    env = _env()
    dev.bind_vrt(**env, timeout_ms=2000)
    try:
        yield env
    finally:
        dev.unbind_vrt()


def test_vrt_bind_aligns_device_time(dev, vrt, record):
    """After bind_vrt, device time is PPS-aligned (the framer's second N is
    device time N * tick_hz)."""
    record("time_source", dev.time.source.name)
    assert dev.time.source == datax.TimeSource.PPS_ALIGNED


def test_vrt_rx_block_times(dev, vrt, record):
    """Every block is timed from the framer's own stamp: consecutive blocks
    with no loss between them are BLOCK_SAMPLES sample beats apart in Tick
    time (at the measured beats per PPS: within a tick of the nominal step
    for any rate the bind accepted), and the stream sits at device time."""
    tick_hz = dev.time.tick_hz
    fs = dev.sample_rate
    times, disc = [], []
    rx = dev.rx_stream(channels=(0,), block_samples=BLOCK_SAMPLES, block_count=BLOCK_COUNT)
    with rx:                    # start enables the framer
        now0 = dev.time.now
        for _ in range(BLOCKS):
            _, info = rx.recv_raw(BLOCK_SAMPLES, timeout_ms=2000)
            times.append(info.timestamp_ticks)
            disc.append(info.discontinuous)
        now1 = dev.time.now
    steps = [t - p for p, t, d in zip(times, times[1:], disc[1:]) if not d]
    nominal = BLOCK_SAMPLES * tick_hz / fs
    record("vrt_rx", {"blocks": BLOCKS, "block_samples": BLOCK_SAMPLES, "sample_rate": fs,
                      "first_ticks": times[0], "last_ticks": times[-1],
                      "device_now": [now0, now1], "discontinuous_blocks": sum(disc),
                      "nominal_step_ticks": nominal,
                      "step_ticks_min_max": [min(steps, default=None), max(steps, default=None)]})
    assert all(times), "a block came without a time: the framer stamps were not usable"
    # Contiguous blocks: one step apart. The step is BLOCK_SAMPLES beats at the
    # measured period, which the bind holds within the overlay margin of
    # nominal; all steps of one run come from the same period, +/- 1 tick.
    assert steps and max(steps) - min(steps) <= 1, steps[:10]
    assert abs(steps[0] - nominal) <= nominal * 1e-3, (steps[0], nominal)
    # Now: received between the two time reads, allowing the receive
    # backlog (BLOCK_COUNT blocks) and the framer enable before now0.
    backlog = (BLOCK_COUNT + 1) * nominal
    assert now0 - backlog - tick_hz // 10 <= times[0] <= now1, (now0, times[0], now1)
    assert times[-1] <= now1
