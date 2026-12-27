#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build arm64 macOS baldur-aned (Virtual ANE Daemon) + 16 KiB codesign.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ANE_DIR="$SCRIPT_DIR/../package/BaldurANE"
OUT_DIR=${1:-"$SCRIPT_DIR/../out/ane-userspace"}
mkdir -p "$OUT_DIR"

clang++ -std=c++20 -arch arm64 -O2 -fobjc-arc -Wall -Wextra \
    -I"$ANE_DIR" \
    "$ANE_DIR/baldur_aned.mm" \
    "$ANE_DIR/BaldurMilParser.cpp" \
    "$ANE_DIR/BaldurMilLowering.cpp" \
    -framework Foundation \
    -framework CoreFoundation \
    -framework IOKit \
    -framework IOSurface \
    -o "$OUT_DIR/baldur-aned"

codesign -f -s - --pagesize 16384 "$OUT_DIR/baldur-aned"
echo "Built $OUT_DIR/baldur-aned"

clang++ -std=c++20 -arch arm64 -O2 -fobjc-arc -Wall -Wextra \
    "$ANE_DIR/BaldurANESession.mm" "$ANE_DIR/baldur_ane_compare.mm" \
    -framework Foundation -framework CoreML -framework IOKit -framework IOSurface \
    -o "$OUT_DIR/baldur-ane-compare"
codesign -f -s - --pagesize 16384 "$OUT_DIR/baldur-ane-compare"
echo "Built $OUT_DIR/baldur-ane-compare"
