#!/usr/bin/env bash
# Least privilege: run Phoenix under a QNX security policy and prove both halves of it.
#   [VM_IP=...] scripts/secpol.sh [-n frames] [-r rate] [-k kills]
# Policy: config/phoenix-secpol.txt. phoenix-be (type phx_be_t) gets only I/O privity, IRQ 10 and the
# CTU's 64 KiB register window; phoenix-fe (type phx_fe_t) gets path names and a public channel and
# no hardware ability at all. Untyped processes (the rest of the VM) keep QNX's default behaviour.
# Steps:
#   1. compile the policy on the host (secpolcompile -m), push it on the VM (secpolpush), start
#      secpolmonitor -aps to record every ability use and every denial
#   2. DENIALS (must fail, and secpolmonitor must say why):
#      a) the back-end binary run under the front end's type: no I/O privity, no device access
#      b) the front end asked to register a path outside its rule (/dev/can1): refused
#   3. WORKS UNDER THE POLICY: QPLMS starts both processes under their types (stype in
#      config/phoenix.plms); load both ways with the back end killed, then the front end killed,
#      then a back-end hang caught by the QPLMS heartbeat. 0 lost / dup / corrupt / client errors.
#   4. the abilities phoenix-be actually used are exactly IO, MEM_PHYS inside its BAR, INTERRUPT(10);
#      no denial was logged for either Phoenix type during step 3
# The policy stays loaded on the VM afterwards (it only affects processes started under a Phoenix
# type); reboot the VM to remove it.
# Logs every step to logs/secpol-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/secpol-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP=plms
N=3000; R=500; K=8
while getopts "n:r:k:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; k) K=$OPTARG;; *) echo "usage: $0 [-n frames] [-r rate] [-k kills]"; exit 2;; esac; done
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
# secpolmonitor block-buffers its output when it goes to a file (and loses it when killed), so it runs
# on a pseudo-terminal (ssh -tt) and its lines are captured here, live, in $LOG.secmon.
# mon: the Phoenix-related lines from line $MOFF on (loader mmaps and sshd noise left out).
MOFF=1; MONPID=
mon(){ tr -d '\r' < "$LOG.secmon" | tail -n +"$MOFF" | grep -E 'phx_|error' | grep -v -E 'MAP_FIXED|PROT_EXEC|sshd'; }
mon_stop(){ vm "sudo slay -f secpolmonitor >/dev/null 2>&1; true"; [ -n "$MONPID" ] && { kill "$MONPID" 2>/dev/null; wait "$MONPID" 2>/dev/null; }; MONPID=; }
trap mon_stop EXIT
step "log $LOG  target $V  load: $N frames at $R/s each way, CAN FD 64 B, $K kills per run"

step "build and compile the policy"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
secpolcompile -m -o "$ROOT/build/phoenix-secpol.bin" "$ROOT/config/phoenix-secpol.txt" || { echo "FAIL: secpolcompile"; exit 1; }
ls -l "$ROOT/build/phoenix-secpol.bin"
. "$ROOT/scripts/sup-lib.sh"
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-harness} "$ROOT/build/phoenix-secpol.bin" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sup_stop
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"

step "1) push the policy and start secpolmonitor"
vm "sudo ln -sPf /tmp/phoenix-secpol.bin /proc/boot/secpol.bin && ls -l /proc/boot/secpol.bin && sudo secpolpush && echo pushed; sudo secpol -Q"
vm "sudo slay -f -9 secpolmonitor >/dev/null 2>&1; true"   # it needs the trace system to itself
ssh -tt -o BatchMode=yes "$V" "sudo secpolmonitor -aps" > "$LOG.secmon" 2>&1 &
MONPID=$!; sleep 1.5
Q=$(vm "sudo secpol -Q")
check "a policy is in force ($Q)" "echo '$Q' | grep -q 'policy id:' && ! echo '$Q' | grep -q 'policy id:0\$'"

step "2a) DENIAL: the back-end binary under the front end's type must not reach the hardware"
OUT=$(vm "cd /tmp; sudo sh -c 'on -T phx_fe_t ./phoenix-be -u0 -c0; echo rc=\$?'")
echo "$OUT"; sleep 0.5
M=$(mon | grep 'phoenix-be' | grep 'phx_fe_t' | grep -E 'lacks|error' | head -3); echo "secpolmonitor: $M"
check "2a: phoenix-be under phx_fe_t is refused I/O privity and exits" "echo '$OUT' | grep -q 'ThreadCtl(IO): Operation not permitted' && ! echo '$OUT' | grep -q 'rc=0'"
check "2a: secpolmonitor names the missing ability" "echo '$M' | grep -q 'phx_fe_t lacks ability IO'"

step "2b) DENIAL: the front end may register /dev/can0/* only"
OUT=$(vm "cd /tmp; sudo sh -c 'on -T phx_fe_t ./phoenix-fe -c -u1 & sleep 1'; ls -d /dev/can1 2>&1; sudo slay -f phoenix-fe >/dev/null 2>&1; true")
echo "$OUT"; sleep 0.3
M=$(mon | grep -i 'can1' | head -3); echo "secpolmonitor: $M"
check "2b: phoenix-fe -u1 under phx_fe_t cannot attach /dev/can1" "echo '$OUT' | grep -q 'Permission denied' && echo '$OUT' | grep -q 'No such file'"
vm "sudo rm -f /dev/shmem/phoenix-can1 2>/dev/null; true"

