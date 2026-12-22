# SPDX-License-Identifier: MIT
"""Run iiod-emu on a free port for pytest.

    with Emulator(Path("tests/emu/tick.xml")) as uri:
        ...  # uri == "ip:127.0.0.1:<port>"

Needs DATAX_LIBIIO_BUILD (libiio build tree containing iiod-emu/iiod-emu).

Port allocation strategy:
- Under pytest-xdist: derive a worker-scoped port band from PYTEST_XDIST_WORKER
  to avoid cross-worker collisions. Each worker gets a disjoint band of 200 ports.
- Outside pytest-xdist (CTest, serial): bind an ephemeral port (:0), close the
  socket immediately, then start iiod-emu with a bounded retry loop to handle
  TOCTOU races from port reuse.
"""
import errno
import os
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path

# Port allocation for worker-scoped isolation under pytest-xdist.
_WORKER_BAND = 200  # ports per worker; ample for sequential emu spawns per worker
_BAND_BASE = 32768  # disjoint from typical ephemeral range (49152–65535)


def _worker_index() -> int | None:
    """Extract xdist worker index from PYTEST_XDIST_WORKER env.

    Returns 0 for master (non-xdist), 1 for gw0, 2 for gw1, etc.
    Returns None if xdist is not available (e.g., in CTest or serial runs).
    """
    worker = os.environ.get("PYTEST_XDIST_WORKER")
    if worker is None:
        return None
    if worker == "master":
        return 0
    return int(worker[2:]) + 1  # gw0 -> 1, gw1 -> 2, ...


def _band_base(worker_idx: int) -> int:
    """Compute the base port for a worker's band.

    Args:
        worker_idx: Worker index from _worker_index()

    Returns the port number for the base of this worker's band.
    """
    return _BAND_BASE + worker_idx * _WORKER_BAND


def _find_free_port_in_band(worker_idx: int) -> int:
    """Allocate a free port from a worker's disjoint band.

    Args:
        worker_idx: Worker index from _worker_index()

    Returns the port number. Raises RuntimeError if no port is available.
    Each xdist worker scans only its own band, eliminating cross-worker
    collisions that caused the original ECONNREFUSED failures.
    """
    base = _band_base(worker_idx)
    for offset in range(_WORKER_BAND):
        port = base + offset
        sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            # Do NOT use SO_REUSEADDR: a clean bind proves the port is free.
            sock.bind(("127.0.0.1", port))
            sock.close()
            return port
        except OSError as e:
            if e.errno in (errno.EADDRINUSE, errno.EADDRNOTAVAIL):
                sock.close()
                continue
            raise
    raise RuntimeError(
        f"no free port in worker band {base}..{base + _WORKER_BAND}")


def _find_free_port_ephemeral() -> int:
    """Allocate an ephemeral port by binding to :0 and immediately closing.

    Returns the port number. This strategy is used outside pytest-xdist
    (e.g., in CTest or serial runs) where worker isolation isn't applicable.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
        sock.close()
        return port
    finally:
        sock.close()


class Emulator:
    def __init__(self, xml: Path):
        self.xml = Path(xml)
        self.proc = None
        self.uri = None
        self._log = None
        self._tmpdir = None

    def __enter__(self) -> str:
        build = os.environ.get("DATAX_LIBIIO_BUILD")
        emu = Path(build or "") / "iiod-emu" / "iiod-emu"
        if not build or not emu.is_file():
            raise RuntimeError("iiod-emu not found (set DATAX_LIBIIO_BUILD)")
        if not self.xml.is_file():
            raise FileNotFoundError(self.xml)

        # Create a unique temp dir for this emulator instance (per-worker isolation).
        # This isolates UNIX sockets, PID files, and XML fixtures.
        self._tmpdir = tempfile.TemporaryDirectory()

        env = dict(os.environ)
        ld = env.get("LD_LIBRARY_PATH")
        env["LD_LIBRARY_PATH"] = build + (":" + ld if ld else "")
        # Set the temp dir as the emulator's working directory for UNIX sockets
        env["TMPDIR"] = self._tmpdir.name

        self._log = tempfile.TemporaryFile()
        try:
            # Determine port allocation strategy based on pytest-xdist availability
            worker_idx = _worker_index()

            for attempt in range(5):
                # Allocate a port using the appropriate strategy
                if worker_idx is not None:
                    # Under pytest-xdist: use worker-scoped band
                    port = _find_free_port_in_band(worker_idx)
                else:
                    # Outside pytest-xdist (CTest, serial): use ephemeral with retry
                    port = _find_free_port_ephemeral()

                # Start iiod-emu with the allocated port.
                # We'll verify it's actually listening before returning.
                self.proc = subprocess.Popen(
                    [str(emu), "-p", str(port), f"emu:{self.xml}"],
                    stdout=self._log, stderr=subprocess.STDOUT, env=env)

                if self._wait_for_port_ready(port):
                    self.uri = f"ip:127.0.0.1:{port}"
                    return self.uri
                self._kill()
            self._log.seek(0)
            raise RuntimeError("iiod-emu failed to start: "
                               + self._log.read().decode(errors="replace"))
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def _wait_for_port_ready(self, port: int) -> bool:
        """Wait for iiod-emu to be ready on the given port.

        Readiness is verified by both:
        1. A successful TCP connect to the port (confirms listening socket exists)
        2. The emulator's own "Listening on port" log line (confirms protocol-ready state)

        Returns True if successful, False if the process dies or times out.
        """
        deadline = time.monotonic() + 10
        log_verified = False

        while time.monotonic() < deadline:
            # First, check if the process is still alive
            if self.proc.poll() is not None:
                return False

            # Check the log for the readiness marker (once per check to avoid
            # repeated re-reads; we accumulate this check as we iterate).
            if not log_verified:
                self._log.seek(0)
                log_content = self._log.read().decode(errors="replace")
                if "Listening on port" in log_content:
                    log_verified = True

            # Attempt a TCP connect to verify the listening socket
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                sock.close()
                # Both checks have passed: log line confirmed and TCP connect succeeded
                if log_verified:
                    return True
                # TCP connect succeeded, but log not verified yet; keep waiting
            except (OSError, socket.timeout):
                # TCP connect failed; keep retrying
                pass

            time.sleep(0.1)
        return False

    def _kill(self):
        if self.proc is not None:
            self.proc.kill()
            self.proc.wait()
            self.proc = None

    def __exit__(self, *exc):
        self._kill()
        if self._log is not None:
            self._log.close()
            self._log = None
        if self._tmpdir is not None:
            self._tmpdir.cleanup()
            self._tmpdir = None
        return False
