#!/usr/bin/env bash
# Wedged controller: the fault a process restart cannot fix, and the escalation ladder that does.
#   [VM_IP=...] scripts/wedge.sh [-n frames] [-r rate]
# tools/ctucan-wedge writes the CTU core's TX_PRIORITY register to 0; QEMU's model then never sends a
# READY TX buffer, so the transmitter is stuck until the controller is re-initialised (the register
# survives a back-end restart). Runs under QPLMS with config/phoenix.plms (-s all: fe, be, health),
# CAN FD 64 B traffic both ways, no kills.
#   A  one-shot wedge mid-run, default ladder (-e 2): restart 1 inherits the wedge, restart 2 resets
#      the controller. Pass = TX 0 lost / dup / corrupt / unknown; RX the same except at most 1 frame
#      lost to the reset itself (a node in reset cannot see the bus) and flagged by E2E; exactly 1 reset,
#      no frame dropped by the crash-loop guard, no alarm, component "health" still STARTED.
#   B  negative control, same wedge with the ladder off (-e 0): restarts alone never fix it.
#      Pass = TX frames are lost (the run proves the test can fail) and no reset happened.
#   C  persistent wedge (re-written every 1 ms): resets do not help, so after alarm_m (3) resets the
#      back end latches the alarm and parks TX; RX keeps flowing. Pass = alarm latched, RX at most 1
#      lost per reset (3) and flagged by E2E, QPLMS component "health" in FAULT and its on_fault report in /tmp/health.log.
#      Then stop the wedge, clear with phoenix-stat -c, and a second run must be lossless both ways,
#      with the TX backlog drained and "health" STARTED again. The clear runs as type phx_ops_t of
#      config/phoenix-secpol.txt (pushed here): only that type has plms/control, the QPLMS ability
#      the re-arm needs; the same call as plain root (type default) must get EPERM.
# Logs every step to logs/wedge-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/wedge-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
N=4000; R=500
while getopts "n:r:" o; do case $o in n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-n frames] [-r rate]"; exit 2;; esac; done
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
PLMSCTRL="sudo LD_LIBRARY_PATH=/tmp /tmp/plmsctrl"
step "log $LOG  target $V  load: $N frames at $R/s each way, CAN FD 64 B, under QPLMS"

step "build"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
SUP=plms; . "$ROOT/scripts/sup-lib.sh"
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-harness,phoenix-stat,ctucan-wedge} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
step "push the security policy (phx_ops_t: the only type with plms/control)"
secpolcompile -m -o "$ROOT/build/phoenix-secpol.bin" "$ROOT/config/phoenix-secpol.txt" || { echo "FAIL: secpolcompile"; exit 1; }
scp -q -o BatchMode=yes "$ROOT/build/phoenix-secpol.bin" "$V:/tmp/phoenix-secpol.bin" || { echo "FAIL: copy policy"; exit 1; }
vm "sudo ln -sPf /tmp/phoenix-secpol.bin /proc/boot/secpol.bin && sudo secpolpush && echo pushed"
sup_stop
vm "sudo slay -f -9 ctucan-wedge >/dev/null 2>&1; cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done
    sed 's/args = \"-u0 -c0\"/args = \"-u0 -c0 -e 0\"/' /tmp/phoenix.plms > /tmp/phoenix-e0.plms; grep -c -- '-c0 -e 0' /tmp/phoenix-e0.plms"

