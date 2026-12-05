#!/usr/bin/env bash
# Build a QNX 8.0 QEMU boot image with Phoenix in it: the binaries live in /system/bin and QPLMS
# starts the front end, the back end and the health watcher at boot, from the image's own startup
# (post_startup.sh). No ssh copies, nothing started by hand: power on and /dev/can0 is there.
#
#   scripts/boot-image.sh [build|run|check|stop]      (default: build, then run, then check)
#
# It makes a NEW, minimal image with the SDP's own mkqnximage (QNX 8.0 x86_64 QEMU, nothing but the
# SDP target files) in DST_IMG (default ~/qnx800/images/qemu/phoenix-boot, wiped and rebuilt), with
# its own MAC address so it can run next to the test VM, and three snippets:
#   local/snippets/system_files.~90.phoenix   files placed in the system partition
#   local/snippets/post_start.~90.phoenix     the boot-time command that starts QPLMS
#   local/snippets/qemu_options.custom        the two CTU CAN FD cores on one virtual CAN bus
# (The quickstart image the tests use was prebuilt by QNX and cannot be rebuilt from its folder:
# its build files name package files that are not shipped.) Root logs in with your ssh key.
# Logs every step to logs/boot-image-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/boot-image-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
DST_IMG="${DST_IMG:-$QNX_SDP/images/qemu/phoenix-boot}"
MAC="${MAC:-52:54:00:50:48:58}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
noise(){ grep -v -iE 'zoxide|configuration issue|filing an issue|_ZO_DOCTOR|ajeet'; }
step "log $LOG  dst $DST_IMG  mac $MAC"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: no SDP at $QNX_SDP"; exit 1; }
T="$QNX_TARGET/x86_64"

