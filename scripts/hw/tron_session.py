# SPDX-License-Identifier: MIT
"""Inside an adi-lg reservation of place tron: boot the image described by the
VRT49_CORUNDUM_* environment (hopcap.lab.boot), run tests/hardware against the
booted board, then restore the card and power off. Called by tron-run.sh."""

import os
import subprocess
import sys
from pathlib import Path

from hopcap.lab.boot import BootArtifacts, TronSession

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(os.environ["DATAX_HW_OUT"])
IMAGE = os.environ["DATAX_HW_IMAGE"]
# One more boot when the JTAG boot itself fails (never when a test fails). The
# 2026-12-14 schedule lost "tron, stock image" to a ZynqMP U-Boot handoff whose
# xsdb exited non-zero with no output, while the next two boots on the same
# board in the same job were clean. A second failure still fails the step.
BOOT_ATTEMPTS = 2


def boot(attempts: int = BOOT_ATTEMPTS, new_session=None):
    """Boot the image, starting over from a fresh session after a failed boot.
    A failed session is always restored and powered off. Returns (session, shell);
    raises the last boot error."""
    new_session = new_session or (lambda: TronSession(BootArtifacts.from_env(os.environ)))
    for attempt in range(1, attempts + 1):
        session = new_session()
        try:
            return session, session.boot_exact()
        except Exception as exc:
            print(f"### boot attempt {attempt}/{attempts} failed: {type(exc).__name__}: {exc}",
                  flush=True)
            try:
                session.restore_and_power_off()
            except Exception as off_exc:
                print(f"### power-off after failed boot: {type(off_exc).__name__}: {off_exc}",
                      flush=True)
            print("### restored", session.restored_sums, session.restore_error, flush=True)
            if attempt == attempts:
                raise
    raise AssertionError("attempts must be at least 1")


def main() -> int:
    session = None
    rc = 1
    try:
        session, shell = boot()
        bind = os.environ["DATAX_LAB_HTTP_BIND"]
        ip = shell.run(f"ip -4 route get {bind} | sed -n 's/.*src \\([0-9.]*\\).*/\\1/p' | head -1").strip()
        if not ip:
            print("### no board address", flush=True)
            return 4
        print("### board booted; running tests/hardware", flush=True)
        lib = ROOT / "libiio" / "build"
        env = dict(os.environ,
                   DATAX_LIBRARY=str(ROOT / "build" / "libdatax.so"),
                   DATAX_LIBIIO_LIB=str(lib / "libiio.so.1"),
                   LD_LIBRARY_PATH=str(lib),
                   DATAX_HW_URI=f"ip:{ip}",
                   DATAX_HW_REQUIRE="1",
                   DATAX_HW_EVIDENCE=str(OUT / f"evidence-tron-{IMAGE}.json"))
        if IMAGE != "stock":                  # the images with Tick and FHM
            env["DATAX_TRACE"] = "fhm"
        rc = subprocess.call([sys.executable, "-m", "pytest", "tests/hardware", "-v", "-rs",
                              f"--junitxml={OUT / f'junit-tron-{IMAGE}.xml'}"],
                             cwd=ROOT, env=env, timeout=2400)
        print("### pytest rc", rc, flush=True)
    finally:
        if session is not None:
            session.restore_and_power_off()
            print("### restored", session.restored_sums, session.restore_error, flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
