# Releasing libdatax

A release is a tag `vX.Y.Z` on `main` plus a GitHub release that carries the
source, the Python package, the release pins and the completed release
checklist. The SDK's [release checklist](https://tfcollinsinc.github.io/datax-sdr-docs/checklists.html#release-checklist)
says what must be true; this page is how to get there in this repository.

## What a release contains

| Artifact | Made by | Why |
|---|---|---|
| `libdatax-X.Y.Z.tar.gz` | `release.yml` (`git archive`) | The C library source at the tag; build it with CMake against the pinned libiio fork. |
| `datax-X.Y.Z.tar.gz`, `datax-X.Y.Z-py3-none-any.whl` | `release.yml` (`python -m build`) | The ctypes Python package. It loads an installed `libdatax.so` (or `DATAX_LIBRARY`). |
| `release-pins.json` | `scripts/release/release_pins.py` | Per board and image: libdatax and libiio revisions, HDL commit, kernel, iiod, boot file hashes, suite result (REQ-TEST-024). |
| `checklist.md` | you, from the template | The completed release checklist (REQ-PROC-009). |
| `SHA256SUMS` | `release.yml` | Hashes of everything above. |

The release notes are the version's section of [CHANGELOG.md](CHANGELOG.md).

## Versions

`CMakeLists.txt` (`project(libdatax VERSION X.Y.Z)`) is the source of truth.
`include/datax/datax.h` (`DATAX_VERSION_MAJOR`/`MINOR`), `pyproject.toml` and
a `## [X.Y.Z]` section in `CHANGELOG.md` must agree;
`scripts/release/check_version.py` checks this in CI on every push. While the
major version is 0, a minor bump may break the API; the shared object's
SONAME follows the major version.

## Steps

1. **Pick the release commit** on `main`, with CI green.
2. **Run the hardware suite on that commit** on every board in the release:
   `gh workflow run hw-test.yml -R tfcollinsinc/libdatax -f place=all`. Download
   the run's `hw-*` artifacts into `docs/evidence/release/vX.Y.Z/` and write its
   `README.md` the way the other `docs/evidence/ci/` folders do.
3. **Build the pins** and check them against the release commit:

   ```sh
   python3 scripts/release/release_pins.py build --release X.Y.Z \
       docs/evidence/release/vX.Y.Z -o docs/releases/vX.Y.Z/release-pins.json
   python3 scripts/release/release_pins.py check docs/releases/vX.Y.Z/release-pins.json \
       --commit <release commit>
   ```

   `check` names every gap: a failed test, a field it could not read, a board
   whose boot files have no hash. Fix the gap or record why it is accepted in
   the checklist; do not edit the JSON by hand.
4. **Fill in the checklist.** Copy `docs/releases/TEMPLATE-checklist.md` to
   `docs/releases/vX.Y.Z/checklist.md` and fill every Evidence cell. The
   newcomer walkthrough is timed on real hardware.
5. **Date the changelog section** (`## [X.Y.Z] - YYYY-MM-DD`), move anything
   under `[Unreleased]` that ships into it, and merge steps 2 to 5 as one PR.
6. **Dry run.** `gh workflow run release.yml -R tfcollinsinc/libdatax` builds
   every artifact from `main` without tagging or publishing; check its
   `release` artifact.
7. **Tag.** `git tag -s vX.Y.Z <merge commit> && git push origin vX.Y.Z`.
   `release.yml` refuses a tag whose version, changelog date or release record
   is missing, builds and tests the tag, and opens a **draft** GitHub release
   with the artifacts.
8. **Publish** the draft after reading it. Then, in
   [datax_sdk_sdr](https://github.com/tfcollinsinc/datax_sdk_sdr): pin libdatax at
   the tag in `sources.json`, link the release pins from the README's "Support
   evidence and release pins", and mark the milestone done in `plan/plan.yaml`.

The tag commit must be the commit the pins were tested on, or a descendant
that changes only `docs/`, `CHANGELOG.md` and `RELEASING.md`. `release.yml`
checks the first case strictly and lists the files changed since the tested
commit in the second, so the reviewer of the draft can see them.
