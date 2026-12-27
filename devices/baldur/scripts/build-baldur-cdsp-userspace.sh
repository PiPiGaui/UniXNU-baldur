#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build arm64 macOS libcdsprpc.dylib and cdsp-smoke CLI for SM8850P Hexagon HTP v81 NPU.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
OUT_DIR=${1:-"$SCRIPT_DIR/../out/cdsp-userspace"}
mkdir -p "$OUT_DIR"

clang -arch arm64 -O2 -Wall -Wextra -Werror -dynamiclib \
    -install_name /usr/local/lib/libcdsprpc.dylib \
    "$SCRIPT_DIR/libcdsprpc.c" \
    -framework IOKit -framework CoreFoundation -lpthread \
    -o "$OUT_DIR/libcdsprpc.dylib"

clang -arch arm64 -O2 -Wall -Wextra -Werror \
    "$SCRIPT_DIR/cdsp-smoke.c" \
    -framework IOKit -framework CoreFoundation \
    -o "$OUT_DIR/cdsp-smoke"

clang -arch arm64 -O2 -Wall -Wextra -Werror -DBALDUR_HTP_SMOKE \
    "$SCRIPT_DIR/libcdsprpc.c" \
    -framework IOKit -framework CoreFoundation -lpthread \
    -o "$OUT_DIR/htp-smoke"

codesign -f -s - --pagesize 16384 "$OUT_DIR/libcdsprpc.dylib"
codesign -f -s - --pagesize 16384 "$OUT_DIR/cdsp-smoke"
codesign -f -s - --pagesize 16384 "$OUT_DIR/htp-smoke"
echo "Built $OUT_DIR/libcdsprpc.dylib, cdsp-smoke, and htp-smoke"
