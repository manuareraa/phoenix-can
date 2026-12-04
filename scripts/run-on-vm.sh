#!/usr/bin/env bash
# Build, copy a tool to the QNX QEMU VM and run it as root. Logs every step to logs/.
# Usage: scripts/run-on-vm.sh <tool-name> [args...]
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
TOOL="${1:?usage: scripts/run-on-vm.sh <tool-name> [args...]}"; shift
LOG="$ROOT/logs/run-$TOOL-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
VM_SH="${VM_SH:-/home/manuareraa/Manu/github/hackathons/qnx-global/setup/vm.sh}"   # path on the workhorse
VM_IP="${VM_IP:-$(bash "$VM_SH" ip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | head -1)}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
step "log: $LOG  vm: ${VM_IP:-?}"
[ -n "$VM_IP" ] || { echo "FAIL: VM IP unknown (is the VM up?)"; exit 1; }
step "build"; source ~/qnx800/qnxsdp-env.sh >/dev/null && make -C "$ROOT" || exit 1
step "copy to VM"; scp -q -o BatchMode=yes "$ROOT/build/x86_64/$TOOL" "qnxuser@$VM_IP:/tmp/$TOOL" || exit 1
step "run: sudo /tmp/$TOOL $*"; ssh -o BatchMode=yes "qnxuser@$VM_IP" "sudo /tmp/$TOOL $*"; rc=$?
step "exit code $rc"; exit $rc