build(){
    case "$DST_IMG" in */phoenix-boot*) ;; *) echo "FAIL: DST_IMG must end in phoenix-boot (it is wiped)"; exit 1 ;; esac
    KEY="${SSH_KEY:-$(ls "$HOME"/.ssh/id_ed25519.pub "$HOME"/.ssh/id_rsa.pub 2>/dev/null | head -1)}"
    [ -f "$KEY" ] || { echo "FAIL: no ssh public key (set SSH_KEY)"; exit 1; }
    step "build Phoenix"; make -C "$ROOT" >/dev/null || { echo "FAIL: make"; exit 1; }
    step "fresh image folder"
    ( cd "$DST_IMG" 2>/dev/null && mkqnximage --stop >/dev/null 2>&1 ); rm -rf "$DST_IMG"
    mkdir -p "$DST_IMG/local/snippets" "$DST_IMG/phoenix"
    # Same QPLMS configuration as the tests (config/phoenix.plms), with the binaries in /system/bin.
    sed 's#/tmp/phoenix-#/system/bin/phoenix-#g' "$ROOT/config/phoenix.plms" > "$DST_IMG/phoenix/phoenix.plms"
    grep -n 'command' "$DST_IMG/phoenix/phoenix.plms"
    cp "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-stat} "$DST_IMG/phoenix/"
    step "snippets"
    {
        echo "# Phoenix CAN (scripts/boot-image.sh): driver, QPLMS and its configuration in the system partition"
        echo "[uid=0 gid=0 perms=0755] bin/phoenix-fe=$DST_IMG/phoenix/phoenix-fe"
        echo "[uid=0 gid=0 perms=0755] bin/phoenix-be=$DST_IMG/phoenix/phoenix-be"
        echo "[uid=0 gid=0 perms=0755] bin/phoenix-stat=$DST_IMG/phoenix/phoenix-stat"
        echo "[uid=0 gid=0 perms=0755] bin/canctl=$T/bin/canctl"
        echo "[uid=0 gid=0 perms=0755] sbin/plms=$T/usr/sbin/plms"
        echo "[uid=0 gid=0 perms=0755] sbin/plmsctrl=$T/usr/sbin/plmsctrl"
        echo "[uid=0 gid=0 perms=0644] lib/libplms.so.1=$T/usr/lib/libplms.so.1"
        echo "[uid=0 gid=0 perms=0644] etc/phoenix/phoenix.plms=$DST_IMG/phoenix/phoenix.plms"
    } > "$DST_IMG/local/snippets/system_files.~90.phoenix"
    {
        echo "# Phoenix CAN (scripts/boot-image.sh): QPLMS starts and supervises the front end, the back end"
        echo "# (heartbeat watchdog every 10 ms) and the health watcher. Logs: /tmp/plms.log, /tmp/fe0.log, /tmp/be0.log"
        echo 'echo "Phoenix CAN: starting QPLMS with /system/etc/phoenix/phoenix.plms"'
        echo '/system/sbin/plms -v -m 10 -s all /system/etc/phoenix/phoenix.plms >/tmp/plms.log 2>&1 &'   # /system/sbin is not on the boot PATH
    } > "$DST_IMG/local/snippets/post_start.~90.phoenix"
    echo "-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0" > "$DST_IMG/local/snippets/qemu_options.custom"
    head -50 "$DST_IMG"/local/snippets/*
    step "mkqnximage build"
    ( cd "$DST_IMG" && mkqnximage --noprompt --force --type=qemu --arch=x86_64 --hostname=phoenix --macaddr="$MAC" \
        --ssh-ident="$KEY" --cpu=2 --ram=1G --build ) 2>&1 | noise | grep -v "^Warning: Host file" | tail -25
    ls -la "$DST_IMG/output/" | head -20
    [ -f "$DST_IMG/output/disk-qemu.vmdk" ] || [ -f "$DST_IMG/output/disk-qemu" ] || { echo "FAIL: no disk image"; exit 1; }
}

run(){
    step "boot the Phoenix image (headless, its own MAC; the test VM keeps running)"
    # mkqnximage keeps QEMU in the foreground: detach it (console in phoenix/console.out)
    ( cd "$DST_IMG" && setsid nohup mkqnximage --run=-h </dev/null >"$DST_IMG/phoenix/console.out" 2>&1 & )
    IP=""
    for i in $(seq 1 60); do
        IP=$(cd "$DST_IMG" && mkqnximage --getip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | tail -1)
        [ -n "$IP" ] || IP=$(ip neigh 2>/dev/null | grep -i "$MAC" | grep -oE '^[0-9]+(\.[0-9]+){3}' | head -1)
        [ -n "$IP" ] && break; sleep 2
    done
    grep -E 'Phoenix CAN|Startup complete' "$DST_IMG/phoenix/console.out"
    echo "IP=${IP:-none}"; echo "${IP:-}" > "$DST_IMG/phoenix/ip"
}

check(){
    IP=$(cat "$DST_IMG/phoenix/ip" 2>/dev/null); [ -n "$IP" ] || { echo "FAIL: no IP (run first)"; exit 1; }
    V="root@$IP"; vm(){ ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5 "$V" "$@" 2>&1 | noise; }
    for i in $(seq 1 30); do vm true >/dev/null && break; sleep 2; done
    step "nothing copied, nothing started by hand: what did the image start at boot?"
    vm "ls -l /system/bin/phoenix-* /system/etc/phoenix/; pidin ar | grep -E 'plms|phoenix' | grep -v grep; ls -l /dev/can0/"
    step "QPLMS log and driver logs"; vm "tail -8 /tmp/plms.log; tail -3 /tmp/fe0.log /tmp/be0.log"
    step "stock canctl on the boot-started stack, then kill -9 the back end and use it again"
    vm "canctl -u0 -i | head -8; canctl -u0 -w 0x123,0,boot1; P=\$(pidin ar | grep -E '^ *[0-9]+ /system/bin/phoenix-be' | awk '{print \$1}' | head -1); echo killing back end pid \$P; [ -n \"\$P\" ] && kill -9 \$P; sleep 0.5; canctl -u0 -w 0x124,0,boot2; echo now:; pidin ar | grep phoenix-be | grep -v grep; canctl -u0 -s | head -20; tail -3 /tmp/be0.log"
    # pass = front end and back end running, /dev/can0 there, and the back end QPLMS restarted after
    # the kill recovered without a controller reset and is serving (be0.log, generation 2)
    OK=$(vm "pidin ar | grep -cE '/system/bin/phoenix-(fe|be)'; ls /dev/can0/tx0 >/dev/null 2>&1 && echo dev_ok; grep -q 'gen 2: core already enabled: recovering without reset' /tmp/be0.log && grep -q 'gen 2: serving' /tmp/be0.log && echo gen2_ok")
    if echo "$OK" | grep -q dev_ok && echo "$OK" | grep -q gen2_ok && [ "$(echo "$OK" | head -1)" -ge 2 ]; then step "RESULT boot-image: PASS (QPLMS started Phoenix at boot; /dev/can0 served; back end restarted after kill -9 and recovered without a controller reset)"
    else step "RESULT boot-image: FAIL ($OK)"; exit 1; fi
}

case "${1:-all}" in
    build) build ;; run) run ;; check) check ;;
    stop)  ( cd "$DST_IMG" && mkqnximage --stop ) 2>&1 | noise ;;
    all)   build; run; check ;;
    *)     echo "usage: $0 [build|run|check|stop]"; exit 2 ;;
esac
