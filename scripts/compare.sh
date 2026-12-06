#!/usr/bin/env bash
# Run the kill -9 comparison on the QNX QEMU VM: none / restart / noreset / phoenix, same load and kill schedule.
#   restart: the one-process driver ctucan-mono, restarted, resets the core at every start.
#   noreset: the same driver with -n: restarted, keeps the enabled core as it is, but has no saved state.
# Usage (on the Linux build host, with VM_IP set): [SUP=plms|sup|ham] scripts/compare.sh [harness args...]   e.g. -n 10000 -r 2000 -k 8 -K 500
#   SUP=plms (default): QNX's QPLMS restarts the driver (plms from the SDP; config/mono.plms for the
#   baseline, config/phoenix.plms component "be" for Phoenix).  SUP=sup: our minimal phoenix-sup.
#   SUP=ham: QNX HAM (deprecated in QNX 8.0; ham, hamctrl from the SDP, phoenix-ham attaches the driver).
# SETUPS="none restart noreset phoenix" (default) picks what runs. Strongest conventional baselines, all with
# the same one-process driver and the same kills:
#   restart-fast : QPLMS restarts it at once, it RESETS the core at start, and the client reopens with no pause
#                  (harness -R 0: close, then open() in a tight loop until /dev/canN is back, then re-send).
#   noreset-fast : as restart-fast, but the driver keeps an enabled core as it is (-n): nothing in the FIFO is
#                  thrown away. The best a one-process driver without saved state can do.
#   ham-fast     : QNX HAM (not QPLMS) restarts it, resets the core at start, tight client reopen loop.
# (restart / noreset keep the harness's default 500 us pause between reopen attempts.)
# Logs every step to logs/compare-<time>.log; the RESULT lines are the numbers.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/compare-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
ARGS="${*:--n 10000 -r 2000 -k 8 -K 500}"
SETUPS="${SETUPS:-none restart noreset phoenix}"
SUP="${SUP:-plms}"
SDP_BIN="$QNX_SDP/target/qnx/x86_64/usr/sbin"; SDP_LIB="$QNX_SDP/target/qnx/x86_64/usr/lib"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  supervisor: $SUP  harness args: $ARGS"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d mono-nr; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 plms phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; sudo rm -f /tmp/drv.log /tmp/be0.log; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1   # copy beside, then rename: works even if an old copy is still running
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-ham,phoenix-harness,ctucan-mono} "$SDP_BIN"/{ham,hamctrl,plms,plmsctrl} "$SDP_LIB/libplms.so.1" "$ROOT"/config/{phoenix,mono}.plms "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

if [ "$SUP" = ham ]; then
    step "make sure HAM is running on the VM"
    vm "cd /tmp; [ -e /proc/ham/.info ] || { sudo sh -c './ham -t absolute -vv >/tmp/ham.log 2>&1 &'; sleep 1; }; head -4 /proc/ham/.info" || { echo "FAIL: HAM did not start"; exit 1; }
    RESTART_MONO='sudo ./phoenix-ham mono "/tmp/ctucan-mono -u0"'
    RESTART_MONO_NR='sudo ./phoenix-ham mono-nr "/tmp/ctucan-mono -u0 -n"'
    RESTART_BE='sudo ./phoenix-ham phoenix-be "/tmp/phoenix-be -u0 -c0"'
    DRVLOG='/tmp/ham.log'          # HAM-started programs write to HAM's stderr
elif [ "$SUP" = plms ]; then
    RESTART_MONO='sudo sh -c "./plms -v -m 10 -s mono /tmp/mono.plms >/tmp/plms.log 2>&1 &"'
    RESTART_MONO_NR='sudo sh -c "./plms -v -m 10 -s mono-nr /tmp/mono.plms >/tmp/plms.log 2>&1 &"'
    RESTART_BE='sudo sh -c "./plms -v -m 10 -s be /tmp/phoenix.plms >/tmp/plms.log 2>&1 &"'
    DRVLOG='/tmp/drv.log /tmp/be0.log'   # stderr files set in the .plms configs
