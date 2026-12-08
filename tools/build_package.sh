#!/usr/bin/env bash
# Build speederv2/speederctl with make, then package them into
# service/server/speederv2.tar (overwriting any existing file).
# Usage: tools/build_package.sh [make args...]   e.g. tools/build_package.sh -j4
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="$ROOT/service/server"
OUT_TAR="$OUT_DIR/speederv2.tar"
BINARIES=(speederv2 speederctl)

cd "$ROOT"

echo ">>> make $*"
if ! make "$@"; then
    echo "!!! make failed, nothing packaged" >&2
    exit 1
fi

for b in "${BINARIES[@]}"; do
    if [[ ! -x "$b" ]]; then
        echo "!!! build output '$b' not found" >&2
        exit 1
    fi
done

# Write to a temp file first, then move into place, so a failed tar never
# leaves a half-written package behind.
TMP_TAR="$(mktemp "$OUT_DIR/.speederv2.tar.XXXXXX")"
trap 'rm -f "$TMP_TAR"' EXIT
tar -cf "$TMP_TAR" "${BINARIES[@]}"
mv -f "$TMP_TAR" "$OUT_TAR"
trap - EXIT

echo ">>> packaged: $OUT_TAR"
tar -tvf "$OUT_TAR"
