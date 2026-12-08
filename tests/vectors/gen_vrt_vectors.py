# SPDX-License-Identifier: MIT
"""Generate the golden VITA 49.2 vectors for the VRT RX source (datax_sdk_sdr#13).

Drives hopcap's reference codec and time base at the revision pins.json pins
(``hopcap.vrt.build_if_data``, ``hopcap.timebase.beats_from_fraction`` and
``vrt_to_tick_ticks``) and writes ``tests/vectors/vrt_packets.json``, one case
per line:

- ``"kind": "packet"``: datagram bytes (hex) and the fields libdatax's
  ``datax_internal_vrt_parse`` must report; negative cases (``"positive":
  false``) must be refused.
- ``"kind": "time"``: a stamp, ``q`` (``v49_tb_ps_per_sample_q32``), the
  measured beats per PPS and Tick's rate, with hopcap's beat count and Tick
  time. hopcap returns an exact Fraction; the vector holds round-half-up of
  it, which is what libdatax computes (Python's ``round`` would tie to even).

hopcap is not vendored: point HOPCAP_SRC at a checkout of the pinned revision
(its ``src`` directory is put on sys.path).

Usage:
    HOPCAP_SRC=~/hopcap python3 tests/vectors/gen_vrt_vectors.py           # (re)write
    HOPCAP_SRC=~/hopcap python3 tests/vectors/gen_vrt_vectors.py --check   # fail if stale
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import subprocess
import sys
from fractions import Fraction
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
OUT = HERE / "vrt_packets.json"


def _hopcap(src: Path):
    sys.path.insert(0, str(src / "src"))
    import hopcap  # noqa: PLC0415
    from hopcap import timebase, vrt  # noqa: PLC0415

    if Path(hopcap.__file__).resolve().parent != (src / "src" / "hopcap").resolve():
        raise SystemExit(f"hopcap imported from {hopcap.__file__}, not {src}")
    return vrt, timebase


def _sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def q32_for_rate(rate: int) -> int:
    # vrt49's overlay rounding (hopcap stamps.q32_for_rate)
    return (10**12 * 2**32 + rate // 2) // rate


def half_up(x: Fraction) -> int:
    return (x.numerator * 2 + x.denominator) // (2 * x.denominator)


def packet_cases(vrt) -> list[dict]:
    import numpy as np  # noqa: PLC0415

    cases = []
    specs = [
        ("small", 0x01000000, 0, 0, 0, 4),
        ("count_wrap", 0x01000000, 15, 1700000000, 999_999_934_895, 3),
        ("stream_b", 0x0A0B0C0D, 7, 42, 65_104, 5),
        ("lablp_mtu", 0x01000000, 3, 1_765_000_000, 123_456_789, 249),
    ]
    for name, sid, cnt, secs, frac, n in specs:
        iq = np.array([[k, -k - 1] for k in range(n)], dtype="<i2")
        data = vrt.build_if_data(stream_id=sid, pkt_count=cnt, int_secs=secs, frac_ps=frac, iq=iq)
        p = vrt.parse(data)
        cases.append(
            {
                "kind": "packet",
                "name": name,
                "positive": True,
                "type": p.pkt_type,
                "tsi": p.tsi,
                "tsf": p.tsf,
                "pkt_count": p.pkt_count,
                "stream_id": p.stream_id,
                "class_oui": p.class_oui,
                "info_class": p.info_class_code,
                "packet_class": p.packet_class_code,
                "int_secs": p.int_secs,
                "frac_ps": p.frac_ps,
                "payload_words": p.payload_words,
                "bytes": data.hex(),
            }
        )
    good = bytes.fromhex(cases[0]["bytes"])
    bad = {
        "no_class_id": bytes([good[0] & ~0x08]) + good[1:],
        "size_too_big": good[:2] + (int.from_bytes(good[2:4], "big") + 1).to_bytes(2, "big")
        + good[4:],
        "truncated_prologue": good[:24],
        "not_whole_words": good + b"\x00",
    }
    for name, data in bad.items():
        try:
            vrt.parse(data)
        except vrt.VrtError:
            pass
        else:
            raise SystemExit(f"hopcap accepted negative case {name}")
        cases.append({"kind": "packet", "name": name, "positive": False, "bytes": data.hex()})
    return cases


def time_cases(timebase) -> list[dict]:
    cases = []
    # (name, rate, tick_hz, beats_per_pps, secs, k, extra)
    specs = [
        ("lablp_edge", 15_360_000, 50_000_000, 15_360_000, 1_765_000_000, 0, 0),
        ("lablp_mid", 15_360_000, 50_000_000, 15_360_412, 1_765_000_001, 7_680_001, 0),
        ("lablp_extra", 15_360_000, 50_000_000, 15_359_871, 12, 15_359_000, 249),
        ("lablp_last_beat", 15_360_000, 50_000_000, 15_359_871, 3, 15_359_870, 0),
        ("zu11eg", 245_760_000, 122_880_000, 245_760_003, 99, 200_000_000, 360),
        ("tie_rounds_up", 1_000_000, 1, 2, 0, 1, 0),
    ]
    for name, rate, hz, beats, secs, k, extra in specs:
        q = q32_for_rate(rate)
        frac = (k * q) >> 32
        got_k = timebase.beats_from_fraction(frac, q)
        assert got_k == k, (name, got_k, k)
        exact = timebase.vrt_to_tick_ticks(
            secs, frac, tick_hz=hz, ps_per_sample_q32=q, beats_per_pps=beats
        ) + Fraction((extra) * hz, beats)
        cases.append(
            {
                "kind": "time",
                "name": name,
                "positive": True,
                "int_secs": secs,
                "frac_ps": frac,
                "extra_beats": extra,
                "q": q,
                "beats_per_pps": beats,
                "tick_hz": hz,
                "k": k,
                "ticks": half_up(exact),
            }
        )
    q = q32_for_rate(15_360_000)
    try:
        timebase.beats_from_fraction(1, q)
    except timebase.TimeBaseError:
        pass
    else:
        raise SystemExit("hopcap accepted an off-grid stamp")
    cases.append(
        {"kind": "time", "name": "off_grid", "positive": False, "int_secs": 0, "frac_ps": 1,
         "extra_beats": 0, "q": q, "beats_per_pps": 15_360_000, "tick_hz": 50_000_000}
    )
    return cases


def render(src: Path) -> str:
    vrt, timebase = _hopcap(src)
    rev = subprocess.run(["git", "-C", str(src), "rev-parse", "HEAD"], capture_output=True,
                         text=True, check=True).stdout.strip()
    pinned = json.loads((ROOT / "pins.json").read_text())["hopcap"]["revision"]
    if rev != pinned:
        raise SystemExit(f"hopcap checkout is {rev}, pins.json pins {pinned}")
    prov = {
        "codec": "hopcap src/hopcap/vrt.py",
        "codec_sha256": _sha(src / "src/hopcap/vrt.py"),
        "time_base": "hopcap src/hopcap/timebase.py",
        "time_base_sha256": _sha(src / "src/hopcap/timebase.py"),
        "generator": "tests/vectors/gen_vrt_vectors.py",
        "generator_sha256": _sha(Path(__file__)),
        "hopcap_revision": rev,
    }
    lines = ["{", f' "provenance": {json.dumps(prov, sort_keys=True)},', ' "cases": [']
    cases = packet_cases(vrt) + time_cases(timebase)
    for i, c in enumerate(cases):
        lines.append("  " + json.dumps(c, sort_keys=True) + ("," if i < len(cases) - 1 else ""))
    lines += [" ]", "}", ""]
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="fail if the file is stale")
    args = ap.parse_args()
    src = os.environ.get("HOPCAP_SRC")
    if not src:
        raise SystemExit("set HOPCAP_SRC to a hopcap checkout at the pins.json revision")
    text = render(Path(src).expanduser().resolve())
    if args.check:
        if OUT.read_text() != text:
            print(f"{OUT} is stale: re-run without --check", file=sys.stderr)
            return 1
        return 0
    OUT.write_text(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
