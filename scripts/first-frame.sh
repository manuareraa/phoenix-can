#!/usr/bin/env bash
# First-frame cut test: a back end killed inside the very first RX frame it ever reads, before it has
# learned how far the controller's read pointer moves per word (ptr_unit, see rx_recover).
#   [VM_IP=...] scripts/first-frame.sh
# Unit 0's back end runs with PHOENIX_CRASH=rx_after_pop:1 on fresh shared memory (phoenix-fe -c):
# every back end dies right after its first FIFO word pop, so ptr_unit is never learned, and each
# restart has to resume the cut frame with the fallback unit (4 on QEMU). A wrong fallback makes the
# recovery see "RX state unclear", flush the FIFO and lose frames.
#   Pass: unit 0 reads f1..f5 in order, rx_lost=0, frames resumed (rx_resumed > 0), ptr_unit fallback used.
#   (Written to kill mutant M05 of ai/mutants-20261205-101452.json, which the rest of the suite missed.)
# Logs every step to logs/first-frame-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/first-frame-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  target $V"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-stat} "$QNX_SDP"/target/qnx/x86_64/bin/canctl "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
stop_all(){ vm "sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"; sleep 0.5; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
field(){ echo "$1" | grep -oE "(^| )$2=[0-9]+" | head -1 | cut -d= -f2; }

step "start: fresh shared memory on both units; unit 0's back end dies after every first word pop"
stop_all
vm "cd /tmp; sudo rm -f /dev/shmem/phoenix-can0* /dev/shmem/phoenix-can1*
    sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5
    sudo sh -c 'PHOENIX_CRASH=rx_after_pop:1 ./phoenix-sup -n 1000 -- /tmp/phoenix-be -u0 -c0 >/tmp/be0.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'; sleep 1"
step "send f1..f5 from unit 1, 0.5 s apart (each frame takes several back-end deaths to read)"
vm "for m in f1 f2 f3 f4 f5; do sudo /tmp/canctl -u1 -w 0x123,0,\$m >/dev/null; sleep 0.5; done; sleep 1.5"
GOT=$(vm "for i in \$(seq 1 30); do sudo /tmp/canctl -u0 -n -r; done" | grep -E '^ +[a-z]+[0-9]*\.$' | sed 's/[ .]//g' | tr '\n' ' ')
H=$(vm "sudo /tmp/phoenix-stat -u0" | grep '^HEALTH'); echo "$H"
vm "echo deaths: \$(grep -c 'died' /tmp/be0.log); grep -E 'resuming|unclear|lost|TEST' /tmp/be0.log | sort | uniq -c | sort -rn | head -8"
DEATHS=$(vm "grep -c 'died' /tmp/be0.log" | tr -d ' \r')
echo "unit 0 got: [$GOT]"
check "unit 0 read f1..f5 in order, nothing lost or repeated" '[ "$GOT" = "f1 f2 f3 f4 f5 " ]'
check "no frame counted lost (rx_lost=$(field "$H" rx_lost))" '[ "$(field "$H" rx_lost)" = 0 ]'
check "cut frames were resumed (rx_resumed=$(field "$H" rx_resumed)) after $DEATHS back-end deaths" '[ "$(field "$H" rx_resumed)" -gt 0 ] && [ "${DEATHS:-0}" -ge 5 ]'
stop_all
step "RESULT first-frame: $FAILS failure(s)"
exit $((FAILS > 0))
