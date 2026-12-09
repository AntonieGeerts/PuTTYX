#!/usr/bin/env bash
# Build the PuTTYX Windows installer (NSIS) from the binaries in dist/.
#
# Requirements (Ubuntu/WSL):  sudo apt-get install -y nsis
# Run puttyx/build-windows.sh first.
# Output: dist/PuTTYX-<version>-setup.exe  (version taken from version.h)
#
# Usage:  puttyx/build-installer.sh
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
DIST="${DIST_DIR:-$REPO/dist}"

command -v makensis >/dev/null ||
    { echo "error: makensis not found (apt-get install nsis)" >&2; exit 1; }

VERSION="$(sed -n 's/^#define BINARY_VERSION \([0-9]*\),\([0-9]*\),\([0-9]*\),.*/\1.\2.\3/p' \
    "$REPO/version.h")"
[[ -n "$VERSION" ]] || { echo "error: no BINARY_VERSION in version.h" >&2; exit 1; }

for exe in putty puttytel plink pscp psftp puttygen pageant; do
    [[ -f "$DIST/$exe.exe" ]] ||
        { echo "error: $DIST/$exe.exe missing (run puttyx/build-windows.sh)" >&2; exit 1; }
done

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
sed 's/\r*$/\r/' "$REPO/LICENCE" > "$TMP/LICENCE.txt"   # CRLF for the licence page

OUT="$DIST/PuTTYX-$VERSION-setup.exe"
makensis -V2 -WX \
    -DVERSION="$VERSION" -DDIST="$DIST" -DSRC="$REPO" \
    -DLICFILE="$TMP/LICENCE.txt" -DOUTFILE="$OUT" \
    "$REPO/puttyx/installer/puttyx.nsi"
ls -la "$OUT"
