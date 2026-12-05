#!/usr/bin/env bash
# Closed loop: what a driver crash does to the application on the other end of the bus.
# Setpoints go out every 10 ms (-r 100), each with a sequence number. A model actuator acts on the
# newest one and goes to its safe state when no NEWER setpoint arrives within a timeout T (a
# deadline monitor, the way CANopen heartbeat consumers and AUTOSAR E2E timeouts work). The
# harness's ACTUATOR line counts, for each T in a sweep, how often that would have tripped.
# Four runs, all under QPLMS, same harness, same kill times:
#   nokill   Phoenix, no kills: the noise floor (trips here come from QEMU timing, not crashes)
#   restart  the one-process driver, SIGKILLed and restarted by QPLMS (what you get today)
#   phoenix  Phoenix, back end SIGKILLed and restarted by QPLMS
#   standby  Phoenix with a hot standby (config/phoenix-standby.plms), serving back end SIGKILLed
# Report only, no pass/fail on the trip counts: on this QEMU target a restart outage (kill to next
# frame) is 10-25 ms with or without Phoenix, so a deadline monitor trips about as often either way.
# What differs is what arrives after the outage: frames lost or not (the RESULT lines), and how
# long the outage is with a standby (OUTAGE lines). The script fails only if a run is missing.
# This is a model of the receiving application, computed from real arrival times on QEMU. It is
# not a real ECU or a measured vehicle. Logs every step to logs/closed-loop-<time>.log.
#   [VM_IP=...] [KILLS=40] scripts/closed-loop.sh
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/closed-loop-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
KILLS="${KILLS:-40}"; EVERY=900; WARM=1000
N=$(( (WARM + KILLS * EVERY + 2000) / 10 ))   # setpoints at 100/s: covers every kill plus 2 s
ARGS="-n $N -r 100 -K $EVERY -W $WARM -D 20"
SDP_BIN="$QNX_SDP/target/qnx/x86_64/usr/sbin"; SDP_LIB="$QNX_SDP/target/qnx/x86_64/usr/lib"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step "log $LOG  target $V  $N setpoints each way every 10 ms, $KILLS kills every $EVERY ms, under QPLMS"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
stop_all(){ vm "sudo slay -f -9 plms phoenix-harness phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; sudo rm -f /tmp/drv.log /tmp/be0.log /tmp/be1.log; true"; }
step "copy"; stop_all; vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-harness,ctucan-mono} "$SDP_BIN"/{plms,plmsctrl} "$SDP_LIB/libplms.so.1" "$ROOT"/config/{phoenix,phoenix-standby,mono}.plms "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
START_PHX="sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; sudo sh -c './plms -v -m 10 -s be /tmp/phoenix.plms >/tmp/plms.log 2>&1 &'"
START_SBY="sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; sudo sh -c './plms -v -m 10 -s standby /tmp/phoenix-standby.plms >/tmp/plms.log 2>&1 &'"
START_MONO='sudo sh -c "./plms -v -m 10 -s mono /tmp/mono.plms >/tmp/plms.log 2>&1 &"'
run(){   # $1 label  $2 harness mode  $3 kills  $4 start command
    step "run: $1"; stop_all
    vm "cd /tmp && $4"; sleep 1.5
    vm "cd /tmp && sudo ./phoenix-harness -m $2 $ARGS -k $3" | sed -E "s/^(RESULT|ACTUATOR|ONTIME|OUTAGE|RESTART) /\1 setup=$1 /" | tee -a "$LOG.runs"
}
: > "$LOG.runs"
run nokill  phoenix 0        "$START_PHX"
run restart mono    "$KILLS" "$START_MONO"
run phoenix phoenix "$KILLS" "$START_PHX"
run standby phoenix "$KILLS" "$START_SBY"
stop_all
echo
step "trips of the model actuator per timeout T (rx: the application reads a sensor through the driver; tx: an actuator on the bus receives setpoints the application sends)"
awk '/^ACTUATOR setup=/ { s=$2; sub("setup=","",s); d=$3; g=""; t="";
      for(i=4;i<=NF;i++){ split($i,kv,"="); if(kv[1]=="max_fresh_gap_ms") g=kv[2]; if(kv[1]~/^t[0-9]+$/) t=t" "kv[2]; if(kv[1]=="kills") k=kv[2] }
      print s, d, k, g t }' "$LOG.runs" > "$LOG.table"
printf '%-8s %-3s %5s %9s %5s %5s %5s %5s %5s %5s %5s\n' setup dir kills maxgap_ms T15 T20 T25 T30 T40 T50 T100
awk '{printf "%-8s %-3s %5s %9s %5s %5s %5s %5s %5s %5s %5s\n",$1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11}' "$LOG.table"
ROWS=$(wc -l < "$LOG.table")
echo; step "frames and outage per run"
grep -E '^(RESULT|OUTAGE|RESTART) ' "$LOG.runs" | awk '{print}'
[ "$ROWS" = 8 ] || { echo "=== RESULT closed-loop: FAIL expected 8 ACTUATOR lines, got $ROWS"; exit 1; }
step "RESULT closed-loop: report only (see the tables above); 4 runs complete"