step "3) QPLMS starts both processes under their types"
MOFF=$(( $(wc -l < "$LOG.secmon") + 1 ))   # step 4 looks only at what happened from here on
sup_stop; vm "sudo rm -f /tmp/fe0.log /tmp/be0.log /dev/shmem/phoenix-can0"   # clean start; QPLMS restarts then reuse it
vm "cd /tmp; sudo sh -c './plms -v -m 10 -s all /tmp/phoenix.plms >/tmp/plms.log 2>&1 &'; sleep 1.5; tail -3 /tmp/plms.log; sudo pidin -f a_n | grep -E 'phoenix-(fe|be)'"
T=$(vm "sudo pidin -f a_n | grep -E 'phoenix-(fe|be)'")
check "3: phoenix-fe runs as phx_fe_t and phoenix-be as phx_be_t" "echo '$T' | grep -q 'phx_fe_t.*phoenix-fe' && echo '$T' | grep -q 'phx_be_t.*phoenix-be'"
for tgt in be fe; do
    step "3) load with $K kills of the $tgt (restarted by QPLMS under its type)"
    vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r $R -k $K -T $tgt -f -W 500" > "$LOG.$tgt.harness" 2>&1
    cat "$LOG.$tgt.harness"
    for d in rx tx; do
        L=$(grep -E "^RESULT $d " "$LOG.$tgt.harness")
        if [ "$tgt" = be ]; then
            check "3 kill-be $d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0'"
        else   # same verdict as scripts/fe-crash.sh: clients see a front-end crash (their fd breaks,
               # they reopen) and may get a duplicate, but nothing is lost or corrupt
            check "3 kill-fe $d: 0 lost, 0 corrupt, clients saw the crash ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=[0-9]+ corrupt=0 client_errors=[1-9]'"
        fi
    done
    check "3 kill-$tgt: QPLMS restarted the $tgt for every kill ($(grep -c 'no victim' "$LOG.$tgt.harness") kill(s) found no process)" "! grep -q 'no victim' '$LOG.$tgt.harness'"
done
T=$(vm "sudo pidin -f a_n | grep -E 'phoenix-(fe|be)'")
check "3: the restarted processes kept their types" "echo '$T' | grep -q 'phx_fe_t.*phoenix-fe' && echo '$T' | grep -q 'phx_be_t.*phoenix-be'"

step "3) a back-end hang under the policy: the QPLMS heartbeat still works for a typed process"
sup_stop; vm "sudo rm -f /tmp/be0.log /dev/shmem/phoenix-can0"
vm "cd /tmp; sudo sh -c 'PHOENIX_HANG=tx_after_journal:1001 ./plms -v -m 10 -s all /tmp/phoenix.plms >/tmp/plms.log 2>&1 &'; sleep 1.5"
vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r 250 -k 0 -f -W 500" > "$LOG.hang.harness" 2>&1
cat "$LOG.hang.harness"
vm "grep -E 'QPLMS|TEST hanging|serving' /tmp/be0.log | tail -6"
NH=$(vm "grep -c 'TEST hanging' /tmp/be0.log" | tr -d ' \r'); NS=$(vm "grep -c 'serving, software' /tmp/be0.log" | tr -d ' \r')
HB=$(vm "grep -c 'QPLMS watchdog: connected' /tmp/be0.log" | tr -d ' \r')
check "3 hang: heartbeat connected under phx_be_t ($HB) and every hang restarted (hangs=$NH starts=$NS)" '[ "${HB:-0}" -ge 1 ] && [ "${NH:-0}" -ge 1 ] && [ "${NS:-0}" -ge "${NH:-0}" ]'
for d in rx tx; do
    L=$(grep -E "^RESULT $d " "$LOG.hang.harness")
    check "3 hang $d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0'"
done

step "4) what the Phoenix types used, and any denial, per secpolmonitor during step 3"
mon | sed -E 's/\(pid:[0-9]+\) //' | sort | uniq -c | sort -rn | head -20
BEUSE=$(mon | grep 'type phx_be_t uses ability' | grep -oE 'ability [A-Z_]+' | awk '{print $2}' | sort -u | tr '\n' ' ')
RANGES=$(mon | grep 'type phx_be_t uses ability MEM_PHYS' | grep -oE 'MEM_PHYS\([0-9]+ - [0-9]+\)' | sort -u)
echo "phoenix-be used: $BEUSE"; echo "MEM_PHYS ranges: $RANGES" | tr '\n' ' '; echo
DEN=$(mon | grep -E 'phx_(fe|be)_t' | grep -E 'lacks|failed|error' | head -5)
check "4: no denial for phx_fe_t or phx_be_t while Phoenix ran (${DEN:-none})" '[ -z "$DEN" ]'
check "4: phoenix-be used exactly the abilities IO, INTERRUPT, MEM_PHYS ($BEUSE)" '[ "$BEUSE" = "INTERRUPT IO MEM_PHYS " ]'
INR=$(echo "$RANGES" | awk -F'[( )]' 'NF { lo=$2+0; hi=$4+0; if (lo < 4273537024 || hi > 4273602559) bad=1; n++ } END { print (n && !bad) ? "yes" : "no" }')
check "4: every MEM_PHYS use is inside the CTU BAR 0xfeb90000-0xfeb9ffff ($INR)" '[ "$INR" = yes ]'
sup_stop
mon_stop
SUM=$(grep -E '^(PASS|FAIL) ' "$LOG"); step "summary"; echo "$SUM"   # read first: the log is our own stdout
step "RESULT secpol: $FAILS failure(s)"
exit $((FAILS > 0))
