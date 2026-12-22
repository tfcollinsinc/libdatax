# SPDX-License-Identifier: MIT
"""Run iiod-emu on a free port for pytest.

    with Emulator(Path("tests/emu/tick.xml")) as uri:
        ...  # uri == "ip:127.0.0.1:<port>"

Needs DATAX_LIBIIO_BUILD (libiio build tree containing iiod-emu/iiod-emu).
"""
import os
import re
import socket
import subprocess
import tempfile
import time
from pathlib import Path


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
            for _ in range(5):
                # Let iiod-emu choose its own port (port 0 means "bind to any available").
                # This avoids the TOCTOU race: we don't probe for a free port ourselves.
                self.proc = subprocess.Popen(
                    [str(emu), "-p", "0", f"emu:{self.xml}"],
                    stdout=self._log, stderr=subprocess.STDOUT, env=env)
                port = self._wait_and_parse_port()
                if port:
                    self.uri = f"ip:127.0.0.1:{port}"
                    return self.uri
                self._kill()
            self._log.seek(0)
            raise RuntimeError("iiod-emu failed to start: "
                               + self._log.read().decode(errors="replace"))
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def _wait_and_parse_port(self) -> str | None:
        """Wait for iiod-emu to log 'Listening on port <port>' and return the port.
        Returns None if the process dies or times out."""
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                return None
            # Check if iiod-emu has logged the port announcement
            self._log.seek(0)
            output = self._log.read().decode(errors="replace")
            match = re.search(r"Listening on port (\d+)", output)
            if match:
                port = match.group(1)
                # Verify the port is actually listening
                try:
                    socket.create_connection(("127.0.0.1", int(port)), 1).close()
                    return port
                except OSError:
                    pass
            time.sleep(0.1)
        return None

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
