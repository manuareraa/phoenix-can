#!/usr/bin/env bash
# The restartable-driver template (template/, docs/CODELAB.md) under QPLMS and its own security policy.
#   [VM_IP=...] scripts/template.sh [-n requests] [-r rate]
# rs-be serves requests against a stand-in device whose state outlives the back end (template/rs_fakedev.h);
# the device counts how many times each request took effect, so "exactly once" is checked directly.
# Each case: rs-client -i (clean state and device), plms starts rs-be (template/rs.plms, type rs_be_t),
# rs-client -n submits and checks. Cases:
#   0  no faults
#   1-3  rs-be SIGKILLs itself at every 150th pass of each crash window (after_journal, after_issue,
#        after_done): 0 lost / 0 duplicated / 0 bad, and the recovery branch for that window was taken
#   4  random kill -9 from outside while it serves. RS_SLOW_US=300 widens the after_journal and
#      after_issue windows so most kills land inside them; at least 3 must take a recovery branch
#   5  hang (spin) at every 400th pass: the QPLMS heartbeat must catch it; 0 lost / 0 duplicated
#   6  NEGATIVE CONTROL: RS_NAIVE=1 (recovery resends without asking the device) + crash after_issue:
#      must show duplicates, or the test cannot see the bug the pattern prevents
#   7  least privilege: every rs-be held I/O privity during set-up (the policy grants io), switched
#      to type rs_be_run_t, and then found I/O privity refused
#   8  an object made by another build (layout version + 1) is refused once and not wiped; an
#      object whose creator never finished it (magic 0) is waited for, then refused, not wiped
# The template policy replaces the Phoenix one while this runs; Phoenix's policy is pushed back at exit.
# Logs every step to logs/template-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/template-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
N=6000; R=1500
while getopts "n:r:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-n requests] [-r rate]"; exit 2;; esac; done
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
field(){ echo "$1" | grep -oE "(^| )$2=[0-9]+" | head -1 | cut -d= -f2; }
SDP_SBIN="$QNX_SDP/target/qnx/x86_64/usr/sbin"; SDP_LIB="$QNX_SDP/target/qnx/x86_64/usr/lib"
rs_stop(){ vm "sudo slay -f -9 plms rs-be rs-client >/dev/null 2>&1; sleep 0.5; true"; }
restore(){
    rs_stop
    step "push Phoenix's policy back"
    vm "sudo ln -sPf /tmp/phoenix-secpol.bin /proc/boot/secpol.bin && sudo secpolpush && echo pushed"
}
step "log $LOG  target $V  $N requests at $R/s per case"

step "build and compile both policies"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" "build/x86_64/rs-be" "build/x86_64/rs-client" >/dev/null || { echo "FAIL: build"; exit 1; }
secpolcompile -m -o "$ROOT/build/rs-secpol.bin" "$ROOT/template/rs-secpol.txt" || { echo "FAIL: secpolcompile template"; exit 1; }
secpolcompile -m -o "$ROOT/build/phoenix-secpol.bin" "$ROOT/config/phoenix-secpol.txt" || { echo "FAIL: secpolcompile phoenix"; exit 1; }

step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{rs-be,rs-client} "$ROOT/template/rs.plms" "$ROOT"/build/{rs-secpol.bin,phoenix-secpol.bin} \
    "$SDP_SBIN/plms" "$SDP_LIB/libplms.so.1" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "sudo slay -f -9 plms phoenix-harness phoenix-sup phoenix-be phoenix-fe phoenix-stat rs-be rs-client >/dev/null 2>&1; sleep 0.5
    cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
trap restore EXIT

step "push the template policy (types rs_be_t -> rs_be_run_t)"
vm "sudo ln -sPf /tmp/rs-secpol.bin /proc/boot/secpol.bin && sudo secpolpush && echo pushed"

# run_case <name> <env for rs-be> [vm shell run beside the client]: prints the RESULT line, keeps the logs
run_case(){
    local name="$1" env="$2" side="${3:-true}"
    rs_stop
    vm "cd /tmp; sudo rm -f /tmp/rs-be.log; sudo ./rs-client -i && sudo sh -c '$env ./plms -v -m 10 -s be /tmp/rs.plms >/tmp/rs-plms.log 2>&1 &'; sleep 1"
    vm "cd /tmp; ( $side ) >/dev/null 2>&1 & sudo ./rs-client -n $N -r $R; wait" > "$LOG.$name.client"
    vm "cat /tmp/rs-be.log" > "$LOG.$name.belog"
    grep -E '^RESULT' "$LOG.$name.client" | tail -1
}
ok(){ [ "$(field "$1" lost)" = 0 ] && [ "$(field "$1" duplicated)" = 0 ] && [ "$(field "$1" bad)" = 0 ] && [ "$(field "$1" unknown)" = 0 ] && [ "$(field "$1" done)" = "$N" ]; }

