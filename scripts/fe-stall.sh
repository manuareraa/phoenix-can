#!/usr/bin/env bash
# Front-end stall: freeze phoenix-fe (SIGSTOP) for longer than the QPLMS heartbeat budget while RX
# traffic keeps arriving, then let it go (SIGCONT). The RX ring (1024 frames) fills, and the back end
# waits in publish() for the front end to catch up. That wait is back-pressure, not a hang, so the
# back end must keep beating and QPLMS must NOT restart it.
#   [VM_IP=...] [STALL_S=1.2] scripts/fe-stall.sh [-n frames] [-r rate]
# Before the fix in publish() (it now calls hb_beat while it waits), a stall longer than about
# ring-fill time + 200 ms made QPLMS kill a healthy back end. To see that, run this script against
# a build of commit c230186: the "no back-end restart" check then fails.
# Pass = no back-end restart, 0 duplicated / 0 corrupt / 0 unknown / 0 client errors both ways,
#   and TX 0 lost. RX frames that arrive while the ring is full wait in the controller's small RX
#   FIFO, and once that is full the controller drops them (a hardware overrun, counted by the back
#   end): a stopped consumer loses frames with any driver, so RX loss is reported, not failed, as
#   long as every lost frame is accounted for by an overrun and nothing is duplicated or corrupt.
# Logs every step to logs/fe-stall-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/fe-stall-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP=plms
N=10000; R=2500; STALL_S="${STALL_S:-1.2}"
while getopts "n:r:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-n frames] [-r rate]"; exit 2;; esac; done
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
FILL_MS=$(( 1024 * 1000 / R ))
step "log $LOG  target $V  supervisor $SUP  load: $N frames at $R/s each way, CAN FD 64 B  stall: ${STALL_S}s (ring fills in about ${FILL_MS} ms)"

step "build"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
. "$ROOT/scripts/sup-lib.sh"
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-harness} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sup_stop
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
BELOG=$(sup_be_log)

step "start: front end by hand, back end under QPLMS (restart + 2 x 100 ms heartbeat watchdog)"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'; sleep 0.5"
sup_start_be ""
sleep 1

step "traffic, and a ${STALL_S}s SIGSTOP of phoenix-fe 1.5 s in"
vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500" > "$LOG.harness" 2>&1 &
HP=$!
sleep 1.5
vm "sudo slay -s STOP phoenix-fe; echo stopped at \$(date +%T)"
sleep "$STALL_S"
vm "sudo slay -s CONT phoenix-fe; echo continued at \$(date +%T)"
wait $HP
cat "$LOG.harness"
step "back-end log"
vm "cat $BELOG" > "$LOG.belog"
grep -E 'serving|QPLMS|overrun|guard|lost' "$LOG.belog" | tail -10

STARTS=$(grep -c 'serving, software' "$LOG.belog")
RST=$(sed -nE 's/.*restarts during run ([0-9]+).*/\1/p' "$LOG.harness" | tail -1)
OVR=$(sed -nE 's/.*overruns ([0-9]+).*/\1/p' "$LOG.harness" | tail -1)
RXL=$(sed -nE 's/^RESULT rx .* lost=([0-9]+) .*/\1/p' "$LOG.harness")
echo "back-end starts in the log: $STARTS   restarts during run: ${RST:-?}   controller overruns: ${OVR:-?}   RX lost: ${RXL:-?}"
check "no back-end restart while the front end was stopped (restarts during run ${RST:-?}, starts in log $STARTS)" '[ "${RST:-1}" = 0 ] && [ "$STARTS" = 1 ]'
L=$(grep -E "^RESULT tx " "$LOG.harness")
check "tx: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
L=$(grep -E "^RESULT rx " "$LOG.harness")
check "rx: 0 duplicated, 0 corrupt, 0 client errors, 0 unknown ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
check "rx: any loss came with a controller overrun (lost=${RXL:-?}, overruns=${OVR:-?})" '[ "${RXL:-1}" = 0 ] || [ "${OVR:-0}" -ge 1 ]'
check "the stall really filled the ring: the back end stopped draining the controller, which overran (overruns=${OVR:-?})" '[ "${OVR:-0}" -ge 1 ]'
sup_stop
step "summary"; grep -E '^(PASS|FAIL) ' "$LOG" | sort -u
step "RESULT fe-stall: $FAILS failure(s)"
exit $((FAILS > 0))
