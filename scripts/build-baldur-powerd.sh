#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OUT_BIN="${1:-/tmp/baldur-powerd}"

clang++ -std=c++17 -O2 -fobjc-arc -Wall -Wextra -Werror \
    -arch arm64 -mmacosx-version-min=15.0 \
    -framework Foundation -framework CoreFoundation -framework CoreGraphics -framework SystemConfiguration \
    "$SCRIPT_DIR/baldur-powerd.mm" \
    -o "$OUT_BIN"

codesign --force --sign - "$OUT_BIN"
codesign --verify --strict --verbose=2 "$OUT_BIN"
shasum -a 256 "$OUT_BIN"
