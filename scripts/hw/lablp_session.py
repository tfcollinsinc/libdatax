# SPDX-License-Identifier: MIT
"""Inside an ``adi-lg request --mode uri`` session on place lablp: load hopcap's
adrv9361 image over the booted stock Kuiper (hopcap.lab.lablp: vermagic check,
push, FPGA-manager load, overlay, Tick and vrt49 modules, network IIO check),
then run the FastLock hardware tests against it. Then prepare the board side
of the VRT path (radio, the RX DMA held open, the receiver address: hopcap's
stages) and run the VRT RX test (tests/hardware/test_hw_vrt_rx.py,
datax_sdk_sdr#13), its own JUnit file; libdatax's datax_device_bind_vrt does
the framer, time base and Tick alignment there. adi-lg releases and powers the board off
afterwards, which also undoes the load (the SD card is never written). Called
by lablp-run.sh."""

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
VRT_TESTS = ["tests/hardware/test_hw_vrt_rx.py"]
# hopcap's bring-up stages that are outside libdatax: the radio, the RX DMA
# held open on the board (the framer's tap), and the receiver address on this
# host. libdatax's datax_device_bind_vrt does the framer endpoint, the time
# base and the Tick alignment itself (hopcap's link and timebase stages).
VRT_STAGES = ("radio", "rx_buffer", "host_receiver")


def vrt_bring_up(session) -> dict:
    """The board side of the VRT path; the test's DATAX_HW_VRT_* env."""
    from hopcap.framer import FramerConfig

    fcfg = FramerConfig.for_platform(session.plat)
    session.stage("radio", session.configure_radio)
    session.stage("rx_buffer", session.rx_buffer)
    session.stage("host_receiver", session.host_receiver)
    return {"DATAX_HW_VRT": "1",
            "DATAX_HW_VRT_BIND": fcfg.dest_ip,
            "DATAX_HW_VRT_BOARD": fcfg.source_ip,
            "DATAX_HW_VRT_PORT": str(fcfg.dest_port),
            "DATAX_HW_VRT_MTU": str(fcfg.mtu_bytes),
            "DATAX_HW_VRT_PPS_SOURCE": fcfg.pps_source}


def run_pytest(tests, env, junit) -> int:
    rc = subprocess.call([sys.executable, "-m", "pytest", *tests, "-v", "-rs",
                          "-p", "no:cacheprovider", f"--junitxml={OUT / junit}"],
                         cwd=ROOT, env=env, timeout=1800)
    print("### pytest rc", rc, flush=True)
    return rc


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
    rc = run_pytest(TESTS, env, f"junit-lablp-{IMAGE}.xml")

    # The VRT RX path: its own bring-up and JUnit file, after the FastLock
    # suite (the Tick alignment moves Tick's epoch).
    shell = PasswordSshShell(f"root@{target_from_uri(uri)}",
                             work_dir=Path(tempfile.mkdtemp(prefix="lablp-ssh-")))
    session.shell = shell
    try:
        vrt_env = vrt_bring_up(session)
    except Exception as exc:  # the stage record holds the detail
        print(f"### VRT bring-up failed: {type(exc).__name__}: {exc}", flush=True)
        shell.close()
        return rc or 5
    print("### VRT link up; running tests/hardware (vrt)", flush=True)
    try:
        vrt_rc = run_pytest(VRT_TESTS, dict(env, **vrt_env,
                                            DATAX_HW_EVIDENCE=str(OUT / f"evidence-lablp-{IMAGE}-vrt.json")),
                            f"junit-lablp-{IMAGE}-vrt.xml")
    finally:
        shell.close()
    return rc or vrt_rc


if __name__ == "__main__":
    sys.exit(main())