# start(config): clean state, controller priority restored, plms starts fe + be + health
start(){
    sup_stop
    vm "sudo slay -f -9 phoenix-stat ctucan-wedge >/dev/null 2>&1; cd /tmp; sudo ./ctucan-wedge -c 0 -r
        sudo rm -f /dev/shmem/phoenix-can0* /tmp/be0.log /tmp/fe0.log /tmp/health.log
        sudo sh -c './plms -v -m 10 -s all /tmp/$1 >/tmp/plms.log 2>&1 &'; sleep 2
        $PLMSCTRL status fe; $PLMSCTRL status be; $PLMSCTRL status health; sudo ./phoenix-stat"
}
health(){ vm "sudo /tmp/phoenix-stat" | grep '^HEALTH'; }
field(){ echo "$1" | grep -oE "(^| )$2=[0-9]+" | cut -d= -f2; }
result_ok(){ grep -E "^RESULT $2 " "$1" | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |$)'; }
# RX across a controller reset during traffic: a node in reset does not see frames on the bus (QEMU's
# model drops them, as a real bus would), and the driver cannot count what never reached the FIFO. So
# allow at most $3 lost (1 per reset at this rate), nothing duplicated / corrupt / unknown, and every
# loss must be visible to the receiver's E2E sequence check (ok_some_lost > 0 when lost > 0).
rx_reset_ok(){ local r e l; r=$(grep -E "^RESULT rx " "$1"); e=$(grep -E "^E2E rx " "$1"); l=$(field "$r" lost)
  echo "$r" | grep -qE 'sent=[1-9][0-9]* .*duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |$)' &&
  [ -n "$l" ] && [ "$l" -le "$3" ] && { [ "$l" = 0 ] || [ "$(field "$e" ok_some_lost)" -gt 0 ]; } &&
  [ "$(field "$e" wrong_sequence)" = 0 ] && [ "$(field "$e" repeated)" = 0 ] && [ "$(field "$e" integrity_fail)" = 0 ]; }

DUR=$(( N / R ))
# ---------------- A ----------------
step "A: one-shot wedge 3 s into the run, ladder on (esc_n 2, alarm_m 3, window 60 s)"
start phoenix.plms
vm "cd /tmp; sudo sh -c './phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500 >/tmp/wedge-h.out 2>&1 &'
    sleep 3; sudo ./ctucan-wedge -c 0; sleep $((DUR + 4)); n=0; while [ \$n -lt 60 ] && ! grep -q '^ONTIME tx' /tmp/wedge-h.out; do sleep 1; n=\$((n+1)); done
    cat /tmp/wedge-h.out" > "$LOG.A.harness"
cat "$LOG.A.harness"
vm "cat /tmp/be0.log" > "$LOG.A.belog"
step "A: back-end log"; grep -E 'TX hardware wait|escalation|ALARM|guard|serving' "$LOG.A.belog" | tail -14
HA=$(health); echo "$HA"
NRES=$(grep -c 'escalation: controller reset' "$LOG.A.belog")
grep -E '^LATENCY tx ' "$LOG.A.harness" | grep -oE 'max_us=[0-9.]+' | head -1 | sed 's/^/A: TX outage = largest send-to-receive latency of any TX frame, /'
check "A tx: 0 lost, 0 duplicated, 0 corrupt, 0 client errors, 0 unknown ($(grep -E "^RESULT tx " "$LOG.A.harness"))" "result_ok '$LOG.A.harness' tx"
check "A rx: lost <= 1 (the 1 reset), 0 dup / corrupt / unknown, losses flagged by E2E ($(grep -E "^RESULT rx " "$LOG.A.harness"))" "rx_reset_ok '$LOG.A.harness' rx 1"
check "A: the wedge stalled TX (hw_stalls=$(field "$HA" hw_stalls))" '[ "$(field "$HA" hw_stalls)" -ge 1 ]'
check "A: exactly 1 escalation reset ($NRES in the log, esc_resets=$(field "$HA" esc_resets))" '[ "$NRES" = 1 ] && [ "$(field "$HA" esc_resets)" = 1 ]'
# The reset must come at the esc_n-th start in a row (2), not one later: an off-by-one in the ladder
# still gives exactly 1 reset, just one restart (and one stalled cycle) late. Added after an AI-written
# mutant (ai/README.md, M20) survived with the reset at start 3.
RSTART=$(awk '/escalation: start [0-9]+ in a row/{s=$0} /escalation: controller reset/{print s; exit}' "$LOG.A.belog" | grep -oE 'start [0-9]+' | cut -d' ' -f2)
check "A: the reset came at start ${RSTART:-?} in a row (esc_n = 2)" '[ "$RSTART" = 2 ]'
check "A: no frame dropped by the crash-loop guard, no alarm" '[ "$(field "$HA" poison_tx)" = 0 ] && [ "$(field "$HA" poison_rx)" = 0 ] && [ "$(field "$HA" alarm)" = 0 ]'
check "A: QPLMS component health still STARTED" 'vm "$PLMSCTRL status health" | grep -q STARTED'

