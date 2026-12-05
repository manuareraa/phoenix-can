#!/usr/bin/env bash
# Live back-end update under load: swap phoenix-be v1 -> v2 -> v1 while CAN FD traffic flows both ways.
#   [SUP=plms|sup] [VM_IP=...] scripts/live-update.sh [-n frames] [-r rate]
# Builds three back ends:
#   v1   the normal build                         (software v1, layout v$PH_VERSION)
#   v2   the same code built with -DPH_BE_SW_VERSION=2 (stands in for a bug-fix release)
#   bad  a build with a different shared-memory layout (-DPH_VERSION=99): an update that must be refused
#   bad2 a build with the same layout version but a different size (-DPH_TEST_PAD=64: smaller than the page rounding, so sizeof stays the same and only the fields signature catches it): also refused
# Limit (documented): a same-size field reorder without a PH_VERSION bump is not detectable this way;
# the rule is that any layout change bumps PH_VERSION.
# Update procedure (phoenix-update on the VM, below): run the new binary with -C (it checks the live
# /phoenix-can0 layout and touches nothing); only if compatible, install it in place of /tmp/phoenix-be
# and kill -9 the running back end. The supervisor restarts the path, so the new binary starts and
# recovers through the same no-reset path the crash-point tests prove. No client is told anything.
# During one phoenix-harness run (no harness kills) we try: bad (must be refused, back end untouched),
# then v2, then v1 again (rollback). Pass = both directions 0 lost, 0 duplicated, 0 corrupt,
# 0 client errors, and the back-end log shows "software v2" then "software v1".
# Logs every step to logs/live-update-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/live-update-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP="${SUP:-plms}"
N=20000; R=2500
while getopts "n:r:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-n frames] [-r rate]"; exit 2;; esac; done
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
step "log $LOG  target $V  supervisor $SUP  load: $N frames at $R/s each way, CAN FD 64 B"

step "build v1, v2 and an incompatible back end"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build v1"; exit 1; }
make -C "$ROOT" OUT=build/v2  EXTRA=-DPH_BE_SW_VERSION=2 build/v2/phoenix-be  >/dev/null || { echo "FAIL: build v2"; exit 1; }
make -C "$ROOT" OUT=build/bad EXTRA=-DPH_VERSION=99      build/bad/phoenix-be >/dev/null || { echo "FAIL: build bad"; exit 1; }
make -C "$ROOT" OUT=build/bad2 EXTRA=-DPH_TEST_PAD=64     build/bad2/phoenix-be >/dev/null || { echo "FAIL: build bad2"; exit 1; }
cp "$ROOT/build/bad2/phoenix-be" "$ROOT/build/bad2/phoenix-be.bad2"
cp "$ROOT/build/v2/phoenix-be"  "$ROOT/build/v2/phoenix-be.v2"
cp "$ROOT/build/bad/phoenix-be" "$ROOT/build/bad/phoenix-be.bad"
cp "$ROOT/build/x86_64/phoenix-be" "$ROOT/build/x86_64/phoenix-be.v1"

. "$ROOT/scripts/sup-lib.sh"   # sup_copy, sup_stop, sup_start_be (SUP=plms|sup)
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-be.v1,phoenix-sup,phoenix-harness} \
    "$ROOT/build/v2/phoenix-be.v2" "$ROOT/build/bad/phoenix-be.bad" "$ROOT/build/bad2/phoenix-be.bad2" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sup_stop
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"

step "start Phoenix unit 0: front end, back end v1 under $SUP"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'; sleep 0.5"
sup_start_be
sleep 1
vm "sudo /tmp/phoenix-be.v1 -C -u0" | grep -q "is compatible" || { echo "FAIL: back end not up"; vm "tail -5 $(sup_be_log)"; sup_stop; exit 1; }

# phoenix-update <new binary>: the whole update procedure, run on the VM.
UPD='upd(){ new=$1; echo "update: checking $new"; if ! sudo /tmp/$new -C -u0; then echo "update: REFUSED $new (back end left running)"; return 3; fi
  cp /tmp/$new /tmp/stage/pbe.new && mv -f /tmp/stage/pbe.new /tmp/phoenix-be
  p=$(sudo pidin ar | grep -E "^ *[0-9]+ +/tmp/phoenix-be -u0" | awk "{print \$1}" | head -1)
  if [ -z "$p" ]; then echo "update: ERROR no running back end found after install"; return 4; fi
  echo "update: installed $new; stopping old back end pid $p"; sudo kill -9 $p; }'
BEPID='sudo pidin ar | grep -E "^ *[0-9]+ +/tmp/phoenix-be -u0" | awk "{print \$1}" | head -1'

step "run the load ($N frames each way) and update the back end three times while it runs"
vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500" > "$LOG.harness" 2>&1 &
HP=$!
DUR=$(( N / R ))
sleep $(( DUR / 4 + 1 ))
P0=$(vm "$BEPID" | tr -d ' \r')
step "1) try an incompatible back end (layout v99): must be refused"
vm "$UPD; upd phoenix-be.bad; echo rc=\$?"
sleep 0.3
P1=$(vm "$BEPID" | tr -d ' \r')
check "refused update left the same back end running (pid $P0 -> $P1)" '[ -n "$P0" ] && [ "$P0" = "$P1" ]'
step "1b) try a back end with the same layout version but a different size: must be refused"
OUT1B=$(vm "$UPD; upd phoenix-be.bad2; echo rc=\$?"); echo "$OUT1B"
sleep 0.3
P1B=$(vm "$BEPID" | tr -d ' \r')
check "size-mismatch update refused (rc=3) and the same back end still running (pid $P0 -> $P1B)" "echo '$OUT1B' | grep -q 'rc=3' && [ -n '$P0' ] && [ '$P0' = '$P1B' ]"
sleep $(( DUR / 4 ))
step "2) update v1 -> v2 under load"
vm "$UPD; upd phoenix-be.v2; echo rc=\$?"
sleep $(( DUR / 4 ))
step "3) roll back v2 -> v1 under load"
vm "$UPD; upd phoenix-be.v1; echo rc=\$?"
wait $HP
cat "$LOG.harness"

step "back-end log"
BELOG=$(sup_be_log)
vm "grep -E 'serving|incompatible|recovering' $BELOG | tail -8"
V2N=$(vm "grep -c 'serving, software v2' $BELOG" | tr -d ' \r')
LASTV=$(vm "grep 'serving, software v' $BELOG | tail -1" | grep -oE 'software v[0-9]+')
check "back end ran software v2 after the update ($V2N start(s))" '[ "${V2N:-0}" -ge 1 ]'
check "back end ran software v1 again after the rollback (last: $LASTV)" '[ "$LASTV" = "software v1" ]'
for d in rx tx; do
    L=$(grep -E "^RESULT $d " "$LOG.harness")
    check "$d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
done
vm "grep -oE 'recovery took [0-9.]+ ms' $BELOG | tail -3"
sup_stop
step "RESULT live-update: $FAILS failure(s)"
exit $((FAILS > 0))