step "0: no faults"
R0="$(run_case c0 "")"; echo "$R0"
check "0: exactly once, no restarts ($R0)" 'ok "$R0" && [ "$(field "$R0" restarts)" = 0 ]'

for p in after_journal after_issue after_done; do
    step "crash window $p: SIGKILL at every 150th pass of each back end"
    RC="$(run_case "$p" "RS_CRASH=$p:150")"; echo "$RC"
    grep -E 'serving' "$LOG.$p.belog" | tail -3
    case $p in after_journal) br=rec_reissued;; after_issue) br=rec_done;; after_done) br=rec_stale;; esac
    check "$p: exactly once across $(field "$RC" restarts) restarts, recovery took the $br branch ($RC)" \
        'ok "$RC" && [ "$(field "$RC" restarts)" -ge 10 ] && [ "$(field "$RC" $br)" -ge 10 ]'
done

step "4: random kill -9 from outside"
SL=""; for i in $(seq 1 15); do SL="$SL sleep 0.$((RANDOM % 15 + 10)); slay -f -9 rs-be;"; done
R4="$(run_case kill "RS_SLOW_US=300" "sudo sh -c '$SL'")"; echo "$R4"
REC4=$(( $(field "$R4" rec_done) + $(field "$R4" rec_reissued) ))
check "4: exactly once across $(field "$R4" restarts) outside kills, $REC4 of them inside a window that needed recovery ($R4)" \
    'ok "$R4" && [ "$(field "$R4" restarts)" -ge 5 ] && [ "$REC4" -ge 3 ]'

step "5: hang at every 400th pass (after_issue): the QPLMS heartbeat must catch it"
R5="$(run_case hang "RS_HANG=after_issue:400")"; echo "$R5"
check "5: every hang caught and recovered, exactly once ($R5)" 'ok "$R5" && [ "$(field "$R5" restarts)" -ge 5 ] && [ "$(field "$R5" rec_done)" -ge 5 ]'

step "6: NEGATIVE CONTROL: RS_NAIVE=1 + crash after_issue (resend without asking the device)"
R6="$(run_case naive "RS_NAIVE=1 RS_CRASH=after_issue:150")"; echo "$R6"
check "6: without the device check the same crashes duplicate requests (duplicated=$(field "$R6" duplicated))" \
    '[ "$(field "$R6" duplicated)" -ge 10 ] && [ "$(field "$R6" lost)" = 0 ]'

step "7: least privilege"
NSERV=$(cat "$LOG".{c0,after_journal,after_issue,after_done,kill,hang}.belog | grep -c 'serving after')
NTYPE=$(cat "$LOG".{c0,after_journal,after_issue,after_done,kill,hang}.belog | grep 'serving after' | grep 'switched to derived type "run"' | grep -c 'I/O privity held before, refused after')
check "7: all $NSERV back-end starts held I/O privity in set-up, switched to rs_be_run_t and then found it refused ($NTYPE of them)" '[ "$NSERV" -ge 50 ] && [ "$NSERV" = "$NTYPE" ]'

step "8a: an object made by another build is refused once, not wiped"
rs_stop
OUT8="$(vm "cd /tmp; sudo ./rs-client -i -V
    A=\$(sudo cksum /dev/shmem/rs-state0 | cut -d' ' -f1); sudo ./rs-be; echo rc=\$?
    B=\$(sudo cksum /dev/shmem/rs-state0 | cut -d' ' -f1); [ \"\$A\" = \"\$B\" ] && echo unchanged")"
echo "$OUT8"
check "8a: rs-be refuses once, exits 1, leaves the object untouched" '[ "$(echo "$OUT8" | grep -c "refusing")" = 1 ] && echo "$OUT8" | grep -q "rc=1" && echo "$OUT8" | grep -q unchanged'

step "8b: an object whose creator never finished it (header zeroed) is waited for, then refused, not wiped"
OUT8B="$(vm "cd /tmp; sudo ./rs-client -i; sudo dd if=/dev/zero of=/dev/shmem/rs-state0 bs=16 count=1 conv=notrunc 2>/dev/null
    A=\$(sudo cksum /dev/shmem/rs-state0 | cut -d' ' -f1); sudo ./rs-be; echo rc=\$?
    B=\$(sudo cksum /dev/shmem/rs-state0 | cut -d' ' -f1); [ \"\$A\" = \"\$B\" ] && echo unchanged")"
echo "$OUT8B"
check "8b: rs-be waits, says not initialised, exits 1, leaves the object untouched" 'echo "$OUT8B" | grep -q "still not initialised" && echo "$OUT8B" | grep -q "rc=1" && echo "$OUT8B" | grep -q unchanged'

step "summary"; grep -E '^(PASS|FAIL) ' "$LOG"
echo "=== [$(date '+%F %T')] RESULT template: $FAILS failure(s)"
exit $((FAILS > 0))
