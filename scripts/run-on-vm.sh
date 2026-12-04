#!/usr/bin/env bash
# Build, copy a tool to the QNX QEMU VM and run it as root. Logs every step to logs/.
# Usage: scripts/run-on-vm.sh <tool-name> [args...]
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
TOOL="${1:?usage: scripts/run-on-vm.sh <tool-name> [args...]}"; shift
LOG="$ROOT/logs/run-$TOOL-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
step(){ echo "=== [$(date '+%F %T')] $*"; }
step "log: $LOG  vm: ${VM_IP:-?}"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" || exit 1
step "copy to VM"; scp -q -o BatchMode=yes "$ROOT/build/x86_64/$TOOL" "$V:/tmp/$TOOL" || exit 1
step "run: sudo /tmp/$TOOL $*"; ssh -o BatchMode=yes "$V" "sudo /tmp/$TOOL $*"; rc=$?
step "exit code $rc"; exit $rc
