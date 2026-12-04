#!/usr/bin/env bash
# Hang recovery: make phoenix-be hang (spin forever, alive but useless) at an exact point, over and
# over while CAN FD traffic flows both ways, and check that QPLMS's watchdog notices the missing
# heartbeat, kills the stuck back end and restarts it, with no client noticing.
#   [SUP=plms|sup] [POINTS="point:n ..."] [VM_IP=...] scripts/hang.sh [-n frames] [-r rate]
# PHOENIX_HANG=<point>:<n> (src/phoenix_be.c) makes the back end spin at <point> on the n-th pass;
# the restarted back end inherits it and hangs again n passes later. A hang in the RX path stops
# the main loop (which sends the heartbeat); a hang in the TX thread stops the TX liveness counter,
# which the main loop checks before each beat. Both must be caught.
# SUP=plms (default): pass = every point hung at least once, every hang was followed by a restart,
#   0 lost / 0 duplicated / 0 corrupt / 0 client errors both ways. Prints detect and outage times:
#   detect = hang -> new back end starts; outage = hang -> new back end serving (QEMU timing).
# SUP=sup (negative control): phoenix-sup only restarts on death, so the first hang is never
#   recovered: the run is expected to stall (we stop it after a timeout) and the script reports it.
# RX frames that arrive while the back end is stuck wait in the controller's RX FIFO; if the
# outage is longer than the FIFO can hold at the chosen rate, the controller drops them (a hardware
# overrun, counted by the back end). The default rate keeps one outage inside the FIFO.
# Logs every step to logs/hang-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/hang-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP="${SUP:-plms}"
N=3000; R=250
while getopts "n:r:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-n frames] [-r rate]"; exit 2;; esac; done
POINTS="${POINTS:-rx_after_pop:20011 tx_after_journal:1001}"   # RX points count FIFO words (~18 per FD 64 B frame), TX points count frames
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
step "log $LOG  target $V  supervisor $SUP  points: $POINTS  load: $N frames at $R/s each way, CAN FD 64 B"

step "build"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
. "$ROOT/scripts/sup-lib.sh"
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-harness} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sup_stop
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
BELOG=$(sup_be_log)
DUR=$(( N / R ))

for pn in $POINTS; do
    step "hang point $pn under $SUP"
    sup_stop
    vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'; sleep 0.5"
    sup_start_be "PHOENIX_HANG=$pn"
    sleep 1
    if [ "$SUP" = sup ]; then
        # negative control: expect a stall. Run the harness with a time limit and report what happened.
        vm "cd /tmp && sudo timeout $((DUR + 15)) ./phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500; echo harness_rc=\$?" > "$LOG.$pn.harness" 2>&1
        cat "$LOG.$pn.harness"
        H=$(vm "grep -c 'TEST hanging' $BELOG" | tr -d ' \r'); S=$(vm "grep -c 'serving, software' $BELOG" | tr -d ' \r')
        echo "negative control $pn: hangs=$H back-end starts=$S (no watchdog: a hung back end stays hung)"
        check "negative control: the hang happened and was NOT recovered (hangs=$H starts=$S)" '[ "${H:-0}" -ge 1 ] && [ "${S:-0}" -le "${H:-0}" ]'
        continue
    fi
    vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500" > "$LOG.$pn.harness" 2>&1
    cat "$LOG.$pn.harness"
    step "back-end log for $pn"
    vm "grep -E 'TEST hanging|serving|guard|overrun|lost|QPLMS' $BELOG | tail -12"
    # pair each hang with the next start: detect = started - hang, outage = serving - hang (ms)
    vm "cat $BELOG" > "$LOG.$pn.belog"
    TIMES=$(awk '/TEST hanging at/ { if (match($0, /t=[0-9.]+/)) { h = substr($0, RSTART+2, RLENGTH-2); pend = 1 } }
                 /serving, software/ && pend { if (match($0, /started t=[0-9.]+/)) s = substr($0, RSTART+10, RLENGTH-10);
                                               if (match($0, /serving t=[0-9.]+/)) r = substr($0, RSTART+10, RLENGTH-10);
                                               printf "%.3f %.3f\n", s - h, r - h; pend = 0 }' "$LOG.$pn.belog")
    NH=$(grep -c 'TEST hanging' "$LOG.$pn.belog"); NR=$(printf '%s\n' "$TIMES" | grep -c .)
    [ -n "$TIMES" ] && echo "$TIMES" | sort -n -k2 | awk -v p="$pn" '{d[NR]=$1; o[NR]=$2} END { if (NR) printf "HANG point=%s recoveries=%d outage_ms min=%s median=%s max=%s (detect_ms of max: %s)\n", p, NR, o[1], o[int((NR+1)/2)], o[NR], d[NR] }'
    check "$pn: the back end connected to the QPLMS watchdog" '[ "$(grep -c "QPLMS watchdog: connected" "$LOG.$pn.belog")" -ge 1 ]'
    # the last hang of a run may still be pending when the harness ends; every other must be recovered
    check "$pn: hung at least once ($NH) and every finished hang was followed by a restart ($NR)" '[ "$NH" -ge 1 ] && [ "$NR" -ge 1 ] && [ $((NH - NR)) -le 1 ]'
    for d in rx tx; do
        L=$(grep -E "^RESULT $d " "$LOG.$pn.harness")
        check "$pn $d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
    done
done
if [ "$SUP" = plms ]; then
    # A hang during start-up, before the back end has sent a single heartbeat (it connects to the
    # watchdog first thing, then PHOENIX_HANG=be_start:1 spins). Every new back end hangs the same
    # way, so QPLMS must keep killing and restarting it: we expect several starts in a few seconds.
    step "start-up hang (before the first heartbeat) under plms"
    sup_stop
    vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'; sleep 0.5"
    sup_start_be "PHOENIX_HANG=be_start:1"
    sleep 4
    vm "cat $BELOG" > "$LOG.be_start.belog"
    grep -E 'TEST hanging|QPLMS' "$LOG.be_start.belog" | tail -6
    NS=$(grep -c 'TEST hanging at be_start' "$LOG.be_start.belog")
    check "start-up hang: QPLMS killed and restarted a back end that hung before its first heartbeat ($NS hung starts in 4 s)" '[ "$NS" -ge 3 ]'
    vm "sudo LD_LIBRARY_PATH=/tmp /tmp/plmsctrl listall"
fi
sup_stop
step "summary"; grep -E '^HANG point=|^(PASS|FAIL) ' "$LOG" | sort -u
step "RESULT hang ($SUP): $FAILS failure(s)"
exit $((FAILS > 0))