# ---------------- B ----------------
step "B: negative control, same wedge with the ladder off (-e 0): restarts only"
start phoenix-e0.plms
vm "cd /tmp; sudo sh -c './phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500 >/tmp/wedge-h.out 2>&1 &'
    sleep 3; sudo ./ctucan-wedge -c 0; sleep $((DUR + 4)); n=0; while [ \$n -lt 60 ] && ! grep -q '^ONTIME tx' /tmp/wedge-h.out; do sleep 1; n=\$((n+1)); done
    cat /tmp/wedge-h.out" > "$LOG.B.harness"
cat "$LOG.B.harness"
vm "cat /tmp/be0.log" > "$LOG.B.belog"
grep -E 'TX hardware wait|escalation' "$LOG.B.belog" | tail -4
HB=$(health); echo "$HB"
TXL=$(grep -E '^RESULT tx ' "$LOG.B.harness" | grep -oE 'lost=[0-9]+' | head -1 | cut -d= -f2)
NST=$(grep -c 'TX hardware wait over' "$LOG.B.belog")
check "B: without the ladder TX never recovers (tx lost=$TXL, $NST stalled back ends, esc_resets=$(field "$HB" esc_resets))" '[ "${TXL:-0}" -gt 0 ] && [ "$NST" -ge 2 ] && [ "$(field "$HB" esc_resets)" = 0 ]'
check "B: RX unaffected by the TX wedge" "result_ok '$LOG.B.harness' rx"
# Each stalled back end is a restart with TX work pending and nothing moved, which is what the
# crash-loop guard looks for; it must still leave the frame alone (a stall is the ladder's case, here
# switched off), not drop it as poison after loop_n starts. A regression check: mutant M20 of
# ai/mutants-20261205-101452.json (guard ignoring hw_stalled) still passes it, because a stalled back
# end after the first one never starts a new frame, so the guard's "touched" test already leaves it out
# (ai/README.md).
check "B: the crash-loop guard dropped nothing across $NST stalled back ends (poison_tx=$(field "$HB" poison_tx))" '[ "$NST" -ge 3 ] && [ "$(field "$HB" poison_tx)" = 0 ] && [ "$(field "$HB" poison_rx)" = 0 ]'

# ---------------- C ----------------
NC=$(( R * 24 ))
step "C: persistent wedge (TX_PRIORITY re-written every 1 ms), $NC frames at $R/s: expect 3 resets, then the alarm"
start phoenix.plms
vm "cd /tmp; sudo sh -c './ctucan-wedge -c 0 -p 0 >/tmp/wedge-p.out 2>&1 &'; sleep 0.2
    sudo sh -c './phoenix-harness -m phoenix -n $NC -r $R -k 0 -f -W 500 >/tmp/wedge-h.out 2>&1 &'
    sleep 26; n=0; while [ \$n -lt 60 ] && ! grep -q '^ONTIME tx' /tmp/wedge-h.out; do sleep 1; n=\$((n+1)); done
    cat /tmp/wedge-h.out" > "$LOG.C1.harness"
