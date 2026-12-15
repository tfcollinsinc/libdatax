# SPDX-License-Identifier: MIT
"""scripts/hw: redaction of lab outputs (public job logs and artifacts) and the
pinned boot sets in tests/hardware/images.json."""

import importlib.util
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _redact_module():
    spec = importlib.util.spec_from_file_location("hw_redact", ROOT / "scripts" / "hw" / "redact.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def test_redact_hides_addresses_hosts_and_paths(tmp_path, monkeypatch):
    r = _redact_module()
    monkeypatch.setenv("DATAX_LAB_REDACT", "labhost otherbox")
    raw = tmp_path / "session-tron-stock.raw.log"
    raw.write_text(
        f"board 10.1.2.3 via labhost and otherbox.local; coordinator 192.0.2.41:20408\n"
        f"{r.ROOT}/build/libdatax.so and /home/someone/x; kernel 6.1.70 version 0.26-5e1e9cb\n"
        "tron place stays; labhostname stays\n")
    xml = tmp_path / "junit.xml"
    xml.write_text('<testsuite name="pytest" hostname="labhost" tests="1"/>')
    assert r.main([str(tmp_path)]) == 0
    out = (tmp_path / "session-tron-stock.log").read_text()
    for leaked in ("10.1.2.3", "192.0.2.41", "labhost ", "otherbox", "/home/someone", str(r.ROOT)):
        assert leaked not in out, leaked
    assert "build/libdatax.so" in out and "~/x" in out
    assert "6.1.70" in out and "0.26-5e1e9cb" in out
    assert "tron place stays" in out and "labhostname stays" in out
    assert "hostname=" not in xml.read_text()


def test_redact_masks_mac_addresses():
    """The lablp bring-up record names the VRT receiver NIC's MAC."""
    r = _redact_module()
    out = r.redact('"v49_udp_dest_mac": "68:05:CA:19:88:8c" time 12:34:56', [])
    assert "68:05" not in out and '"<mac>"' in out and "12:34:56" in out


def test_redact_masks_the_board_unique_id(tmp_path):
    """The iio context's `unique_id` is the board's chip serial; no serial may reach
    public logs, artifacts or committed evidence (JSON and text forms alike)."""
    r = _redact_module()
    serial = "0123456789abcdef0123456789abcdef01"
    ev = tmp_path / "evidence-tron-stock.json"
    ev.write_text(json.dumps({"iio_context": {"attributes": {
        "unique_id": serial, "hw_carrier": "ADRV9009-ZU11EG Rev.B"}}}, indent=2))
    log = tmp_path / "session-tron-stock.raw.log"
    log.write_text(f"\tunique_id: {serial}\nunique_id={serial}\nkeep 6.1.70\n")
    assert r.main([str(tmp_path)]) == 0
    out = json.loads(ev.read_text())["iio_context"]["attributes"]
    assert out == {"unique_id": "<redacted>", "hw_carrier": "ADRV9009-ZU11EG Rev.B"}
    text = (tmp_path / "session-tron-stock.log").read_text()
    assert serial not in text and text.count("unique_id") == 2 and "keep 6.1.70" in text
    assert r.redact(r.redact(f'"unique_id": "{serial}"', []), []) == '"unique_id": "<redacted>"'


def test_committed_evidence_carries_no_board_unique_id():
    for p in sorted((ROOT / "docs" / "evidence").rglob("*")):
        if p.is_file():
            for m in re.finditer(r'unique_id"?\s*[:=]\s*"?([^"\s,]+)', p.read_text(errors="replace")):
                assert m.group(1) == "<redacted>", p.relative_to(ROOT)


def test_images_json_pins_complete_boot_sets():
    spec = json.loads((ROOT / "tests" / "hardware" / "images.json").read_text())
    for image, entry in spec["tron"].items():
        assert set(entry["files"]) == {"system_top.bit", "psu_init.tcl", "Image", "system.dtb"}, image
        assert all(len(h) == 64 for h in entry["files"].values()), image
        assert entry["pps"] in ("internal", "none"), image
    assert set(spec["tron"]) == {"stock", "hopcap-sfp", "timed-dma"}


def test_images_json_timed_dma_provenance():
    """timed-dma (P3b) is pinned to exact upstream revisions and names its gate map."""
    import sys
    sys.path.insert(0, str(ROOT / "tests" / "hardware"))
    import hwtimed as ht
    e = json.loads((ROOT / "tests" / "hardware" / "images.json").read_text())["tron"]["timed-dma"]
    assert e["pps"] == "internal" and len(e["xsa"]) == 64
    for repo in ("hopcap", "tick", "vrt49"):
        rev = e["provenance"][repo]["revision"]
        assert len(rev) == 40 and int(rev, 16) >= 0, (repo, rev)
    for k in ("built_from", "bit_xsa_built_from"):       # boot set, and the bit/XSA build
        assert len(e["provenance"]["hopcap"][k]) == 40, k
    assert ht.gate_map_roles(e["stream_gate_map"]) == [
        "rx-dma", "tx-dma", "rx-mode", "tx-mode", "fhm-b", "tx-start-fullmask-only"]
    assert "timed-dma" in ht.IMAGES


def test_tron_scripts_and_workflow_know_timed_dma():
    """tron-run.sh's usage, tron_session.py's trace and hw-test.yml's image input
    all carry timed-dma; the workflow keeps workflow_dispatch and schedule only."""
    run = (ROOT / "scripts" / "hw" / "tron-run.sh").read_text()
    assert "<stock|hopcap-sfp|timed-dma>" in run
    wf = (ROOT / ".github" / "workflows" / "hw-test.yml").read_text()
    assert "options: [all, both, stock, hopcap-sfp, timed-dma]" in wf
    assert "scripts/hw/tron-run.sh timed-dma" in wf
    # P3b S5: the schedule (no inputs) defaults to `all`, which boots timed-dma too
    assert "IMAGE: ${{ inputs.image || 'all' }}" in wf
    assert "(env.IMAGE == 'all' || env.IMAGE == 'timed-dma')" in wf
    on = wf[wf.index("\non:"):wf.index("\npermissions:")]
    assert "pull_request" not in on and "push" not in on


def test_images_json_pins_the_lablp_runtime_load_set():
    """lablp-run.sh verifies these four files and lablp_session.py loads exactly them."""
    e = json.loads((ROOT / "tests" / "hardware" / "images.json").read_text())["lablp"]
    assert set(e) == {"adrv9361"}
    files = e["adrv9361"]["files"]
    assert set(files) == {"system_top.bin", "hopcap.dtbo", "axi_timed_command_scheduler.ko",
                          "iio-vrt49-buffer.ko"}
    assert all(len(h) == 64 and int(h, 16) >= 0 for h in files.values())
    session = (ROOT / "scripts" / "hw" / "lablp_session.py").read_text()
    assert all(f'"{name}"' in session for name in files)
    assert len(e["adrv9361"]["provenance"]["hopcap"]["revision"]) == 40


def test_lablp_leg_runs_the_fastlock_suite_on_the_adrv9361_image():
    """The lablp-adrv9361 leg is dispatch/schedule only like the rest of hw-test.yml,
    shares lablp's concurrency group with the Kuiper leg, and runs with
    DATAX_HW_IMAGE=adrv9361 so the fastlock tests do not skip."""
    wf = (ROOT / ".github" / "workflows" / "hw-test.yml").read_text()
    assert "options: [all, tron, zc706, lablp, lablp-adrv9361]" in wf
    assert 'scripts/hw/lablp-run.sh "$OUT"' in wf
    leg = wf[wf.index("\n  lablp-adrv9361:"):]
    assert "group: libdatax-hw-lablp" in leg
    assert "group: libdatax-hw-${{ matrix.name }}" in wf   # the Kuiper lablp leg's group
    run = (ROOT / "scripts" / "hw" / "lablp-run.sh").read_text()
    assert "image=adrv9361" in run and 'DATAX_HW_IMAGE="$image"' in run
    assert "--part adrv9361z7035 --carrier adrv1crr-fmc --mode uri" in run
    session = (ROOT / "scripts" / "hw" / "lablp_session.py").read_text()
    assert "tests/hardware/test_hw_fastlock.py" in session


def test_lablp_vrt_bring_up_exports_what_the_vrt_test_reads(monkeypatch, tmp_path):
    """lablp_session.vrt_bring_up runs hopcap's stages in bring_up's order and
    exports every DATAX_HW_VRT_* the VRT RX test reads."""
    import sys
    import types
    from dataclasses import dataclass

    @dataclass
    class FramerConfig:
        dest_ip: str = "192.0.2.2"
        dest_port: int = 4991
        stream_id: int = 0x01000000

        @classmethod
        def for_platform(cls, plat):
            return cls()

    mods = {n: types.ModuleType(n) for n in
            ("hopcap", "hopcap.framer", "hopcap.lab", "hopcap.lab.lablp", "hopcap.transport")}
    mods["hopcap.framer"].FramerConfig = FramerConfig
    mods["hopcap.lab.lablp"].Artifacts = mods["hopcap.lab.lablp"].LablpSession = object
    mods["hopcap.lab.lablp"].target_from_uri = str
    mods["hopcap.transport"].PasswordSshShell = object
    for n, m in mods.items():
        monkeypatch.setitem(sys.modules, n, m)
    monkeypatch.setenv("DATAX_HW_OUT", str(tmp_path))
    monkeypatch.setenv("DATAX_HW_IMAGE", "adrv9361")
    monkeypatch.setenv("DATAX_LAB_IMAGE_DIR", str(tmp_path))
    spec = importlib.util.spec_from_file_location("lablp_session",
                                                  ROOT / "scripts" / "hw" / "lablp_session.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)

    class Session:
        plat = None
        order = []

        def _framer_io(self):
            return "sysfs", "mmio"

        def stage(self, name, fn):
            self.order.append(name)
            return fn()

        configure_radio = rx_buffer = host_receiver = lambda self: {}
        link = lambda self, fs, mmio, cfg: {}  # noqa: E731

        def timebase(self, fs, mmio, cfg):
            return {"armed": {"after_arm": {"ps_per_sample_q32": 279620266666}},
                    "pps_period": {"beats_per_pps": 15360012}}

    s = Session()
    env = mod.vrt_bring_up(s)
    assert tuple(s.order) == mod.VRT_STAGES
    assert env["DATAX_HW_VRT"] == "1" and env["DATAX_HW_VRT_BEATS_PER_PPS"] == "15360012"
    assert env["DATAX_HW_VRT_STREAM_ID"] == "0x01000000"
    test = (ROOT / "tests" / "hardware" / "test_hw_vrt_rx.py").read_text()
    for key in env:
        assert f'"{key}"' in test or f'e["{key}"]' in test, key
    assert mod.VRT_TESTS == ["tests/hardware/test_hw_vrt_rx.py"]
