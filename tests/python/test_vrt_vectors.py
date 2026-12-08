# SPDX-License-Identifier: MIT
"""The golden VRT vectors are pinned and self-consistent (datax_sdk_sdr#13).

test_stream_vrt (C) parses every packet case and converts every time case;
this checks the file names the pins.json hopcap revision, was made by the
generator in the tree, and decodes the same way independently. hopcap is not
vendored, so the full regeneration (``gen_vrt_vectors.py --check``) runs only
when HOPCAP_SRC points at a checkout of the pinned revision.
"""

import hashlib
import json
import os
import struct
import subprocess
import sys
from fractions import Fraction
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
VEC = ROOT / "tests" / "vectors"
FILE = VEC / "vrt_packets.json"


def _cases(kind):
    return [c for c in json.loads(FILE.read_text())["cases"] if c["kind"] == kind]


def test_provenance_matches_pins_and_generator():
    prov = json.loads(FILE.read_text())["provenance"]
    pins = json.loads((ROOT / "pins.json").read_text())
    assert prov["hopcap_revision"] == pins["hopcap"]["revision"]
    assert prov["generator_sha256"] == hashlib.sha256(
        (ROOT / prov["generator"]).read_bytes()).hexdigest()


@pytest.mark.skipif(not os.environ.get("HOPCAP_SRC"), reason="HOPCAP_SRC not set")
def test_check_passes():
    r = subprocess.run([sys.executable, str(VEC / "gen_vrt_vectors.py"), "--check"],
                       capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


def test_packets_match_the_wire_layout():
    """An independent decode: big-endian prologue, little-endian CI16 payload."""
    for c in _cases("packet"):
        raw = bytes.fromhex(c["bytes"])
        if not c["positive"]:
            ok = (len(raw) >= 28 and len(raw) % 4 == 0
                  and struct.unpack(">I", raw[:4])[0] >> 27 & 1
                  and (struct.unpack(">I", raw[:4])[0] & 0xFFFF) * 4 == len(raw))
            assert not ok, c["name"]
            continue
        h, sid, oui, cls, secs, fhi, flo = struct.unpack(">7I", raw[:28])
        assert (h >> 28, h >> 22 & 3, h >> 20 & 3, h >> 16 & 0xF) == (
            c["type"], c["tsi"], c["tsf"], c["pkt_count"])
        assert (h & 0xFFFF) * 4 == len(raw)
        assert (sid, oui & 0xFFFFFF, cls >> 16, cls & 0xFFFF) == (
            c["stream_id"], c["class_oui"], c["info_class"], c["packet_class"])
        assert (secs, fhi << 32 | flo) == (c["int_secs"], c["frac_ps"])
        iq = struct.unpack(f"<{2 * c['payload_words']}h", raw[28:])
        assert iq == tuple(v for k in range(c["payload_words"]) for v in (k, -k - 1))


def test_times_are_half_up_of_the_exact_tick():
    for c in _cases("time"):
        if not c["positive"]:
            continue
        k, q = c["k"], c["q"]
        assert (k * q) >> 32 == c["frac_ps"]
        assert -(-c["frac_ps"] * 2**32 // q) == k
        exact = c["int_secs"] * c["tick_hz"] + Fraction(
            (k + c["extra_beats"]) * c["tick_hz"], c["beats_per_pps"])
        assert c["ticks"] == (exact.numerator * 2 + exact.denominator) // (2 * exact.denominator)
        assert q < 2**64  # the C side takes q as uint64_t


def test_required_cases_present():
    names = {c["name"] for c in json.loads(FILE.read_text())["cases"]}
    assert {"small", "count_wrap", "lablp_mtu", "no_class_id", "size_too_big",
            "lablp_mid", "lablp_extra", "tie_rounds_up", "off_grid"} <= names
