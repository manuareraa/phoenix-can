#!/bin/bash
# Builds startup-qemu-virt (QNX 8.0 aarch64le startup for QEMU "virt") from startup-main.c.
# Needs the QNX SDP environment and the BSP startup source tree (the rpi5 BSP zip from the SDP
# provides lib/public headers and the board Makefile layout). See docs/AARCH64.md.
#   BSP_SRC=<dir with src/hardware/startup> platform/qemu-virt-aarch64/build-startup.sh
set -euo pipefail
BSP_SRC="${BSP_SRC:-$HOME/qnx-qemuvirt-startup/bsp-rpi5/src/hardware/startup}"
OUT="${OUT:-$HOME/qnx-qemuvirt-startup/startup-qemu-virt}"
HERE="$(cd "$(dirname "$0")" && pwd)"
B="$BSP_SRC/boards/qemu-virt"
mkdir -p "$B/aarch64/le"
cp "$HERE/startup-main.c" "$B/main.c"
for f in Makefile pinfo.mk; do [ -f "$B/$f" ] || { echo "missing $B/$f (copy from boards/bcm/rpi5)"; exit 1; }; done
cd "$B/aarch64/le"
make EXTRA_INCVPATH="$BSP_SRC/lib/public" >/dev/null 2>&1 || true   # the make post-link step fails harmlessly
[ -f main.o ] || { echo "compile failed"; exit 1; }
# link as a relocatable (mkifs relocates it); do NOT use plain 'strip' (it drops the relocations)
qcc -Vgcc_ntoaarch64 -r -Bstatic -Wl,--no-keep-memory -nostartup -Wl,-u_start -o startup-raw main.o \
    -L"$QNX_TARGET/aarch64le/lib" -L"$QNX_TARGET/aarch64le/usr/lib" -lstartup -llzo2 -lucl -ldrvr -lfdt -EL
ntoaarch64-strip --strip-debug -o "$OUT" startup-raw
echo "built $OUT"
