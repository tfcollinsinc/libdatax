#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Usage: emu.sh <xml> <cmd...>
# Starts iiod-emu on a free port serving <xml>, exports DATAX_TEST_URI, runs
# <cmd...>, always kills the emulator and exits with the command's status.
# Needs DATAX_LIBIIO_BUILD (libiio build tree containing iiod-emu/iiod-emu).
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

port_open() {
	python3 -c 'import socket,sys; socket.create_connection(("127.0.0.1",int(sys.argv[1])),1).close()' "$1" 2>/dev/null
}

# Pre-allocate a free port on the client side to avoid TOCTOU races.
# Python finds a free port using socket(0) and returns both the port number
# and keeps a listening socket alive until we tell it to close.
alloc_port_and_reserve() {
	python3 -c 'import socket,sys; s = socket.socket(); s.bind(("127.0.0.1", 0)); p = s.getsockname()[1]; print(p); sys.stdout.flush(); sys.stdin.read()'
}

# Start the port allocation process and read the port from it.
# The process keeps the port reserved by holding a listening socket.
exec 3< <(alloc_port_and_reserve)
port=$(head -n 1 <&3)
if [ -z "$port" ]; then
	echo "emu.sh: failed to allocate port" >&2
	exit 3
fi

# Start iiod-emu with the pre-allocated port.
# The reservation process keeps the socket alive until we close fd 3.
: >"$log"
LD_LIBRARY_PATH="$DATAX_LIBIIO_BUILD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
	"$emu" -p "$port" "emu:$xml" >"$log" 2>&1 &
pid=$!

# Give iiod-emu a moment to bind, then close the reservation socket.
# This avoids the race where the port could be reused between closing the
# reservation socket and iiod-emu binding.
sleep 0.05
exec 3>&-

# Wait for iiod-emu to actually be listening on the port.
started=0
for _ in $(seq 1 100); do
	kill -0 "$pid" 2>/dev/null || break
	if port_open "$port"; then
		started=1
		break
	fi
	sleep 0.1
done

if [ "$started" != 1 ]; then
	echo "emu.sh: iiod-emu failed to start on port $port:" >&2
	cat "$log" >&2
	exit 3
fi

export DATAX_TEST_URI="ip:127.0.0.1:$port"
LD_LIBRARY_PATH="$DATAX_LIBIIO_BUILD${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$@"
exit $?
