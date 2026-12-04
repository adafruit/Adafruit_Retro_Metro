#!/bin/sh
# SPDX-FileCopyrightText: 2026 John Park for Adafruit Industries
#
# SPDX-License-Identifier: MIT
#
# Builds the release firmware: build/release/RetroMetro-<version>.bin, one
# file holding the bootloader, partition table and console, to write at
# offset 0 (Adafruit WebSerial ESPTool, or esptool write-flash 0x0). The
# version comes from library.properties. Also builds
# build/release/C6Programmer_MetroP4.bin the same way: it puts AirLift on
# the C6 for Wi-Fi (extras/c6_programmer, README "Wi-Fi").
#
#   extras/tools/release_bin.sh [arduino-cli options, e.g. --config-file x.yaml]
#
# It builds the metro_p4_fast profile (examples/RetroMetro/sketch.yaml):
# esp32 3.3.11, whose larger L2 cache runs the emulators at full speed
# (extras/DEVNOTES.md #83). The first run downloads 3.3.11 and stops at
# "board not found"; run extras/board_support/install.sh, then this again.
# The C6 programmer builds on esp32 4.0.0, which has the Metro already.
#
# The builds are for chips before revision 3.00 (Chip Variant "Before v3.00"),
# like the Metro ESP32-P4 Hydra boards so far.
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
VERSION=$(sed -n 's/^version=//p' library.properties)
[ -n "$VERSION" ] || { echo "no version in library.properties"; exit 1; }
REL="$ROOT/build/release"

# build <sketch folder> <profile> <output .bin> [arduino-cli options]
build() {
  sketch=$1 profile=$2 out=$3
  shift 3
  name=$(basename "$sketch")
  mkdir -p "$REL/$name"
  arduino-cli "$@" compile --profile "$profile" --build-path "$REL/$name" "$sketch"
  # arduino-cli's merged image is padded with erased flash (0xFF) to 16 MB.
  # Trim it to the last 4 KB sector in use: the flasher only writes what's there.
  python3 -c '
import sys
data = open(sys.argv[1], "rb").read()
end = len(data.rstrip(b"\xff"))
end = (end + 4095) // 4096 * 4096
open(sys.argv[2], "wb").write(data[:end])
' "$REL/$name/$name.ino.merged.bin" "$out"
  SIZE=$(wc -c < "$out" | tr -d ' ')
  SUM=$(shasum -a 256 "$out" 2> /dev/null || sha256sum "$out")
  echo "$out ($SIZE bytes)"
  echo "sha256 ${SUM%% *}"
}

build examples/RetroMetro metro_p4_fast "$REL/RetroMetro-$VERSION.bin" "$@"
build extras/c6_programmer/C6Programmer_MetroP4 metro_p4 "$REL/C6Programmer_MetroP4.bin" "$@"
