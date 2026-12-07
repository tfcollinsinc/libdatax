# SPDX-License-Identifier: MIT
"""Inside an ``adi-lg request --mode uri`` session on place lablp: load hopcap's
adrv9361 image over the booted stock Kuiper (hopcap.lab.lablp: vermagic check,
push, FPGA-manager load, overlay, Tick and vrt49 modules, network IIO check),
then run the FastLock hardware tests against it. adi-lg releases and powers the
board off afterwards, which also undoes the load (the SD card is never
written). Called by lablp-run.sh."""

import os
import subprocess
import sys
import tempfile
from pathlib import Path

from hopcap.lab.lablp import Artifacts, LablpSession, target_from_uri
from hopcap.transport import PasswordSshShell

ROOT = Path(__file__).resolve().parents[2]
OUT = Path(os.environ["DATAX_HW_OUT"])
IMAGE = os.environ["DATAX_HW_IMAGE"]
FILES = Path(os.environ["DATAX_LAB_IMAGE_DIR"])
# What lablp's FastLock bench runs validated: the fastlock suite, and the caps
# row (unmarked, so it is named here).
TESTS = ["tests/hardware/test_hw_fastlock.py",
         "tests/hardware/test_hw_stream_smoke.py::test_caps_row"]


def main() -> int:
    uri = os.environ.get("IIO_URI", "")
    if not uri:
        print("### adi-lg exported no IIO_URI", flush=True)
        return 4
    bringup = OUT / f"bringup-lablp-{IMAGE}"
    # ssh control socket and askpass stay out of the uploaded outputs
    shell = PasswordSshShell(f"root@{target_from_uri(uri)}",
                             work_dir=Path(tempfile.mkdtemp(prefix="lablp-ssh-")))
    session = LablpSession(
        shell=shell,
        iio_uri=uri,
        artifacts=Artifacts(FILES / "system_top.bin",
                            FILES / "axi_timed_command_scheduler.ko",
                            FILES / "iio-vrt49-buffer.ko",
                            overlay_dtbo=FILES / "hopcap.dtbo"),
        evidence=bringup,
    )
    try:
        session.artifacts.check()
        for name in ("connect", "push", "load", "devices"):
            session.stage(name, getattr(session, name))
    except Exception as exc:  # the stage record holds the detail
        print(f"### runtime load failed: {type(exc).__name__}: {exc}", flush=True)
        return 3
    finally:
        shell.close()
    print("### adrv9361 image loaded; running tests/hardware (fastlock)", flush=True)
    lib = ROOT / "libiio" / "build"
    env = dict(os.environ,
               DATAX_LIBRARY=str(ROOT / "build" / "libdatax.so"),
               DATAX_LIBIIO_LIB=str(lib / "libiio.so.1"),
               LD_LIBRARY_PATH=str(lib),
               DATAX_HW_URI=uri,
               DATAX_HW_REQUIRE="1",
               DATAX_HW_EVIDENCE=str(OUT / f"evidence-lablp-{IMAGE}.json"))
    rc = subprocess.call([sys.executable, "-m", "pytest", *TESTS, "-v", "-rs",
                          "-p", "no:cacheprovider",
                          f"--junitxml={OUT / f'junit-lablp-{IMAGE}.xml'}"],
                         cwd=ROOT, env=env, timeout=1800)
    print("### pytest rc", rc, flush=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
