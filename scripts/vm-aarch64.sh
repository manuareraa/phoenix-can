#!/usr/bin/env bash
# QNX 8.0 aarch64le guest on QEMU "virt" (TCG: the x86_64 host has no KVM for Arm), with the CTU CAN FD
# cores (+ SJA1000 kvaser_pci) on one virtual CAN bus, for running the Phoenix tests on the Arm build.
#   scripts/vm-aarch64.sh [build|start|stop|ip|status|ssh [cmd...]]     (default: build, then start)
# Makes a NEW minimal image with the SDP's mkqnximage (--type=qemu --arch=aarch64le) in DST_IMG
# (default ~/qnx800/images/qemu/phoenix-aarch64; wiped on build), with its own MAC so it runs next to
# the x86_64 VM (which this script never touches). Networking: bridge virbr0 like the x86_64 VM.
# Logs every step to logs/vm-aarch64-<time>.log. Env: DST_IMG MAC RAM CPU SSH_KEY QNX_SDP
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/vm-aarch64-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
QNX_SDP="${QNX_SDP:-$HOME/qnx800}"
DST_IMG="${DST_IMG:-$QNX_SDP/images/qemu/phoenix-aarch64}"
MAC="${MAC:-52:54:00:a6:4c:01}"; RAM="${RAM:-1G}"; CPU="${CPU:-2}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
noise(){ grep -v -iE 'zoxide|configuration issue|filing an issue|_ZO_DOCTOR|ajeet'; }
step "log $LOG  dst $DST_IMG  mac $MAC  ram $RAM  cpu $CPU"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: no SDP at $QNX_SDP"; exit 1; }
O=(-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o BatchMode=yes -o ConnectTimeout=10)
ip_of(){ local ip; ip=$(cd "$DST_IMG" && mkqnximage --getip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | tail -1)
         [ -n "$ip" ] || ip=$(sudo -n virsh net-dhcp-leases default 2>/dev/null | grep -i "$MAC" | awk '{sub(/\/.*/,"",$5); print $5}' | tail -1)
         [ -n "$ip" ] || ip=$(ip neigh 2>/dev/null | grep -i "$MAC" | grep -oE '^[0-9]+(\.[0-9]+){3}' | head -1); echo "$ip"; }

build(){
    case "$DST_IMG" in */phoenix-aarch64*) ;; *) echo "FAIL: DST_IMG must end in phoenix-aarch64 (it is wiped)"; exit 1 ;; esac
    KEY="${SSH_KEY:-$(ls "$HOME"/.ssh/id_ed25519.pub "$HOME"/.ssh/id_rsa.pub 2>/dev/null | head -1)}"
    [ -f "$KEY" ] || { echo "FAIL: no ssh public key (set SSH_KEY)"; exit 1; }
    step "fresh image folder"
    ( cd "$DST_IMG" 2>/dev/null && mkqnximage --stop >/dev/null 2>&1 ); rm -rf "$DST_IMG"
    mkdir -p "$DST_IMG/local/snippets"
    # PCI CAN cards on the "virt" machine's PCIe bus; both on one can-bus (as in docs/RUNNING.md)
    echo "-object can-bus,id=cb0 -device ctucan_pci,canbus0=cb0,canbus1=cb0 -device kvaser_pci,canbus=cb0" > "$DST_IMG/local/snippets/qemu_options.custom"
    # the test scripts call "sudo ..." as VM_USER; the guest is used as root, so sudo is a shim
    cat > "$DST_IMG/local/snippets/system_files.~90.phoenix" <<'SNIP'
# Phoenix CAN (scripts/vm-aarch64.sh): "sudo" shim for the test scripts (they run as root here)
[uid=0 gid=0 perms=0755] bin/sudo = {
#!/bin/sh
[ "$1" = "-n" ] && shift
exec "$@"
}
SNIP
    # the SDP has no startup for QEMU virt (QSC pkg needs a myQNX login): use ours, see docs/AARCH64.md
    STARTUP="${STARTUP:-$HOME/qnx-qemuvirt-startup/startup-qemu-virt}"
    [ -f "$STARTUP" ] || { echo "FAIL: no startup-qemu-virt at $STARTUP"; exit 1; }
    cp "$STARTUP" "$DST_IMG/startup-qemu-virt"
    step "mkqnximage build (aarch64le)"
    ( cd "$DST_IMG" && mkqnximage --noprompt --force --type=qemu --arch=aarch64le --hostname=phoenixa64 --macaddr="$MAC" \
        --ssh-ident="$KEY" --cpu="$CPU" --ram="$RAM" --build ) 2>&1 | noise | grep -v "^Warning: Host file" | tail -40
    step "disk image into the IFS (no devb-virtio in the SDP for aarch64le)"
    "$(dirname "$0")/../platform/qemu-virt-aarch64/mk-ifs-ext.sh" "$DST_IMG" && cp "$DST_IMG/output/ifs-ext.bin" "$DST_IMG/output/ifs.bin"
    ls -la "$DST_IMG/output/" | head -20
    [ -f "$DST_IMG/output/disk-qemu.vmdk" ] || [ -f "$DST_IMG/output/disk-qemu" ] || { echo "FAIL: no disk image"; exit 1; }
}
start(){
    if pgrep -f "^qemu-system-aarch64 .*$DST_IMG\|^qemu-system-aarch64 " >/dev/null; then echo "an aarch64 QEMU is already running; not starting a second"; exit 1; fi
    step "start (headless TCG; console in $DST_IMG/output/qemu.out)"
    ( cd "$DST_IMG" && setsid nohup mkqnximage --run=-h </dev/null >"$DST_IMG/run.out" 2>&1 & )
    sleep 3; grep -o "QEMU Command: .*" "$DST_IMG/run.out" | cut -c1-600
    IP=""; for i in $(seq 1 120); do IP=$(ip_of); [ -n "$IP" ] && ssh "${O[@]}" "root@$IP" true 2>/dev/null && break; sleep 5; done
    echo "IP=${IP:-none}"; echo "${IP:-}" > "$DST_IMG/ip"
    tail -5 "$DST_IMG/output/qemu.out" 2>/dev/null
}
case "${1:-all}" in
    build) build ;; start) start ;;
    stop)  ( cd "$DST_IMG" && mkqnximage --stop ) 2>&1 | noise ;;
    ip)    ip_of ;;
    status) pgrep -a qemu-system-aarch64 | cut -c1-150 || echo "not running"; echo "IP: $(ip_of)" ;;
    ssh)   shift; ssh "${O[@]}" "root@$(ip_of)" "$@" ;;
    all)   build; start ;;
    *)     echo "usage: $0 [build|start|stop|ip|status|ssh [cmd]]"; exit 2 ;;
esac
