#!/usr/bin/env bash
# Corrupted-back-end test: the front end must not trust what the back end writes.
#   [VM_IP=...] scripts/corrupt.sh
# With the back ends stopped, phoenix-scribble writes impossible values into unit 0's back-end part
# (/phoenix-can0.be): an rx_head 2^40 ahead of rx_tail, a slot with the wrong sequence number, and
# a slot with len=255. Then it undoes them and starts the back ends again.
#   Pass: the front end stays up (same pid), counts the refusals (fe_ring_errors), accepts a TX write
#   meanwhile, delivers the len=255 slot clamped to 64 bytes (no crash), and serves RX again after
#   the undo. fe_ring_errors grows on every RX pass while a bad value stands (passes, not events), so
#   the wrong-seq check samples it twice after the scribble, once rx_head is sane again.
# Logs every step to logs/corrupt-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/corrupt-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  target $V"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-stat,phoenix-scribble} "$QNX_SDP"/target/qnx/x86_64/bin/canctl "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
stop_all(){ vm "sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"; sleep 0.5; }
stop_be(){ vm "sudo slay -f -9 phoenix-sup phoenix-be >/dev/null 2>&1; true"; sleep 0.5; }
start_be(){ vm "cd /tmp; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >>/tmp/be0.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >>/tmp/be1.log 2>&1 &'"; sleep 1; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
field(){ echo "$1" | grep -oE "(^| )$2=[0-9]+" | head -1 | cut -d= -f2; }
fepid(){ vm "slay -p phoenix-fe" | tr -s ' \r\n' ' '; }   # both front ends' pids (slay -p lists, sends nothing)
health(){ vm "sudo /tmp/phoenix-stat -u0" | grep '^HEALTH'; }
readu0(){ vm "for i in \$(seq 1 ${1:-5}); do sudo /tmp/canctl -u0 -n -r; done"; }

step "start both units on fresh shared memory; check a frame gets through"
stop_all
vm "cd /tmp; sudo rm -f /dev/shmem/phoenix-can0* /dev/shmem/phoenix-can1* /tmp/be0.log /tmp/be1.log
    sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5"
start_be
vm "sudo /tmp/canctl -u1 -w 0x123,0,ok1 >/dev/null"; sleep 0.3
R=$(readu0 3); echo "$R"
check "baseline: unit 0 reads ok1" 'echo "$R" | grep -q "ok1"'
PID0=$(fepid); echo "front-end pids: $PID0"; G0=$(field "$(health)" fe_gen)
E0=$(field "$(health)" fe_ring_errors); echo "fe_ring_errors before: $E0"

step "stop the back ends (the front ends keep running); scribble rx_head = rx_tail + 2^40"
stop_be
vm "sudo /tmp/phoenix-scribble -u0 head"; sleep 0.3
H=$(health); echo "$H"; E1=$(field "$H" fe_ring_errors)
check "front end still up, same pid" '[ -n "$PID0" ] && [ "$(fepid)" = "$PID0" ]'
check "refusal counted (fe_ring_errors $E0 -> $E1)" '[ "${E1:-0}" -gt "${E0:-0}" ]'
check "a TX write on unit 0 is still accepted while RX is refused" 'vm "sudo /tmp/canctl -u0 -w 0x124,0,tx1 >/dev/null && echo ok" | grep -q ok'

step "scribble a slot with the wrong sequence number"
vm "sudo /tmp/phoenix-scribble -u0 seq"; sleep 0.3
E2=$(field "$(health)" fe_ring_errors); sleep 0.3; E3=$(field "$(health)" fe_ring_errors)
R=$(readu0 2); echo "read: [$R]"
# rx_head is tail+1 now (sane), so only the bad seq can make the counter keep growing.
check "wrong-seq slot refused and counted (fe_ring_errors $E2 -> $E3 in 0.3 s with rx_head sane), nothing delivered" '[ "${E3:-0}" -gt "${E2:-0}" ] && ! echo "$R" | grep -q ZZZ'
check "front end still up, same pid" '[ "$(fepid)" = "$PID0" ]'

step "scribble a slot with len=255 (buffer is 64 bytes)"
vm "sudo /tmp/phoenix-scribble -u0 len"; sleep 0.3
R=$(readu0 2); echo "read: [$R]"
check "len=255 slot delivered with dat len 64 (clamped), the slot's data intact" 'echo "$R" | grep -q "dat len = 64" && echo "$R" | grep -q ZZZZ'
check "front end still up after delivering it, same pid" '[ "$(fepid)" = "$PID0" ]'
vm "grep -c 'refused' /tmp/fe0.log | sed 's/^/front-end refusal log lines (once per back-end generation): /'; grep refused /tmp/fe0.log | head -3"

step "undo (rx_head = rx_tail), start the back ends again, check RX works"
vm "sudo /tmp/phoenix-scribble -u0 fix"
start_be
vm "sudo /tmp/canctl -u1 -w 0x125,0,ok2 >/dev/null"; sleep 0.3
R=$(readu0 5); echo "$R"
check "unit 0 reads ok2 after the undo" 'echo "$R" | grep -q "ok2"'
check "front end never restarted, same pid and fe_gen" '[ "$(fepid)" = "$PID0" ] && [ "$(field "$(health)" fe_gen)" = "$G0" ]'
stop_all
step "RESULT corrupt: $FAILS failure(s)"
exit $((FAILS > 0))
