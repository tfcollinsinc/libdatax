# SPDX-License-Identifier: MIT
"""AD936x FastLock timed tunes on the ADRV9361-Z7035 (lablp) with hopcap's
adrv9361 image (Tick gpio_out[2:0] on CTRL_IN[3:1]).

Run with DATAX_HW_URI=<uri> DATAX_HW_IMAGE=adrv9361; on every other image these
tests skip. There is no RF instrument on the rig here: the evidence is the
public capability and limits, the AD9361 Fast Lock Setup registers read back
through the phy's own direct_reg_access, the completion record of a reported
tune, and the driver's pin-control switches restored at context close. The
RF-measured settle is datax_sdk_sdr#12; hopcap measured the hop window
(2.2-13.4 us after the Tick timestamp) on this bench.
"""
import errno
import os

import pytest

import datax
import hwtimed as ht

pytestmark = pytest.mark.fastlock

TABLE = [2_400_000_000, 2_410_000_000, 2_420_000_000, 2_430_000_000,
         2_440_000_000, 2_450_000_000, 2_460_000_000, 2_470_000_000]
SETTLE_US = 15
D0, D1 = 0x01, 0x02
WAIT_MS = 10000


def ms(dev, x):
    return dev.time.seconds(x / 1000.0)


@pytest.fixture(autouse=True)
def _no_open_scheduler(dev):
    yield
    s = dev._sched
    if s is not None and not s.closed:
        s.flush()
        s.close()


def setup_regs(hw_ctx):
    return ht.ad9361_reg(hw_ctx, ht.FL_RX_SETUP), ht.ad9361_reg(hw_ctx, ht.FL_TX_SETUP)


def test_close_restores_driver(hw_ctx, record):
    """First in this file, before the session context stages anything: a
    second context stages and closes; pin select is off again and the
    driver's pin-control switches are as they were before it staged."""
    before = {n: ht.read_debug(hw_ctx, n) for n in ht.FL_PINCTRL}
    other = datax.Context(os.environ["DATAX_HW_URI"])
    try:
        other.devices[0].stage_hop_table(TABLE[:2])
        staged = {n: ht.read_debug(hw_ctx, n) for n in ht.FL_PINCTRL}
    finally:
        other.close()
    after = {n: ht.read_debug(hw_ctx, n) for n in ht.FL_PINCTRL}
    rx, tx = setup_regs(hw_ctx)
    record("pinctrl", {"before": before, "staged": staged, "after": after})
    assert all(int(v) == 0 for v in staged.values())
    assert after == before
    assert not rx & D1 and not tx & D1


def test_capability(dev, record):
    record("caps", sorted(n for n in datax.CAP_NAMES if n in dev.caps))
    record("detected", sorted(dev.caps.detected))
    assert "timed_commands" in dev.caps
    assert "fastlock_hop" in dev.caps, (
        "FASTLOCK_HOP needs hw_carrier to name ADRV9361-Z7035 and the phy's FastLock "
        "debug attributes")
    assert dev.caps.limits["hop_table_depth"] == 8


def test_stage_sets_pin_select(dev, hw_ctx, record):
    dev.stage_hop_table(TABLE)
    rx, tx = setup_regs(hw_ctx)
    record("setup_regs", {"0x25A": hex(rx), "0x29A": hex(tx)})
    assert rx & (D1 | D0) == D1 | D0 and tx & (D1 | D0) == D1 | D0
    assert rx >> 5 == 0 and tx >> 5 == 0          # SPI profile 0, the one parked on
    assert dev.caps.limits["hop_stage_us"] == SETTLE_US
    for name in ht.FL_PINCTRL:
        assert int(ht.read_debug(hw_ctx, name)) == 0


def test_immediate_set_frequency_busy(dev, hw_ctx):
    dev.stage_hop_table(TABLE[:2])
    with pytest.raises(datax.Error) as e:
        dev.rx_lo = TABLE[1]
    assert e.value.errno == errno.EBUSY
    rx, tx = setup_regs(hw_ctx)
    assert rx & D1 and tx & D1                     # the refused write touched nothing


def test_reserved_profile_lines(dev):
    dev.stage_hop_table(TABLE[:2])
    s = dev.scheduler
    t = dev.time.now + ms(dev, 200)
    for bit in range(3):
        with pytest.raises(datax.Error) as e:
            s.at(t).gpio(1 << bit, 1 << bit)
        assert e.value.errno == errno.EINVAL
    s.at(t).gpio(0x8, 0x8)
    s.commit()


def test_hop_sequence_on_time(dev, hw_ctx, record):
    """Every profile, 1 ms apart, then back to profile 0; the last tune
    reports. Pin select must still be on afterwards (nothing rewrote it).
    late_count is cumulative since the bitstream loaded, so the hops must
    not raise it: compare against a baseline taken once the table is
    staged (lablp run 4 read an absolute 5 left over from earlier work)."""
    dev.stage_hop_table(TABLE)
    # After staging: it parks CTRL_IN with an execute-now GPIO write, which
    # the Tick counts as late by design (datax_tick_cmd_now; lablp run 5).
    late0 = ht.tick_attr(hw_ctx, "late_count")
    s = dev.scheduler
    t0 = dev.time.now + ms(dev, 200)
    step = ms(dev, 1)
    seq = [TABLE[k] for k in (3, 1, 7, 5, 2, 6, 4, 0)]
    last = None
    for i, hz in enumerate(seq):
        last = s.at(t0 + i * step).tune(hz, report=(i == len(seq) - 1))
    s.commit()
    c = s.wait(last, WAIT_MS)
    record("last_tune", {"status": c.status.name, "requested": c.requested_ticks,
                         "executed": c.executed_ticks})
    assert c.status == datax.CompletionStatus.OK, c
    assert c.executed_ticks == c.requested_ticks
    rx, tx = setup_regs(hw_ctx)
    assert rx & (D1 | D0) == D1 | D0 and tx & (D1 | D0) == D1 | D0
    record("tick_counters", ht.tick_counters(hw_ctx))
    late1 = ht.tick_attr(hw_ctx, "late_count")
    record("late_count_around", {"before": late0, "after": late1})
    if late0 is not None and late1 is not None:
        assert late1 == late0, f"late_count rose by {late1 - late0} during the hops"


def test_spacing_refused(dev):
    dev.stage_hop_table(TABLE[:2])
    s = dev.scheduler
    t = dev.time.now + ms(dev, 200)
    s.at(t).tune(TABLE[1])
    with pytest.raises(datax.Error) as e:
        s.at(t + ht.us_to_ticks(SETTLE_US - 5, dev.time.tick_hz)).tune(TABLE[0])
    assert e.value.errno == errno.EINVAL
    s.flush()
