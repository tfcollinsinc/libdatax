# SPDX-License-Identifier: MIT
"""Release tooling: version consistency and release pins (scripts/release/)."""
import importlib.util
import json
import shutil
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
EVIDENCE = ROOT / "docs" / "evidence" / "ci"


def _load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "scripts" / "release" / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


cv = _load("check_version")
rp = _load("release_pins")


# ---- check_version ----------------------------------------------------------

def test_repository_versions_agree():
    assert cv.problems() == []


def _tree(tmp_path, cmake="0.1.0", header=(0, 1), py="0.1.0", changelog=None):
    (tmp_path / "include" / "datax").mkdir(parents=True)
    (tmp_path / "CMakeLists.txt").write_text("project(libdatax VERSION %s LANGUAGES C)\n" % cmake)
    (tmp_path / "include" / "datax" / "datax.h").write_text(
        "#define DATAX_VERSION_MAJOR %d\n#define DATAX_VERSION_MINOR %d\n" % header)
    (tmp_path / "pyproject.toml").write_text('[project]\nname = "datax"\nversion = "%s"\n' % py)
    (tmp_path / "CHANGELOG.md").write_text(changelog if changelog is not None else
                                           "# Changelog\n\n## [Unreleased]\n\n## [0.1.0] - Unreleased\n\n- x\n")
    return tmp_path


def test_disagreements_are_named(tmp_path):
    errs = cv.problems(root=_tree(tmp_path, header=(0, 2), py="0.1.1"))
    assert any("datax.h says 0.2" in e for e in errs)
    assert any("pyproject.toml says 0.1.1" in e for e in errs)


def test_changelog_needs_a_section(tmp_path):
    errs = cv.problems(root=_tree(tmp_path, changelog="# Changelog\n\n## [Unreleased]\n"))
    assert errs == ["CHANGELOG.md has no '## [0.1.0]' section"]


def test_tag_needs_date_and_record(tmp_path):
    root = _tree(tmp_path)
    errs = cv.problems(tag="v0.1.1", root=root)
    assert any("does not name version 0.1.0" in e for e in errs)
    assert any("is not dated" in e for e in errs)
    assert any("release-pins.json" in e for e in errs)
    assert any("checklist.md" in e for e in errs)


def test_tag_passes_when_complete(tmp_path):
    root = _tree(tmp_path, changelog="# Changelog\n\n## [0.1.0] - 2027-01-29\n\n- x\n")
    rec = root / "docs" / "releases" / "v0.1.0"
    rec.mkdir(parents=True)
    (rec / "release-pins.json").write_text("{}")
    (rec / "checklist.md").write_text("x")
    assert cv.problems(tag="v0.1.0", root=root) == []


def test_notes_are_the_version_section():
    sections = {v: b for v, _d, b in cv.changelog_sections()}
    assert sections[cv.cmake_version()].strip()


# ---- release_pins -----------------------------------------------------------

def test_hdl_system_id_parses():
    h = rp.parse_hdl("[adrv9361z7035_ccfmc] on [lvds] git branch [hdl_2023_r2] git "
                     "[2156ac7e874a1dc321d9f64a325009fafe563419] clean [2024-11-01 20:49:06] UTC")
    assert h["project"] == "adrv9361z7035_ccfmc" and h["branch"] == "hdl_2023_r2"
    assert h["commit"].startswith("2156ac7e") and h["clean"]
    assert rp.parse_hdl("garbage")["commit"] is None


def test_hashes_keep_only_sha256():
    sha = "a" * 64
    assert rp.parse_hashes("bit=%s dtb=%s kuiper=labgrid catalog" % (sha, sha)) == {
        "system_top.bit": sha, "system.dtb": sha}


def test_build_from_committed_evidence():
    doc = rp.build("0.1.0", [EVIDENCE / "2026-11-11-tron", EVIDENCE / "2026-11-23-lablp"])
    by = {r["name"]: r for r in doc["records"]}
    stock = by["tron-stock"]
    # tron boot hashes come from images.json, which tron-run.sh enforces
    images = json.loads((ROOT / "tests" / "hardware" / "images.json").read_text())
    assert stock["boot_files"]["system_top.bit"] == images["tron"]["stock"]["files"]["system_top.bit"]
    assert stock["tests"]["failed"] == 0 and stock["tests"]["passed"] > 0
    assert stock["hdl"]["commit"] and stock["kernel"] and stock["iiod"]
    assert by["lablp"]["boot_files"] == {}   # the Kuiper leg records no hashes yet
    assert stock["evidence"].startswith("docs/evidence/ci/")


def test_check_names_every_gap():
    doc = rp.build("0.1.0", [EVIDENCE / "2026-11-11-tron", EVIDENCE / "2026-11-23-lablp"])
    errs = rp.check(doc, commit="0" * 40)
    assert any("different libdatax commits" in e for e in errs)
    assert any(e.startswith("lablp: boot_files is unknown") for e in errs)
    assert any("release is 000000000000" in e for e in errs)


def test_check_passes_a_complete_set(tmp_path):
    src = EVIDENCE / "2026-12-01-tron-timed-dma"
    for f in src.glob("*-46724171079.*"):
        shutil.copy(f, tmp_path)
    doc = rp.build("0.1.0", [tmp_path])
    commit = doc["records"][0]["libdatax"]["commit"]
    assert rp.check(doc, commit=commit) == []
    assert rp.check(doc, commit=commit[:7]) == []


def test_check_refuses_failures(tmp_path):
    src = EVIDENCE / "2026-11-23-lablp"
    shutil.copy(src / "evidence-lablp.json", tmp_path)
    junit = (src / "junit-lablp.xml").read_text().replace('failures="0"', 'failures="1"', 1)
    (tmp_path / "junit-lablp.xml").write_text(junit)
    errs = rp.check(rp.build("0.1.0", [tmp_path]))
    assert any("1 failed" in e for e in errs)


@pytest.mark.parametrize("doc", [{}, {"records": []}])
def test_check_refuses_empty(doc):
    assert rp.check(doc) == ["no records"]
