#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Usage: emu.sh <xml> <cmd...>
# Starts iiod-emu on a free port serving <xml>, exports DATAX_TEST_URI, runs
# <cmd...>, always kills the emulator and exits with the command's status.
# Needs DATAX_LIBIIO_BUILD (libiio build tree containing iiod-emu/iiod-emu).
#
# Port allocation strategy:
# - Under pytest-xdist: derive a worker-scoped port band from PYTEST_XDIST_WORKER
#   to avoid cross-worker collisions. Each worker gets a disjoint band of 200 ports.
# - Outside pytest-xdist (CTest, serial): bind an ephemeral port (:0), close the
#   socket immediately, then start iiod-emu with a bounded retry loop to handle
#   TOCTOU races from port reuse.
set -u

if [ $# -lt 2 ]; then
	echo "usage: $0 <xml> <cmd...>" >&2
	exit 2
fi
xml=$1
shift

emu=${DATAX_LIBIIO_BUILD:-}/iiod-emu/iiod-emu
if [ -z "${DATAX_LIBIIO_BUILD:-}" ] || [ ! -x "$emu" ]; then
	echo "emu.sh: iiod-emu not found (set DATAX_LIBIIO_BUILD to the libiio build tree)" >&2
	exit 2
fi
if [ ! -f "$xml" ]; then
	echo "emu.sh: no such fixture: $xml" >&2
	exit 2
fi

log=$(mktemp)
pid=
cleanup() {
	if [ -n "$pid" ]; then
		kill "$pid" 2>/dev/null
		wait "$pid" 2>/dev/null
	fi
	rm -f "$log"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

# Allocate a free port using the appropriate strategy:
# - Under pytest-xdist: allocate from the worker's disjoint band
# - Outside pytest-xdist: allocate an ephemeral port
alloc_port() {
	python3 <<'PYTHON_EOF'
import os, socket, errno, sys

WORKER_BAND = 200
BAND_BASE = 32768

def worker_index():
    # pytest-xdist: PYTEST_XDIST_WORKER = "gw0", "gw1", "master"
    xdist = os.environ.get("PYTEST_XDIST_WORKER", "")
    if xdist and xdist != "master":
        return int(xdist[2:]) + 1  # gw0 -> 1, gw1 -> 2, ...
    # Outside pytest-xdist (CTest, serial): return None to use ephemeral
    return None

idx = worker_index()
if idx is not None:
    # Use worker's disjoint band
    base = BAND_BASE + idx * WORKER_BAND
    for offset in range(WORKER_BAND):
        port = base + offset
        s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            s.bind(("127.0.0.1", port))
            s.close()
            print(port)
            sys.exit(0)
        except OSError as e:
            if e.errno not in (errno.EADDRINUSE, errno.EADDRNOTAVAIL):
                raise
            s.close()
    print(f"no free port in band {base}..{base + WORKER_BAND}", file=sys.stderr)
    sys.exit(1)
else:
    # Use ephemeral port (CTest, serial, or other contexts)
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        print(port)
        sys.exit(0)
    finally:
        s.close()
PYTHON_EOF
}

# Retry loop to handle startup failures and port reuse races
started=0
for attempt in $(seq 1 5); do
	# Allocate the port
	port=$(alloc_port)
	if [ -z "$port" ]; then
		echo "emu.sh: failed to allocate port" >&2
		exit 3
	fi

	# Start iiod-emu with the allocated port
	: >"$log"
	LD_LIBRARY_PATH="$DATAX_LIBIIO_BUILD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
		"$emu" -p "$port" "emu:$xml" >"$log" 2>&1 &
	pid=$!

	# Wait for iiod-emu to be listening on the port and report readiness via log
	log_verified=0
	for _ in $(seq 1 100); do
		kill -0 "$pid" 2>/dev/null || break

		# Check if the log contains the readiness marker
		if [ "$log_verified" = 0 ] && grep -q "Listening on port" "$log" 2>/dev/null; then
			log_verified=1
		fi

		# Try to connect to the port
		if python3 -c "import socket; socket.create_connection(('127.0.0.1', int('$port')), timeout=0.5).close()" 2>/dev/null; then
			# TCP connect succeeded; check if log was verified
			if [ "$log_verified" = 1 ]; then
				started=1
				break
			fi
		fi
		sleep 0.1
	done

	if [ "$started" = 1 ]; then
		break
	fi

	# This attempt failed; kill the process and retry
	kill "$pid" 2>/dev/null
	wait "$pid" 2>/dev/null
	pid=
done

if [ "$started" != 1 ]; then
	echo "emu.sh: iiod-emu failed to start after 5 attempts:" >&2
	cat "$log" >&2
	exit 3
fi

export DATAX_TEST_URI="ip:127.0.0.1:$port"
LD_LIBRARY_PATH="$DATAX_LIBIIO_BUILD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$@"
exit $?
