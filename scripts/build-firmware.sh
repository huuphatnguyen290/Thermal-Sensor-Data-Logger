#!/usr/bin/env bash
# Build the ESP32 firmware in the official ESP-IDF container (no local
# toolchain needed). Extra arguments go to idf.py, e.g.
#
#   ./scripts/build-firmware.sh                 # build
#   ./scripts/build-firmware.sh menuconfig      # interactive configuration
#   ./scripts/build-firmware.sh size-components
#
# Flashing needs the serial port, which Docker Desktop on Windows/macOS does
# not pass through: flash from a host ESP-IDF install with
#   idf.py -C firmware -p <PORT> flash monitor
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMAGE="${THERMOLOG_IDF_IMAGE:-espressif/idf:v5.5.1}"

TTY_FLAGS=()
if [ -t 0 ] && [ -t 1 ]; then
    TTY_FLAGS=(-it)
fi
ARGS=("$@")
if [ ${#ARGS[@]} -eq 0 ]; then
    ARGS=(build)
fi

# The firmware compiles ../shared and ../simulator sources, so the whole
# repository is mounted; the build tree stays in firmware/build (ignored).
MSYS_NO_PATHCONV=1 exec docker run --rm "${TTY_FLAGS[@]}" \
    -v "${REPO_ROOT}:/project" \
    -w /project/firmware \
    -e HOME=/tmp \
    "${IMAGE}" idf.py "${ARGS[@]}"
