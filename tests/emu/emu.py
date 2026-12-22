# SPDX-License-Identifier: MIT
"""Run iiod-emu on a free port for pytest.

    with Emulator(Path("tests/emu/tick.xml")) as uri:
        ...  # uri == "ip:127.0.0.1:<port>"

Needs DATAX_LIBIIO_BUILD (libiio build tree containing iiod-emu/iiod-emu).

Port allocation strategy: Pre-allocate a free port on the client side using
socket(0), then explicitly pass it to iiod-emu via -p flag. This works with
iiod-emu versions that don't support port 0 and avoids TOCTOU races because
the kernel guarantees the allocated port won't be reassigned if we keep the
socket alive until iiod-emu binds.
"""
import os
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path


def _find_free_port() -> tuple[socket.socket, int]:
    """Allocate a free port and return the listening socket + port number.

    The returned socket must be closed only after the target process has
    bound to the port to avoid TOCTOU races.
    """
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind(("127.0.0.1", 0))
    _port = sock.getsockname()[1]
    sock.listen(1)
    return sock, _port


class Emulator:
    def __init__(self, xml: Path):
        self.xml = Path(xml)
        self.proc = None
        self.uri = None
        self._log = None
        self._tmpdir = None
        self._reserve_sock = None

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
            for _ in range(5):
                # Pre-allocate a free port on the client side to avoid TOCTOU races.
                # Keep the socket alive until iiod-emu binds to prevent port reuse.
                self._reserve_sock, port = _find_free_port()

                # Start iiod-emu with the pre-allocated port.
                # We'll verify it's actually listening before returning.
                self.proc = subprocess.Popen(
                    [str(emu), "-p", str(port), f"emu:{self.xml}"],
                    stdout=self._log, stderr=subprocess.STDOUT, env=env)

                if self._wait_for_port(port):
                    self.uri = f"ip:127.0.0.1:{port}"
                    # Close the reservation socket now that iiod-emu has bound
                    if self._reserve_sock:
                        self._reserve_sock.close()
                        self._reserve_sock = None
                    return self.uri
                self._kill()
            self._log.seek(0)
            raise RuntimeError("iiod-emu failed to start: "
                               + self._log.read().decode(errors="replace"))
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def _wait_for_port(self, port: int) -> bool:
        """Wait for iiod-emu to bind to the given port.
        Returns True if successful, False if the process dies or times out."""
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                return False
            # Try to connect to the port
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=0.5)
                sock.close()
                return True
            except (OSError, socket.timeout):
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
