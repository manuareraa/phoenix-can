#!/usr/bin/env bash
# Stock canctl (QNX 8.0 SDP, unmodified binary) against phoenix-fe: two Phoenix stacks, unit 0 on
# core 0 and unit 1 on core 1 of the same QEMU CAN bus. Logs to logs/canctl-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/canctl-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
scp -q "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup} "$QNX_SDP"/target/qnx/x86_64/bin/canctl "$V:/tmp/stage/" && vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
vm "sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; true"; sleep 0.5
step "start two stacks"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/be0.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'; sleep 1; ls -l /dev/can0 /dev/can1"
step "device permissions: /dev/can0/tx0 is 0660 (phoenix-fe -m), so a non-root user must be refused"
vm "ls -l /dev/can0/; /tmp/canctl -u0 -w 0x7aa,0,nonroot; echo nonroot_rc=\$?"
PERM=$(sed -n '/^=== .*device permissions/,/^=== .*canctl help/p' "$LOG")
PERM_OK=0; echo "$PERM" | grep -qE '^c?rw-rw----.* tx0' && ! echo "$PERM" | grep -q 'nonroot_rc=0' && PERM_OK=1
step "RESULT canctl-test permissions: $([ $PERM_OK = 1 ] && echo 'PASS: mode 0660, non-root write refused' || echo FAIL)"
step "canctl help"; vm "sudo /tmp/canctl -h 2>&1 | head -40"
step "info / stats / message ID"
vm "sudo /tmp/canctl -u0 -i; sudo /tmp/canctl -u1 -i; sudo /tmp/canctl -u0,rx0 -M; sudo /tmp/canctl -u0,rx0 -m 0x48C0000; echo \"GET_MID from a new canctl (must be 0x48C0000, standard 0x123 in bits 18-28):\"; sudo /tmp/canctl -u0,rx0 -M; sudo /tmp/canctl -u0 -s"
step "write on unit 0 (WRITE_CANMSG_EXT), read on unit 1"
vm "sudo /tmp/canctl -u0 -w 0x123,0,hello; sudo /tmp/canctl -u0 -w 0x1abcdef,1,ext29; sleep 0.2; sudo /tmp/canctl -u1 -n -r; sudo /tmp/canctl -u1 -n -r; sudo /tmp/canctl -u1 -n -r"
step "raw write on unit 1 (TX_FRAME_RAW), read on unit 0"
vm "sudo /tmp/canctl -u1 -y 0x7ff,0,raw01; sleep 0.2; sudo /tmp/canctl -u0 -n -r"
step "kill -9 the unit-0 back end between a write and the read; canctl must still work"
KILL0='sudo kill -9 $(sudo pidin ar | grep -E "^ *[0-9]+ /tmp/phoenix-be -u0" | awk "{print \$1}" | head -1)'   # only the unit-0 back end, not its supervisor
vm "sudo /tmp/canctl -u1 -w 0x111,0,before; $KILL0; sudo /tmp/canctl -u1 -w 0x222,0,during; sleep 0.3; sudo /tmp/canctl -u0 -n -r; sudo /tmp/canctl -u0 -n -r; sudo /tmp/canctl -u0 -w 0x333,0,after; sleep 0.2; sudo /tmp/canctl -u1 -n -r; sudo /tmp/canctl -u1 -n -r; sudo /tmp/canctl -u1 -n -r"
step "empty queue: a nonblocking read must print nothing (no stale or repeated frame)"; vm "sudo /tmp/canctl -u0 -n -r; echo exit=\$?"
step "front-end restart: frames queued for nobody, and the mailbox ID, must survive kill -9 of phoenix-fe"
KILLFE0='sudo kill -9 $(sudo pidin ar | grep -E "^ *[0-9]+ \./phoenix-fe -c -u0" | awk "{print \$1}" | head -1)'
vm "cd /tmp; sudo /tmp/canctl -u0,rx0 -m 0x2220000; sudo /tmp/canctl -u1 -w 0x101,0,q1; sudo /tmp/canctl -u1 -w 0x102,0,q2; sudo /tmp/canctl -u1 -w 0x103,0,q3; sleep 0.3; $KILLFE0; sleep 0.2; echo 'front end down:'; ls /dev/can0 2>&1; sudo /tmp/canctl -u1 -w 0x104,0,q4_while_fe_down; sleep 0.3; sudo sh -c './phoenix-fe -u0 >>/tmp/fe0.log 2>&1 &'; sleep 0.7; tail -2 /tmp/fe0.log; echo 'GET_MID after restart (must be 0x2220000):'; sudo /tmp/canctl -u0,rx0 -M; echo 'reads (must be q1 q2 q3 q4_while_fe_down, then nothing):'; for i in 1 2 3 4 5; do sudo /tmp/canctl -u0 -n -r; done; sudo /tmp/canctl -u0 -i"
step "back-end logs"; vm "cat /tmp/be0.log /tmp/be1.log | tail -20"
step "stats after"; vm "sudo /tmp/canctl -u0 -s; sudo /tmp/canctl -u0 -e"
vm "sudo slay -f -9 phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"
# Verdict on the front-end restart part: the mailbox ID survived, and exactly the four queued frames
# came back in order (0x101..0x104), then nothing.
SEC=$(sed -n '/^reads (must be q1 q2 q3 q4_while_fe_down/,/^=== .*back-end logs/p' "$LOG")
MIDS=$(echo "$SEC" | grep -oE 'mid = 0x[0-9A-Fa-f]+' | awk '{print $3}' | tr '\n' ' ')
NREAD=$(echo "$SEC" | grep -c 'READ_CANMSG_EXT')
step "RESULT canctl-test: GET_MID $(grep -c '^GET_MID = 0x2220000' "$LOG") match(es); reads after the front-end restart: $NREAD ($MIDS)"
# Verdict on the back-end kill part: the frames written before, during and after the kill were each read
# back exactly once, in order (0x111 0x222 0x333), across the back-end restart.
KSEC=$(sed -n '/^=== .*kill -9 the unit-0 back end/,/^=== .*empty queue/p' "$LOG")
KMIDS=$(echo "$KSEC" | grep -E '^   mid = ' | awk '{print $3}' | tr '\n' ' ')
step "RESULT canctl-test back-end kill: frames read across the kill: $KMIDS(must be 0x111 0x222 0x333)"
[ "$PERM_OK" = 1 ] && grep -q '^GET_MID = 0x2220000' "$LOG" && [ "$NREAD" -eq 4 ] && [ "$MIDS" = "0x101 0x102 0x103 0x104 " ] && [ "$KMIDS" = "0x111 0x222 0x333 " ]
