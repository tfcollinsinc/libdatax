# libdatax vX.Y.Z release checklist

Copy to `docs/releases/vX.Y.Z/checklist.md` and fill every Evidence cell with a
link or a written value: an empty cell is an unfinished review. The items are
the SDK's [release checklist](https://tfcollinsinc.github.io/datax-sdr-docs/checklists.html#release-checklist);
see [RELEASING.md](../../RELEASING.md) for the procedure.

- Release commit:
- Hardware run(s):
- Reviewed by / date:

| Item | Verifies | Evidence recorded |
|---|---|---|
| Version pinning recorded: HDL release, Vivado version, kernel commit, bitstream hash plus library versions (`release-pins.json`, `release_pins.py check` clean or every gap explained below) | REQ-TEST-024 | |
| Runbooks current on every shipped platform (`docs/hardware.md`, the SDK platform pages) | REQ-DOC-004 | |
| Newcomer walkthrough executed on real hardware; time measured against the 15 min bar | REQ-OOBE-006, REQ-OOBE-007 | |
| Capability-matrix audit: nothing in `support.json` above its evidence level | REQ-DOC-003 | |
| Changelog complete for user-visible changes (`CHANGELOG.md` section dated) | REQ-DOC-008 | |
| Examples gallery green in CI | REQ-OOBE-008 | |
| Completed checklist archived with the release artifacts (attached to the GitHub release by `release.yml`) | REQ-PROC-009 | |

## Accepted gaps

One line per `release_pins.py check` finding that ships anyway, with the reason
and the issue that closes it.
