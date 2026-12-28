#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Use the unmodified FreeRTOS-Kernel V11.2.0 sources from a separate checkout.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
kernel=$(cd "${1:?pass FreeRTOS-Kernel source directory}" && pwd)
out=${2:-freertos.elf}
case "${3:-flat}" in
    flat) cached=0 ;;
    cached) cached=1 ;;
    *) echo 'expected flat or cached' >&2; exit 2 ;;
esac
blocks=${4:-8}
case "$blocks" in
    ''|0*|*[!0-9]*) echo 'expected a block count from 1 to 128' >&2; exit 2 ;;
esac
[ "$blocks" -le 128 ] || exit 2
port=$kernel/portable/GCC/ARM_AARCH64_SRE
tmp=$(mktemp -d)
trap 'rm -f "$tmp"/*.h "$tmp"/*.o && rmdir "$tmp"' EXIT
# The freestanding build only needs size_t, memcpy and memset from these headers.
printf '#include <stddef.h>\n' > "$tmp/stdlib.h"
cat > "$tmp/string.h" <<'END'
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
END
for file in "$src/boot.S" "$src/main.c" "$kernel/tasks.c" "$kernel/list.c" "$port/port.c" "$port/portASM.S"
do
    case "$file" in
        *.S) opts="" ;;
        "$src/main.c") opts="-DGUEST_CACHED=$cached -DBLOCKS=$blocks -mgeneral-regs-only -Wall -Wextra -Werror" ;;
        *) opts="-mgeneral-regs-only -Wno-asm-operand-widths" ;;
    esac
    clang --target=aarch64-none-elf -DGUEST -Oz -ffreestanding -fno-stack-protector \
        -mstrict-align -ffunction-sections -fdata-sections $opts -I"$tmp" -I"$src" \
        -I"$kernel/include" -I"$port" -c "$file" -o "$tmp/$(basename "$file").o"
done
ld.lld --gc-sections -T "$src/../guest-paged.ld" -z max-page-size=4096 "$tmp"/*.o -o "$out"
