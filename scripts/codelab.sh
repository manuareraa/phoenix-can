#!/usr/bin/env bash
# Checker for the codelab (docs/CODELAB.md). Builds YOUR back end (template/exercise/rs_be.c), runs one
# codelab step on the QNX 8.0 target, and prints PASS or FAIL with the line it expected.
#   VM_IP=<target> scripts/codelab.sh <step> [-s]
#   steps: 0 (smoke test) | 3 (break it) | 5 (exactly once) | 6 (negative control) | 7 (QPLMS + hang)
#   -s  use the finished back end (template/rs_be.c) instead of yours, to see what PASS looks like
# Steps 0-6 restart the back end with a plain shell loop, no QPLMS and no security policy. Step 7 uses
# QPLMS with a copy of template/rs.plms that has no security type. Nothing here changes the target's
# security policy (the full test with the template's policy is scripts/template.sh).
# Needs: QNX SDP 8.0 on this host, ssh to the target without a password, and root on the target
# (VM_USER=root, or a user with passwordless sudo; set SUDO= when you log in as root).
# Logs every step to logs/codelab-<step>-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
STEP="${1:-}"; shift || true
SOL=0; [ "${1:-}" = "-s" ] && SOL=1
case "$STEP" in 0|3|5|6|7) ;; *) echo "usage: $0 <0|3|5|6|7> [-s]   (see docs/CODELAB.md)"; exit 2;; esac
LOG="$ROOT/logs/codelab-$STEP-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUDO="${SUDO-sudo}"
N="${N:-1500}"; R="${R:-1500}"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1; }
say(){ echo; echo "=== $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; echo "     expected: $3"; FAILS=$((FAILS+1)); fi; }
field(){ echo "$1" | grep -oE "(^| )$2=[0-9]+" | head -1 | cut -d= -f2; }
BE=rs-be-ex; [ $SOL = 1 ] && BE=rs-be
say "codelab step $STEP on $V, back end: $BE ($([ $SOL = 1 ] && echo 'finished version' || echo 'yours')), log $LOG"

say "build"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: could not source $QNX_SDP/qnxsdp-env.sh"; exit 1; }
make -C "$ROOT" "build/x86_64/$BE" build/x86_64/rs-client || { echo "FAIL: build (fix the compiler errors above)"; exit 1; }

say "copy to the target"
FILES=("$ROOT/build/x86_64/$BE" "$ROOT/build/x86_64/rs-client")
if [ "$STEP" = 7 ]; then
    sed -e '/stype/d' -e "s#/tmp/rs-be\"#/tmp/$BE\"#" "$ROOT/template/rs.plms" > "$ROOT/build/codelab.plms"
    FILES+=("$ROOT/build/codelab.plms" "$QNX_SDP/target/qnx/x86_64/usr/sbin/plms" "$QNX_SDP/target/qnx/x86_64/usr/lib/libplms.so.1")
fi
# Copy beside, then rename: QNX refuses to overwrite a program that is still running (a back end
# left over from an earlier run would make a direct copy fail).
vm "mkdir -p /tmp/stage" >/dev/null
scp -q -o BatchMode=yes "${FILES[@]}" "$V:/tmp/stage/" || { echo "FAIL: copy (is VM_IP right, and does ssh $V work without a password?)"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" >/dev/null

stop(){ vm "$SUDO touch /tmp/rs-stop; $SUDO slay -f -9 plms rs-be rs-be-ex >/dev/null 2>&1; sleep 0.3; true" >/dev/null; }
# run <env for the back end>: fresh state and device, the back end restarted by a loop (or QPLMS in
# step 7), N requests, then the client's RESULT line
run(){
    stop
    if [ "$STEP" = 7 ]; then
        vm "cd /tmp; $SUDO rm -f rs-stop rs-be.log; $SUDO ./rs-client -i && $SUDO sh -c '$1 ./plms -v -m 10 -s be /tmp/codelab.plms </dev/null >/tmp/rs-plms.log 2>&1 &'; sleep 1" >/dev/null
    else
        vm "cd /tmp; $SUDO rm -f rs-stop rs-be.log; $SUDO ./rs-client -i && $SUDO sh -c '(while [ ! -f /tmp/rs-stop ]; do $1 ./$BE 2>>/tmp/rs-be.log; done) </dev/null >/dev/null 2>&1 &'; sleep 0.5" >/dev/null
    fi
    vm "cd /tmp; $SUDO ./rs-client -n $N -r $R" | grep '^RESULT' | tail -1
    stop
}
ok(){ [ "$(field "$1" done)" = "$N" ] && [ "$(field "$1" lost)" = 0 ] && [ "$(field "$1" duplicated)" = 0 ] && [ "$(field "$1" bad)" = 0 ] && [ "$(field "$1" unknown)" = 0 ]; }
belog(){ say "last back-end log lines"; vm "tail -${1:-3} /tmp/rs-be.log"; }

case "$STEP" in
0)  say "smoke test: no faults"
    L="$(run "")"; echo "$L"; belog 2
    check "no faults: every request took effect exactly once" 'ok "$L" && [ "$(field "$L" restarts)" = 0 ]' \
        "RESULT template sent=$N done=$N lost=0 duplicated=0 bad=0 unknown=0 restarts=0 ...";;
3)  say "break it: the back end kills itself right after the side effect, every 150th request"
    L="$(run "RS_CRASH=after_issue:150")"; echo "$L"; belog
    check "the crashes show the bug: requests done twice" '[ "$(field "$L" duplicated)" -ge 1 ] && [ "$(field "$L" restarts)" -ge 5 ]' \
        "duplicated= about one per restart (about $((N/150))), restarts= about $((N/150))"
    echo "(once you have finished step 5, the same command gives duplicated=0)";;
5)  for p in after_journal after_issue after_done; do
        case $p in after_journal) br=rec_reissued;; after_issue) br=rec_done;; after_done) br=rec_stale;; esac
        say "crash window $p: the back end kills itself there every 150th request"
        L="$(run "RS_CRASH=$p:150")"; echo "$L"; belog 1
        check "$p: exactly once across $(field "$L" restarts) restarts, recovery took the $br branch" \
            'ok "$L" && [ "$(field "$L" restarts)" -ge 5 ] && [ "$(field "$L" $br)" -ge 5 ]' \
            "lost=0 duplicated=0 bad=0 unknown=0, restarts= about $((N/150)), $br= the same number"
    done;;
6)  say "negative control: RS_NAIVE=1 makes your recover() resend without asking the device"
    L="$(run "RS_NAIVE=1 RS_CRASH=after_issue:150")"; echo "$L"; belog 1
    check "without the device check, the same crashes duplicate requests" '[ "$(field "$L" duplicated)" -ge 1 ]' \
        "duplicated= about one per restart. If it is 0, your recover() ignores the naive flag, or the test cannot see the bug";;
7)  say "QPLMS restarts the back end and its heartbeat watchdog catches a hang every 400th request"
    L="$(run "RS_HANG=after_issue:400")"; echo "$L"; belog
    check "every hang caught and recovered, exactly once" 'ok "$L" && [ "$(field "$L" restarts)" -ge 2 ]' \
        "lost=0 duplicated=0, restarts= about $((N/400)), rec_done= the same number";;
esac
say "RESULT codelab step $STEP: $FAILS failure(s)   log: $LOG"
exit $((FAILS > 0))