cat "$LOG.C1.harness"
vm "cat /tmp/be0.log" > "$LOG.C.belog"
step "C: back-end log"; grep -E 'TX hardware wait|escalation|ALARM|parked' "$LOG.C.belog" | tail -16
HC=$(health); echo "$HC"
step "C: QPLMS view"
vm "$PLMSCTRL status health; $PLMSCTRL status be; grep -iE 'health|fault' /tmp/plms.log | tail -5; echo '--- /tmp/health.log'; cat /tmp/health.log" > "$LOG.C.plms"
cat "$LOG.C.plms"
check "C: alarm latched after 3 resets (alarm=$(field "$HC" alarm) esc_resets=$(field "$HC" esc_resets) alarms=$(field "$HC" alarms))" '[ "$(field "$HC" alarm)" = 1 ] && [ "$(field "$HC" esc_resets)" = 3 ] && [ "$(field "$HC" alarms)" = 1 ]'
check "C: RX kept flowing through the 3 resets and the alarm: lost <= 3, 0 dup / corrupt / unknown, losses flagged by E2E ($(grep -E '^RESULT rx ' "$LOG.C1.harness"))" "rx_reset_ok '$LOG.C1.harness' rx 3"
check "C: TX parked, not dropped: frames queued and none dropped by the guard (tx_backlog=$(field "$HC" tx_backlog))" '[ "$(field "$HC" tx_backlog)" -gt 0 ] && [ "$(field "$HC" poison_tx)" = 0 ]'
check "C: QPLMS put component health in FAULT" 'grep -E "health" "$LOG.C.plms" | grep -q FAULT'
check "C: the on_fault task wrote its HEALTH report" '[ "$(grep -c "^HEALTH .*alarm=1" "$LOG.C.plms")" -ge 2 ]'
check "C: the back end stayed up while parked (be STARTED)" 'grep -E "\bbe\b" "$LOG.C.plms" | grep -q STARTED'
# STARTED alone does not show it: a back end the watchdog restarts in a loop is STARTED again each
# time. The parked TX thread must keep counting as alive (tx_parked), so QPLMS leaves it alone:
# the back-end generation must not move while the alarm holds TX parked.
sleep 4; HC2=$(health); echo "$HC2"
check "C: no watchdog restarts while parked (be_gen $(field "$HC" be_gen) -> $(field "$HC2" be_gen) over 4+ s, alarm still $(field "$HC2" alarm))" '[ "$(field "$HC" be_gen)" = "$(field "$HC2" be_gen)" ] && [ "$(field "$HC2" alarm)" = 1 ]'

step "C: stop the wedge, clear the alarm (phoenix-stat -c), run again"
vm "sudo slay -f -9 ctucan-wedge >/dev/null 2>&1; cat /tmp/wedge-p.out"
vm "cd /tmp; sudo ./phoenix-stat -s; echo rc=\$?" > "$LOG.C.deny"; cat "$LOG.C.deny"
check "C: re-arm as plain root (type default) is refused (EPERM, no plms/control)" 'grep -q "Operation not permitted" "$LOG.C.deny" && grep -q "rc=1" "$LOG.C.deny"'
vm "cd /tmp; sudo on -T phx_ops_t ./phoenix-stat -c; sleep 1.5; $PLMSCTRL status health"
vm "cd /tmp; sudo ./phoenix-harness -m phoenix -n $N -r $R -k 0 -f -W 500" > "$LOG.C2.harness"
cat "$LOG.C2.harness"
vm "cat /tmp/be0.log" > "$LOG.C.belog2"
grep -E 'alarm cleared|escalation|serving' "$LOG.C.belog2" | tail -5
HC2=$(health); echo "$HC2"
for d in rx tx; do check "C after clear $d: lossless ($(grep -E "^RESULT $d " "$LOG.C2.harness"))" "result_ok '$LOG.C2.harness' $d"; done
check "C after clear: alarm off, backlog drained, the clear cost exactly 1 more reset (esc_resets=$(field "$HC2" esc_resets))" '[ "$(field "$HC2" alarm)" = 0 ] && [ "$(field "$HC2" tx_backlog)" = 0 ] && [ "$(field "$HC2" esc_resets)" = 4 ]'
check "C after clear: QPLMS component health STARTED again" 'vm "$PLMSCTRL status health" | grep -q STARTED'

sup_stop
vm "sudo slay -f -9 phoenix-stat ctucan-wedge >/dev/null 2>&1; sudo /tmp/ctucan-wedge -c 0 -r >/dev/null"
step "summary"; grep -E '^(PASS|FAIL) ' "$LOG"
step "RESULT wedge: $FAILS failure(s)"
exit $((FAILS > 0))
