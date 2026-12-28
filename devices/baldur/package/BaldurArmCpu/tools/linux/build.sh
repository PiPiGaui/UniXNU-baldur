#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build with an unmodified ARM64 Linux tree. Use an empty output directory.
set -euo pipefail
src=$(realpath "${1:?Linux source tree}")
out=$(realpath -m "${2:?output directory}")
dir=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
init=init.c
if [[ -n ${BUSYBOX:-} ]]; then
    BUSYBOX=$(realpath "$BUSYBOX")
    test -x "$BUSYBOX"
    init=command.c
fi
cd "$out"
"${CROSS_COMPILE:-}gcc" -Os -Wall -Wextra -Werror -static -s "$dir/$init" -o guest-init
cat > initramfs.list <<EOF
dir /dev 0755 0 0
dir /sys 0755 0 0
nod /dev/console 0600 0 0 c 5 1
nod /dev/kmsg 0600 0 0 c 1 11
file /init $out/guest-init 0755 0 0
EOF
if [[ $init == command.c ]]; then
    cat >> initramfs.list <<EOF
dir /proc 0555 0 0
dir /tmp 1777 0 0
dir /bin 0755 0 0
nod /dev/null 0666 0 0 c 1 3
nod /dev/zero 0666 0 0 c 1 5
file /bin/busybox $BUSYBOX 0755 0 0
EOF
    for applet in sh awk cat cut date echo expr false grep head id ls mkdir od ps \
                  seq sed sha256sum sleep sort tail tr true uname uniq uptime wc xargs; do
        echo "slink /bin/$applet busybox 0777 0 0" >> initramfs.list
    done
fi
build() { make -s -C "$src" O="$out" ARCH=arm64 CROSS_COMPILE="${CROSS_COMPILE:-}" "$@"; }
build tinyconfig
"$src/scripts/config" --file .config \
  -e PRINTK -e PRINTK_TIME -e KALLSYMS -e TTY -e BINFMT_ELF -e BLK_DEV_INITRD \
  -e MISC_FILESYSTEMS -e PSTORE -e PSTORE_RAM -e PSTORE_CONSOLE \
  -e PROC_FS -e SYSFS -e POSIX_TIMERS -e FUTEX -e SYSCTL \
  -e SERIAL_AMBA_PL011 -e SERIAL_AMBA_PL011_CONSOLE \
  -e ARM64_4K_PAGES -d ARM64_VA_BITS_52 -d ARM64_VA_BITS_48 -e ARM64_VA_BITS_39 \
  -d ARM64_PA_BITS_52 -e ARM64_PA_BITS_48 -e ARM64_PAN \
  --set-str INITRAMFS_SOURCE "$out/initramfs.list" \
  --set-val NR_CPUS 2 --set-val LOG_BUF_SHIFT 15 --set-str LOCALVERSION '-baldur'
# Allow comparison with the old 250 Hz tick. The BusyBox guest
# benefits from high-resolution waits even with a single vCPU.
timers=${HIGH_RES_TIMERS:-0}
if [[ -n ${BUSYBOX:-} ]]; then timers=${HIGH_RES_TIMERS:-1}; fi
case "$timers" in
    0) "$src/scripts/config" --file .config -d HIGH_RES_TIMERS ;;
    1) "$src/scripts/config" --file .config -e HIGH_RES_TIMERS ;;
    *) echo "HIGH_RES_TIMERS must be 0 or 1" >&2; exit 1 ;;
esac
build olddefconfig
if [[ $timers == 1 ]]; then
    grep -qx 'CONFIG_HIGH_RES_TIMERS=y' .config || exit 1
fi
for option in PRINTK BINFMT_ELF BLK_DEV_INITRD PSTORE_CONSOLE PSTORE_RAM SYSFS ARM_GIC_V3 ARM_ARCH_TIMER ARM_PSCI_FW; do
    grep -qx "CONFIG_$option=y" .config || { echo "Missing CONFIG_$option" >&2; exit 1; }
done
build -j"${JOBS:-6}" Image
sha256sum arch/arm64/boot/Image
