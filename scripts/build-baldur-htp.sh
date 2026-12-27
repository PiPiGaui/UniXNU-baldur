#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the v81 skel without linking a host C library into the DSP image.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src="$here/../package/BaldurHTP"
out=${1:-"$here/../out/htp-v81"}
workers=${BH_WORKERS:-8}
cc=${HEXAGON_CLANG:-clang}
ld=${HEXAGON_LD:-ld.lld}
elf=${LLVM_READELF:-llvm-readelf}
case "$workers" in
    1) set -- ;;
    [2-8])
        : "${QURT_INCLUDE:?point QURT_INCLUDE at the v81 directory containing qurt_thread.h}"
        test -r "$QURT_INCLUDE/qurt_thread.h"
        set -- -I "$QURT_INCLUDE" ;;
    *) echo "BH_WORKERS must be 1 through 8" >&2; exit 1 ;;
esac
mkdir -p "$out/include"
# QuRT inline helpers reference these declarations even without a sysroot.
cat > "$out/include/string.h" <<'HEADER'
#include <stddef.h>
void *memset(void *, int, size_t);
size_t strlcpy(char *, const char *, size_t);
HEADER
if [ -n "${HAP_INCLUDE:-}" ]; then
    test -r "$HAP_INCLUDE/HAP_power.h"
    set -- "$@" -DBH_HAP_POWER -I "$HAP_INCLUDE" -I "$HAP_INCLUDE/stddef"
    cat > "$out/include/stdlib.h" <<'HEADER'
#include <stddef.h>
void *malloc(size_t);
void free(void *);
HEADER
fi
for unit in kernels skel_entry; do
    "$cc" --target=hexagon -mv81 -mhvx -mhvx-length=128b -O3 -ffreestanding \
        -fno-builtin -fPIC -fvisibility=hidden -Wall -fstack-usage "-DBH_WORKERS=$workers" \
        -I "$out/include" "$@" -c "$src/$unit.c" -o "$out/$unit.o"
done
name=libbaldur_htp_skel.so
"$ld" -shared -z max-page-size=0x1000 --no-rosegment -z norelro \
    -z separate-loadable-segments --hash-style=sysv -soname="$name" \
    "$out/skel_entry.o" "$out/kernels.o" -o "$out/$name"
"$elf" -lW -d "$out/$name" > "$out/abi.txt"
python3 - "$out/abi.txt" <<'PY'
from pathlib import Path
import sys
s = Path(sys.argv[1]).read_text()
segments = [r.split() for r in s.splitlines() if r.strip().startswith("LOAD ")]
if ("5 program headers" not in s or len(segments) != 2 or "NEEDED" in s or
    any(int(a[1], 16) != int(a[2], 16) or int(a[-1], 16) != 4096 for a in segments)):
    sys.exit("unexpected QuRT ELF layout")
print("QuRT ELF layout passed")
PY
shasum -a 256 "$out/$name"
