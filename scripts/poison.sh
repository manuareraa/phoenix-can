#!/usr/bin/env bash
# Poison-frame test for the crash-loop guard (docs/DESIGN.md "Poison frames").
#   [VM_IP=...] scripts/poison.sh
# Unit 0's back end runs with PHOENIX_POISON_ID=0x666: it segfaults whenever it handles a frame with
# CAN ID 0x666, every time (a model of a driver bug one frame triggers). Unit 1 is a normal stack.
#   RX case: unit 1 sends f1..f5, the poison frame, f6..f10; unit 0 must read f1..f10.
#   TX case: unit 0 sends t1..t5, the poison frame, t6..t10 while unit 1 sends r1..r10 to unit 0;
#            unit 1 must read t1..t10 and unit 0 r1..r10.
#   Drop killed: the RX case again, but the poison frame crashes the back end while it is still
#            being read (PHOENIX_POISON_WHERE=read), and the back end is also killed after every
#            word it discards while dropping (PHOENIX_CRASH=rx_drop_mid:1): the drop must resume
#            and finish.
#   Control: the same RX case with the guard off (-p 0): the back end crash-loops (phoenix-sup -n 30
#            caps it) and f6..f10 never arrive.
# Logs every step to logs/poison-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/poison-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  target $V"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup} "$QNX_SDP"/target/qnx/x86_64/bin/canctl "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
stop_all(){ vm "sudo slay -f -9 phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"; sleep 0.5; }
# start <guard n> <sup max restarts> [extra env]: unit 0 poisoned, unit 1 normal
start(){
    stop_all
    vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5; sudo sh -c '${3:-} PHOENIX_POISON_ID=0x666 ./phoenix-sup -n $2 -- /tmp/phoenix-be -u0 -c0 -p $1 >/tmp/be0.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'; sleep 1"
}
send(){ vm "for m in $2; do if [ \$m = POISON ]; then sudo /tmp/canctl -u$1 -w 0x666,0,bad; else sudo /tmp/canctl -u$1 -w 0x123,0,\$m; fi >/dev/null; sleep 0.05; done"; }
readall(){ vm "for i in \$(seq 1 30); do sudo /tmp/canctl -u$1 -n -r; done" | grep -E '^ +[a-z]+[0-9]*\.$' | sed 's/[ .]//g' | tr '\n' ' '; }
drops(){ vm "grep -cE 'crash loop: (dropped|RX frame end unknown)' /tmp/be0.log" | tr -d ' \r'; }
check(){ if [ "$2" = "$3" ]; then echo "PASS $1: $2"; else echo "FAIL $1: want [$3] got [$2]"; FAILS=$((FAILS+1)); fi; }
FAILS=0
L5="f1 f2 f3 f4 f5"; R5="f6 f7 f8 f9 f10"

step "RX case, guard on (-p 3)"
start 3 1000
send 1 "$L5 POISON $R5"; sleep 0.5
check "rx guard: unit 0 got everything but the poison frame" "$(readall 0)" "$L5 $R5 "
vm "grep -E 'crash loop|died|TEST' /tmp/be0.log | head -12; echo restarts: \$(grep -c 'died' /tmp/be0.log)"
check "rx guard: exactly one frame dropped" "$(drops)" "1"

step "TX case, guard on, RX traffic flowing the other way at the same time"
start 3 1000
vm "for i in \$(seq 1 10); do sudo /tmp/canctl -u1 -w 0x321,0,r\$i >/dev/null; sleep 0.04; done" & BG=$!
send 0 "t1 t2 t3 t4 t5 POISON t6 t7 t8 t9 t10"; wait $BG; sleep 0.5   # not a bare wait: that also waits for the tee above
check "tx guard: unit 1 got everything but the poison frame" "$(readall 1)" "t1 t2 t3 t4 t5 t6 t7 t8 t9 t10 "
check "tx guard: unit 0 still got all its RX" "$(readall 0)" "r1 r2 r3 r4 r5 r6 r7 r8 r9 r10 "
vm "grep -E 'crash loop|died' /tmp/be0.log | head -12; echo restarts: \$(grep -c 'died' /tmp/be0.log)"
check "tx guard: exactly one frame dropped" "$(drops)" "1"

step "RX case, poison hits mid-read, guard on, back end also killed after every word it discards while dropping"
start 3 1000 "PHOENIX_POISON_WHERE=read PHOENIX_CRASH=rx_drop_mid:1"
send 1 "$L5 POISON $R5"; sleep 1
check "drop killed: unit 0 got everything but the poison frame" "$(readall 0)" "$L5 $R5 "
vm "grep -E 'crash loop|resuming|died' /tmp/be0.log | head -14; echo restarts: \$(grep -c 'died' /tmp/be0.log)"
check "drop killed: exactly one frame dropped" "$(drops)" "1"
KD=$(vm "grep -c 'a drop in progress' /tmp/be0.log" | tr -d ' \r')
if [ "${KD:-0}" -ge 1 ]; then echo "PASS drop killed: the drop was killed and resumed $KD time(s)"; else echo "FAIL drop killed: no resumed drop seen (the test did not exercise it)"; FAILS=$((FAILS+1)); fi

step "control: RX case with the guard off (-p 0), phoenix-sup gives up after 30 restarts"
start 0 30
send 1 "$L5 POISON $R5"; sleep 1.5
GOT="$(readall 0)"
echo "unit 0 got: [$GOT]"
vm "echo restarts: \$(grep -c 'died' /tmp/be0.log); tail -2 /tmp/be0.log"
if [ "$GOT" = "$L5 " ]; then echo "PASS control: crash loop without the guard; f6..f10 stuck behind the poison frame"; else echo "FAIL control: expected only [$L5]"; FAILS=$((FAILS+1)); fi

stop_all
step "RESULT poison: $FAILS failure(s)"
exit $((FAILS > 0))