else
    RESTART_MONO='sudo sh -c "./phoenix-sup -- /tmp/ctucan-mono -u0 >/tmp/drv.log 2>&1 &"'
    RESTART_MONO_NR='sudo sh -c "./phoenix-sup -- /tmp/ctucan-mono -u0 -n >/tmp/drv.log 2>&1 &"'
    RESTART_BE='sudo sh -c "./phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &"'
    DRVLOG='/tmp/drv.log'
fi

ensure_ham(){ vm "cd /tmp; [ -e /proc/ham/.info ] || { sudo sh -c './ham -t absolute -vv >/tmp/ham.log 2>&1 &'; sleep 1; }; head -2 /proc/ham/.info" || { echo "FAIL: HAM did not start"; return 1; }; }
run_mode(){   # $1 label  $2 harness mode  $3 start command(s) on the VM  $4 extra harness args  $5 supervisor label  $6 driver log files
    step "set-up: $1"
    stop_all
    vm "cd /tmp && $3"; sleep 1.5
    vm "ls /dev/can0 >/dev/null 2>&1" || { echo "FAIL: /dev/can0 missing for $1"; return; }
    vm "cd /tmp && sudo ./phoenix-harness -m $2 $ARGS ${4:-}" | sed -E "s/^(RESULT|LATENCY|E2E|ONTIME|ACTUATOR|OUTAGE|RESTART) /\1 setup=$1 sup=${5:-$SUP} /"
    step "driver log for $1:"; vm "cat ${6:-$DRVLOG} 2>/dev/null | grep -Ev 'Death Pulse|Process Pid' | tail -300"
}

for S in $SETUPS; do
    case $S in
    none)         run_mode none    mono    'sudo sh -c "./ctucan-mono -u0 >/tmp/drv.log 2>&1 &"' ;;
    restart)      run_mode restart mono    "$RESTART_MONO" ;;
    noreset)      run_mode noreset mono    "$RESTART_MONO_NR" ;;
    restart-fast) run_mode restart-fast mono "$RESTART_MONO" "-R 0" ;;
    noreset-fast) run_mode noreset-fast mono "$RESTART_MONO_NR" "-R 0" ;;
    ham-fast)     ensure_ham && run_mode ham-fast mono 'sudo ./phoenix-ham mono "/tmp/ctucan-mono -u0"' "-R 0" ham /tmp/ham.log ;;
    phoenix)      run_mode phoenix phoenix "sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; $RESTART_BE" ;;
    *) echo "FAIL: unknown setup $S" ;;
    esac
done
stop_all
step "summary"; grep -E '^(RESULT|LATENCY|E2E|ONTIME|ACTUATOR|OUTAGE|RESTART) setup=' "$LOG"
step "back-end recovery times (start to serving)"; grep -oE 'recovery took [0-9.]+ ms' "$LOG" | sort -t' ' -k3 -n | awk '{v[NR]=$3} END {if (NR) printf "recoveries=%d min_ms=%s median_ms=%s max_ms=%s\n", NR, v[1], v[int((NR+1)/2)], v[NR]}'
# Verdict: Phoenix must be exact both ways (0 lost, 0 duplicated, 0 corrupt, 0 client errors), and the
# restarted one-process driver must show the problem (some loss or client error), or the test proves nothing.
# RHURT >= 1 is a property of the baseline, not of Phoenix: if the QEMU timing ever lets the restarted
# driver come through clean, the run is inconclusive (FAIL) rather than a Phoenix pass.
PBAD=$(grep -E '^RESULT setup=phoenix ' "$LOG" | grep -cvE ' lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |$)')
PRUNS=$(grep -E '^RESULT setup=phoenix ' "$LOG" | grep -c .)
RHURT=$(grep -E '^RESULT setup=restart ' "$LOG" | grep -cvE ' lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |$)')
step "RESULT compare: phoenix $PBAD of $PRUNS line(s) inexact; restarted one-process driver hurt in $RHURT line(s)"
[ "$PRUNS" -ge 2 ] && [ "$PBAD" -eq 0 ] && [ "$RHURT" -ge 1 ]
