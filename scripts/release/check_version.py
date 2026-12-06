#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check that every place that states the libdatax version agrees.

The version lives in four places: CMakeLists.txt (project VERSION, which sets
the shared-object version), include/datax/datax.h (DATAX_VERSION_MAJOR/MINOR,
which datax_context_get_version() reports), pyproject.toml (the Python
package) and CHANGELOG.md (a section per release). This script fails if they
disagree.

    check_version.py                 the four agree; CHANGELOG has a section
    check_version.py --tag v0.1.0    also: the tag names this version, the
                                     CHANGELOG section is dated, and the
                                     release record exists (docs/releases/)
    check_version.py --notes         print the CHANGELOG section (release notes)
    check_version.py --print         print the version
"""
import argparse
import re
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]

_SECTION = re.compile(r"^## \[(?P<ver>[^\]]+)\](?: - (?P<date>.+))?$", re.M)
_DATE = re.compile(r"^\d{4}-\d{2}-\d{2}$")


def cmake_version(root=ROOT):
    text = (root / "CMakeLists.txt").read_text()
    m = re.search(r"project\(\s*libdatax\s+VERSION\s+(\d+\.\d+\.\d+)", text)
    if not m:
        raise SystemExit("CMakeLists.txt: no 'project(libdatax VERSION x.y.z'")
    return m.group(1)


def header_version(root=ROOT):
    text = (root / "include" / "datax" / "datax.h").read_text()
    out = []
    for part in ("MAJOR", "MINOR"):
        m = re.search(r"#define\s+DATAX_VERSION_%s\s+(\d+)" % part, text)
        if not m:
            raise SystemExit("datax.h: no DATAX_VERSION_%s" % part)
        out.append(m.group(1))
    return ".".join(out)


def pyproject_version(root=ROOT):
    with open(root / "pyproject.toml", "rb") as f:
        return tomllib.load(f)["project"]["version"]


def changelog_sections(root=ROOT):
    """[(version, date or None, body)] in file order."""
    text = (root / "CHANGELOG.md").read_text()
    marks = list(_SECTION.finditer(text))
    out = []
    for i, m in enumerate(marks):
        end = marks[i + 1].start() if i + 1 < len(marks) else len(text)
        body = text[m.end():end]
        # drop the link-reference footer if it trails the last section
        body = re.split(r"^\[[^\]]+\]: ", body, maxsplit=1, flags=re.M)[0]
        out.append((m.group("ver"), (m.group("date") or "").strip() or None, body.strip()))
    return out


def problems(tag=None, root=ROOT):
    """Every disagreement, as a list of sentences (empty when consistent)."""
    errs = []
    version = cmake_version(root)
    major_minor = ".".join(version.split(".")[:2])
    if header_version(root) != major_minor:
        errs.append("datax.h says %s, CMakeLists.txt says %s"
                    % (header_version(root), version))
    if pyproject_version(root) != version:
        errs.append("pyproject.toml says %s, CMakeLists.txt says %s"
                    % (pyproject_version(root), version))
    sections = {v: (d, b) for v, d, b in changelog_sections(root)}
    if version not in sections:
        errs.append("CHANGELOG.md has no '## [%s]' section" % version)
    if tag is not None:
        if tag != "v" + version:
            errs.append("tag %s does not name version %s (expected v%s)"
                        % (tag, version, version))
        date = sections.get(version, (None, ""))[0]
        if not date or not _DATE.match(date):
            errs.append("CHANGELOG.md section [%s] is not dated (want '## [%s] - YYYY-MM-DD')"
                        % (version, version))
        record = root / "docs" / "releases" / ("v" + version)
        for name in ("release-pins.json", "checklist.md"):
            if not (record / name).is_file():
                errs.append("missing release record %s" % (record / name).relative_to(root))
    return errs


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--tag", help="release tag being cut, e.g. v0.1.0")
    ap.add_argument("--notes", action="store_true", help="print the release notes")
    ap.add_argument("--print", dest="print_version", action="store_true",
                    help="print the version")
    args = ap.parse_args(argv)
    if args.print_version:
        print(cmake_version())
        return 0
    if args.notes:
        version = cmake_version()
        for v, _date, body in changelog_sections():
            if v == version:
                print(body)
                return 0
        print("CHANGELOG.md has no section for %s" % version, file=sys.stderr)
        return 1
    errs = problems(args.tag)
    for e in errs:
        print("check_version: " + e, file=sys.stderr)
    if not errs:
        print("check_version: libdatax %s is consistent%s"
              % (cmake_version(), " for " + args.tag if args.tag else ""))
    return 1 if errs else 0


if __name__ == "__main__":
    sys.exit(main())
