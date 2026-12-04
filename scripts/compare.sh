#!/usr/bin/env bash
# Run the kill -9 comparison on the QNX QEMU VM: none / restart / phoenix, same load and kill schedule.
# Usage (on the workhorse): [SUP=sup|ham] scripts/compare.sh [harness args...]   e.g. -n 10000 -r 2000 -k 8 -K 500
#   SUP=sup (default): our minimal phoenix-sup restarts the driver.  SUP=ham: the real QNX HAM does
#   (ham, hamctrl from the SDP are copied to the VM; phoenix-ham attaches the driver with a restart action).
# Logs every step to logs/compare-<time>.log; the RESULT lines are the numbers.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/compare-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
VM_SH="${VM_SH:-/home/manuareraa/Manu/github/hackathons/qnx-global/setup/vm.sh}"
VM_IP="${VM_IP:-$(bash "$VM_SH" ip 2>/dev/null | grep -oE '[0-9]+(\.[0-9]+){3}' | head -1)}"
V="qnxuser@$VM_IP"
ARGS="${*:--n 10000 -r 2000 -k 8 -K 500}"
SUP="${SUP:-sup}"
SDP_BIN="$HOME/qnx800/target/qnx/x86_64/usr/sbin"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  supervisor: $SUP  harness args: $ARGS"
[ -n "$VM_IP" ] || { echo "FAIL: VM IP unknown (is the VM up?)"; exit 1; }
step "build"; source ~/qnx800/qnxsdp-env.sh >/dev/null && make -C "$ROOT" >/dev/null || exit 1
stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1   # copy beside, then rename: works even if an old copy is still running
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-ham,phoenix-harness,ctucan-mono} "$SDP_BIN"/{ham,hamctrl} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

if [ "$SUP" = ham ]; then
    step "make sure HAM is running on the VM"
    vm "cd /tmp; [ -e /proc/ham/.info ] || { sudo sh -c './ham -t absolute -vv >/tmp/ham.log 2>&1 &'; sleep 1; }; head -4 /proc/ham/.info" || { echo "FAIL: HAM did not start"; exit 1; }
    RESTART_MONO='sudo ./phoenix-ham mono "/tmp/ctucan-mono -u0"'
    RESTART_BE='sudo ./phoenix-ham phoenix-be "/tmp/phoenix-be -u0 -c0"'
    DRVLOG='/tmp/ham.log'          # HAM-started programs write to HAM's stderr
else
    RESTART_MONO='sudo sh -c "./phoenix-sup -- /tmp/ctucan-mono -u0 >/tmp/drv.log 2>&1 &"'
    RESTART_BE='sudo sh -c "./phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &"'
    DRVLOG='/tmp/drv.log'
fi

run_mode(){   # $1 label  $2 harness mode  $3 start command(s) on the VM
    step "set-up: $1"
    stop_all
    vm "cd /tmp && $3"; sleep 1.5
    vm "ls /dev/can0 >/dev/null 2>&1" || { echo "FAIL: /dev/can0 missing for $1"; return; }
    vm "cd /tmp && sudo ./phoenix-harness -m $2 $ARGS" | sed -E "s/^(RESULT|LATENCY) /\1 setup=$1 sup=$SUP /"
    step "driver log for $1:"; vm "grep -Ev 'Death Pulse|Process Pid' $DRVLOG 2>/dev/null | tail -300"
}

run_mode none    mono    'sudo sh -c "./ctucan-mono -u0 >/tmp/drv.log 2>&1 &"'
run_mode restart mono    "$RESTART_MONO"
run_mode phoenix phoenix "sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; $RESTART_BE"
stop_all
step "summary"; grep -E '^(RESULT|LATENCY) setup=' "$LOG"
step "back-end recovery times (start to serving)"; grep -oE 'recovery took [0-9.]+ ms' "$LOG" | sort -t' ' -k3 -n | awk '{v[NR]=$3} END {if (NR) printf "recoveries=%d min_ms=%s median_ms=%s max_ms=%s\n", NR, v[1], v[int((NR+1)/2)], v[NR]}'
