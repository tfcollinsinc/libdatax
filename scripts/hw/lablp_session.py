# SPDX-License-Identifier: MIT
"""Inside an ``adi-lg request --mode uri`` session on place lablp: load hopcap's
adrv9361 image over the booted stock Kuiper (hopcap.lab.lablp: vermagic check,
push, FPGA-manager load, overlay, Tick and vrt49 modules, network IIO check),
then run the FastLock hardware tests against it. Then bring the VRT link up
(the framer's UDP endpoint toward this host, the framer time base on Tick's
PPS, Tick's epoch on the same edge, the RX DMA held open on the board: hopcap's
own bring-up stages) and run the VRT RX test (tests/hardware/test_hw_vrt_rx.py,
datax_sdk_sdr#13), its own JUnit file. adi-lg releases and powers the board off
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
# hopcap's bring-up stages after the load, in its own order (LablpSession.bring_up).
VRT_STAGES = ("radio", "rx_buffer", "link", "host_receiver", "timebase")


def vrt_bring_up(session) -> dict:
    """hopcap's VRT bring-up on the loaded image; the test's DATAX_HW_VRT_* env.
    The framer stays disabled: the test enables it once its socket is bound."""
    from hopcap.framer import FramerConfig

    fcfg = FramerConfig.for_platform(session.plat)
    sysfs, mmio = session._framer_io()
    session.stage("radio", session.configure_radio)
    session.stage("rx_buffer", session.rx_buffer)
    session.stage("link", lambda: session.link(sysfs, mmio, fcfg))
    session.stage("host_receiver", session.host_receiver)
    tb = session.stage("timebase", lambda: session.timebase(sysfs, mmio, fcfg))
    return {"DATAX_HW_VRT": "1",
            "DATAX_HW_VRT_BIND": fcfg.dest_ip,
            "DATAX_HW_VRT_PORT": str(fcfg.dest_port),
            "DATAX_HW_VRT_STREAM_ID": f"0x{fcfg.stream_id:08x}",
            "DATAX_HW_VRT_PS_Q32": str(tb["armed"]["after_arm"]["ps_per_sample_q32"]),
            "DATAX_HW_VRT_BEATS_PER_PPS": str(tb["pps_period"]["beats_per_pps"])}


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
