#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build and check the release pins of a libdatax release.

A release pin says exactly what was tested together on one board and image:
the libdatax and libiio revisions, the HDL build, the kernel, iiod, the boot
file hashes and the hardware-suite result (REQ-TEST-024). The SDK's README
asks for one per validated platform and image, recorded after the release
checklist has run.

The pins are built from the outputs hw-test.yml already uploads: each
evidence-<name>.json (written by tests/hardware/conftest.py) and its
junit-<name>.xml. For tron images the boot file hashes come from
tests/hardware/images.json, which tron-run.sh enforces.

    release_pins.py build --release 0.1.0 DIR... -o docs/releases/v0.1.0/release-pins.json
    release_pins.py check docs/releases/v0.1.0/release-pins.json [--commit SHA]

`check` fails on a failed or errored test, on records from different libdatax
commits (or not from --commit), and on any REQ-TEST-024 field left unknown.
"""
import argparse
import json
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCHEMA = 1

_SHA256 = re.compile(r"^[0-9a-f]{64}$")
_HEX_REV = re.compile(r"^[0-9a-f]{7,40}$")
# "[proj] on [carrier] git branch [b] git [sha] clean [date] UTC" (ADI HDL system ID)
_HDL_ID = re.compile(
    r"\[(?P<project>[^\]]*)\] on \[(?P<variant>[^\]]*)\] git branch \[(?P<branch>[^\]]*)\]"
    r" git \[(?P<commit>[0-9a-f]*)\] (?P<state>\w+) \[(?P<built>[^\]]*)\]")
# Boot-file keys in DATAX_HW_IMAGE_HASHES, mapped to images.json file names.
_HASH_KEYS = {"bit": "system_top.bit", "Image": "Image", "dtb": "system.dtb"}

# What a release pin must name (REQ-TEST-024 plus the library revisions).
REQUIRED = ("libdatax.commit", "libiio.revision", "hdl.commit", "kernel", "iiod",
            "boot_files")


def junit_counts(path):
    """{tests, passed, failed, errors, skipped} summed over every testsuite."""
    root = ET.parse(path).getroot()
    suites = [root] if root.tag == "testsuite" else root.iter("testsuite")
    c = {"tests": 0, "failed": 0, "errors": 0, "skipped": 0}
    failed_names = []
    for s in suites:
        c["tests"] += int(s.get("tests", 0))
        c["failed"] += int(s.get("failures", 0))
        c["errors"] += int(s.get("errors", 0))
        c["skipped"] += int(s.get("skipped", 0))
        for case in s.iter("testcase"):
            if case.find("failure") is not None or case.find("error") is not None:
                failed_names.append(case.get("name"))
    c["passed"] = c["tests"] - c["failed"] - c["errors"] - c["skipped"]
    c["failures"] = failed_names
    return c


def parse_hdl(system_id):
    m = _HDL_ID.search(system_id or "")
    if not m:
        return {"system_id": system_id, "commit": None}
    d = m.groupdict()
    return {"system_id": system_id, "project": d["project"], "variant": d["variant"],
            "branch": d["branch"], "commit": d["commit"] or None,
            "clean": d["state"] == "clean", "built": d["built"]}


def parse_hashes(text):
    """'bit=<sha> Image=<sha> dtb=<sha>' -> {file: sha}; non-hash values are dropped."""
    out = {}
    for tok in (text or "").split():
        k, sep, v = tok.partition("=")
        if sep and _SHA256.match(v):
            out[_HASH_KEYS.get(k, k)] = v
    return out


def build_record(evidence_path, junit_path, images, libiio_repo):
    ev = json.loads(Path(evidence_path).read_text())
    ctx = ev.get("iio_context") or {}
    attrs = ctx.get("attributes") or {}
    name = Path(evidence_path).stem[len("evidence-"):]
    place = name.split("-", 1)[0]
    image = ev.get("image") or "unknown"
    boot = parse_hashes(ev.get("image_hashes"))
    pinned = (images.get(place) or {}).get(image) if isinstance(images.get(place), dict) else None
    notes = []
    if pinned:
        for f, sha in pinned.get("files", {}).items():
            if f in boot and boot[f] != sha:
                notes.append("%s hash in evidence differs from images.json" % f)
            boot.setdefault(f, sha)
        if pinned.get("xsa"):
            boot.setdefault("xsa", pinned["xsa"])
    elif ev.get("image_hashes") and not boot:
        notes.append("boot files not hashed: " + ev["image_hashes"])
    rec = {
        "name": name,
        "place": place,
        "platform": attrs.get("hw_carrier"),
        "image": image,
        "pps_source": ev.get("pps_source"),
        "libdatax": {"version": ev.get("libdatax_version"), "commit": ev.get("libdatax_commit")},
        "libiio": {"repository": libiio_repo, "revision": ev.get("libiio_pin")},
        "hdl": parse_hdl(attrs.get("hdl_system_id")),
        "vivado": (pinned or {}).get("vivado"),
        "kernel": attrs.get("local,kernel"),
        "iiod": ctx.get("version"),
        "boot_files": boot,
        "tests": junit_counts(junit_path) if junit_path and Path(junit_path).is_file() else None,
        "evidence": str(evidence_path),
    }
    if pinned and pinned.get("provenance"):
        rec["provenance"] = pinned["provenance"]
    if notes:
        rec["notes"] = notes
    return rec


def collect(dirs):
    """[(evidence.json, junit.xml or None)] from every directory given."""
    pairs = []
    for d in dirs:
        for ev in sorted(Path(d).glob("evidence-*.json")):
            junit = ev.with_name("junit-" + ev.stem[len("evidence-"):] + ".xml")
            pairs.append((ev, junit if junit.is_file() else None))
    return pairs


def build(release, dirs, root=ROOT):
    images = json.loads((root / "tests" / "hardware" / "images.json").read_text())
    pins = json.loads((root / "pins.json").read_text())
    libiio_repo = pins.get("libiio", {}).get("repository")
    records = [build_record(ev, ju, images, libiio_repo) for ev, ju in collect(dirs)]
    for r in records:
        try:
            r["evidence"] = str(Path(r["evidence"]).resolve().relative_to(root))
        except ValueError:
            pass
    return {"schema": SCHEMA, "release": release, "records": records}


def _get(rec, dotted):
    v = rec
    for k in dotted.split("."):
        v = v.get(k) if isinstance(v, dict) else None
    return v


def check(doc, commit=None):
    """Every reason these pins cannot back a release (empty when they can)."""
    errs = []
    records = doc.get("records") or []
    if not records:
        return ["no records"]
    commits = {_get(r, "libdatax.commit") for r in records}
    if len(commits) > 1:
        errs.append("records come from different libdatax commits: %s"
                    % ", ".join(sorted(c or "unknown" for c in commits)))
    for r in records:
        who = r.get("name", "?")
        for field in REQUIRED:
            v = _get(r, field)
            if v in (None, "", {}, "unknown"):
                errs.append("%s: %s is unknown" % (who, field))
        rev = _get(r, "libdatax.commit") or ""
        if commit and not (rev and (rev.startswith(commit) or commit.startswith(rev))):
            errs.append("%s: tested libdatax %s, release is %s" % (who, rev[:12] or "unknown", commit[:12]))
        for f, sha in (r.get("boot_files") or {}).items():
            if not _SHA256.match(sha or ""):
                errs.append("%s: boot file %s has no SHA-256" % (who, f))
        t = r.get("tests")
        if not t:
            errs.append("%s: no junit result" % who)
        elif t["failed"] or t["errors"]:
            errs.append("%s: %d failed, %d errors (%s)" % (who, t["failed"], t["errors"],
                                                          ", ".join(t.get("failures", []))))
        elif t["passed"] == 0:
            errs.append("%s: nothing passed" % who)
    return errs


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="pins from hw-test.yml outputs")
    b.add_argument("--release", required=True, help="version, e.g. 0.1.0")
    b.add_argument("-o", "--out", help="write here instead of stdout")
    b.add_argument("dirs", nargs="+", help="directories holding evidence-*.json and junit-*.xml")
    c = sub.add_parser("check", help="fail unless the pins can back a release")
    c.add_argument("pins")
    c.add_argument("--commit", help="the libdatax commit being released")
    args = ap.parse_args(argv)

    if args.cmd == "build":
        doc = build(args.release, args.dirs)
        text = json.dumps(doc, indent=2, sort_keys=True) + "\n"
        if args.out:
            Path(args.out).parent.mkdir(parents=True, exist_ok=True)
            Path(args.out).write_text(text)
        else:
            sys.stdout.write(text)
        for e in check(doc):
            print("release_pins: warning: " + e, file=sys.stderr)
        return 0
    doc = json.loads(Path(args.pins).read_text())
    errs = check(doc, args.commit)
    for e in errs:
        print("release_pins: " + e, file=sys.stderr)
    if not errs:
        print("release_pins: %d records back release %s" % (len(doc["records"]), doc.get("release")))
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
