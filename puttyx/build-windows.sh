#!/usr/bin/env bash
# Cross-compile PuTTYX (PuTTY + tab groups and file transfer) for 64-bit Windows from Linux/WSL.
#
# Requirements (Ubuntu/WSL):  sudo apt-get install -y mingw-w64 cmake make perl
# Output: dist/ in the repo root (override with DIST_DIR; BUILD_DIR for the build tree):
#         dist/putty.exe, dist/puttytel.exe, dist/plink.exe, dist/pscp.exe,
#         dist/psftp.exe, dist/puttygen.exe, dist/pageant.exe
#
# Usage:  puttyx/build-windows.sh            # release build
#         puttyx/build-windows.sh clean      # wipe build dir first
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$REPO"
BUILD="${BUILD_DIR:-$REPO/build-win64}"
DIST="${DIST_DIR:-$REPO/dist}"

if [[ "${1:-}" == "clean" ]]; then
    rm -rf "$BUILD"
fi

command -v x86_64-w64-mingw32-gcc >/dev/null ||
    { echo "error: MinGW-w64 not found (apt-get install mingw-w64)" >&2; exit 1; }

cmake -S "$SRC" -B "$BUILD" \
    -DCMAKE_TOOLCHAIN_FILE="$SRC/cmake/toolchain-mingw.cmake" \
    -DCMAKE_BUILD_TYPE=Release >/dev/null

cmake --build "$BUILD" -j"$(nproc)" \
    --target putty puttytel plink pscp psftp puttygen pageant

mkdir -p "$DIST"
for exe in putty puttytel plink pscp psftp puttygen pageant; do
    cp "$BUILD/$exe.exe" "$DIST/"
done
ls -la "$DIST"
