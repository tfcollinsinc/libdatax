#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Boot lablp (ADRV9361-Z7035 on ADRV1CRR-FMC) through labgrid, load hopcap's
# adrv9361 image at runtime, run the FastLock hardware tests against it from
# this checkout, then release the board and power it off. Used by
# .github/workflows/hw-test.yml on the hw-nemo runner; runnable by hand with the
# same environment.
#
#   scripts/hw/lablp-run.sh <out-dir>
#
# The boot is the place's own: adi-lg --mode uri runs BootFPGASoCTFTP, whose
# JTAG bootstrap (the place's ps7-init-tcl / fsbl-elf / bitstream-path /
# uboot-elf tags) brings up U-Boot, which then boots the SD card's stock Kuiper
# 2023_R2_P1. The SD card is never written. lablp_session.py then pushes the
# pinned adrv9361 files (tests/hardware/images.json), loads the bitstream
# through the FPGA manager, applies the overlay and inserts the Tick and vrt49
# modules (hopcap.lab.lablp), and runs pytest. A power cycle restores stock
# Kuiper.
#
# Needs: build/libdatax.so and libiio/build (the pinned v1 fork), and a venv
# with this package, hopcap[lab] and labgrid-plugins at their pins.json
# revisions (DATAX_LAB_VENV, default ./.venv-hw).
#
# Host facts come from the runner's environment (its .env file), never from
# this repository:
#   DATAX_LAB_ARTIFACTS     directory holding lablp-adrv9361/ (hashes in
#                           tests/hardware/images.json)
#   DATAX_LAB_COORDINATOR   labgrid coordinator host:port
#
# The session log is written to <out-dir>, and only a redacted copy is kept.
# Nothing unredacted reaches stdout (public job logs).
set -uo pipefail

out=${1:?usage: lablp-run.sh <out-dir>}
image=adrv9361
root=$(cd "$(dirname "$0")/../.." && pwd)
venv=${DATAX_LAB_VENV:-$root/.venv-hw}
for v in DATAX_LAB_ARTIFACTS DATAX_LAB_COORDINATOR; do
	[ -n "${!v:-}" ] || { echo "lablp-run: $v is not set (runner .env)" >&2; exit 2; }
done
mkdir -p "$out"
out=$(cd "$out" && pwd)
dir="$DATAX_LAB_ARTIFACTS/lablp-$image"
lib="$root/libiio/build"

# The runtime-load set must match tests/hardware/images.json byte for byte.
hashes=$("$venv/bin/python" - "$root/tests/hardware/images.json" "$image" "$dir" <<'EOF'
import hashlib, json, pathlib, sys
spec = json.load(open(sys.argv[1]))["lablp"].get(sys.argv[2])
if spec is None:
    sys.exit(f"lablp-run: unknown image {sys.argv[2]!r}")
d = pathlib.Path(sys.argv[3])
for name, want in spec["files"].items():
    p = d / name
    got = hashlib.sha256(p.read_bytes()).hexdigest() if p.is_file() else "missing"
    if got != want:
        sys.exit(f"lablp-run: {sys.argv[2]}/{name}: sha256 {got[:16]}, want {want[:16]}")
f = spec["files"]
print(f"bin={f['system_top.bin']} dtbo={f['hopcap.dtbo']} "
      f"tick={f['axi_timed_command_scheduler.ko']} vrt49={f['iio-vrt49-buffer.ko']}")
EOF
) || exit 2
echo "lablp-run: $image runtime-load set verified against images.json"

raw="$out/session-lablp-$image.raw.log"
(
	export PATH="$venv/bin:$PATH" LG_COORDINATOR="$DATAX_LAB_COORDINATOR"
	export DATAX_LIBRARY="$root/build/libdatax.so" DATAX_LIBIIO_LIB="$lib/libiio.so.1"
	export LD_LIBRARY_PATH="$lib" DATAX_HW_REQUIRE=1 DATAX_HW_IMAGE="$image"
	export DATAX_HW_IMAGE_HASHES="$hashes kuiper=lablp SD card (stock 2023_R2_P1)"
	export DATAX_HW_OUT="$out" DATAX_LAB_IMAGE_DIR="$dir"
	cd "$root" &&
	adi-lg request --part adrv9361z7035 --carrier adrv1crr-fmc --mode uri --wait 1800 --power-down \
		--run "test \"\$LG_PLACE\" = lablp && python '$root/scripts/hw/lablp_session.py'"
) >"$raw" 2>&1
rc=$?

"$venv/bin/python" "$root/scripts/hw/redact.py" "$out" && rm -f "$raw"
echo "----- session log (redacted): session-lablp-$image.log -----"
cat "$out/session-lablp-$image.log"
echo "lablp-run: $image exit $rc"
exit "$rc"
