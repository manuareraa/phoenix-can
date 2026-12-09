#!/usr/bin/env bash
# Soak: about an hour of random faults on unit 0's back end while CAN FD traffic flows both ways.
#   [SOAK_S=3600] [RATE=100] [GAP_MS=20] [HANG_PCT=20] [UPD_PCT=5] [VM_IP=...] scripts/soak.sh
# Stack: phoenix-fe + phoenix-be on CTU core 0 under QPLMS (config/phoenix.plms, heartbeat watchdog on),
# with phoenix-harness as the client (/dev/can0, standard CAN devctls) and the bus peer on core 1:
# RATE frames/s each way, CAN FD 64 bytes, every frame numbered, for SOAK_S seconds.
# A fault injector on the VM picks one fault at random, waits for the replacement back end, sleeps
# GAP_MS, and repeats until 10 s before the traffic ends:
#   kill   kill -9 the back end (a crash)                                        (the rest)
#   hang   SIGSTOP the back end: alive but frozen, so its heartbeat stops; QPLMS's watchdog must
#          notice, kill it and restart it                                       (HANG_PCT %)
#   update live update: check the other build (v1 <-> v2) with -C, install it, kill -9 the old
#          back end; the new version takes over                                 (UPD_PCT %)
# Pass = 0 lost, 0 duplicated, 0 corrupt, 0 client errors, 0 unknown, both ways; every fault was
# followed by exactly one new back end; at least one fault of each kind. The script prints the totals
# and the back end's own recovery times. Raw output goes to docs/results/soak-<time>.log (the full
# fault list and back-end log are kept next to it as .faults and .belog, gzipped).
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/docs/results"
TS="$(date +%Y%m%d-%H%M%S)"
LOG="$ROOT/docs/results/soak-$TS.log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP=plms
SOAK_S="${SOAK_S:-3600}"; RATE="${RATE:-100}"; GAP_MS="${GAP_MS:-20}"; HANG_PCT="${HANG_PCT:-20}"; UPD_PCT="${UPD_PCT:-5}"
vm(){ ssh -o BatchMode=yes -o ServerAliveInterval=30 "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
N=$((SOAK_S * RATE))
step "log $LOG  target $V  soak ${SOAK_S}s, $RATE frames/s each way ($N each way), gap ${GAP_MS}ms, hang ${HANG_PCT}%, update ${UPD_PCT}%"

step "build with qcc (QNX SDP 8.0): v1 and v2 back ends"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
make -C "$ROOT" OUT=build/v2 EXTRA=-DPH_BE_SW_VERSION=2 build/v2/phoenix-be >/dev/null || { echo "FAIL: build v2"; exit 1; }
B="$ROOT/build/$ARCH"
cp "$B/phoenix-be" "$B/phoenix-be.v1"; cp "$ROOT/build/v2/phoenix-be" "$ROOT/build/v2/phoenix-be.v2"

step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$B"/{phoenix-fe,phoenix-be.v1,phoenix-harness} "$ROOT/build/v2/phoenix-be.v2" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
. "$ROOT/scripts/sup-lib.sh"
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sup_stop
vm "sudo touch /tmp/soak.stop; for p in \$(pidin ar | grep -E 'sh /tmp/soak-inject.sh' | grep -v grep | awk '{print \$1}'); do sudo kill -9 \$p; done; true"   # a leftover injector from an earlier run
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done; cp /tmp/phoenix-be.v1 /tmp/phoenix-be; sudo rm -f /tmp/soak.stop /tmp/soak-faults.txt /tmp/soak-harness.txt"

step "start: front end, back end under QPLMS (watchdog every 10 ms)"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'; sleep 0.5"
sup_start_be
sleep 1
vm "sudo /tmp/phoenix-be.v1 -C -u0" | grep -q "is compatible" || { echo "FAIL: back end not up"; vm "tail -5 /tmp/be0.log"; sup_stop; exit 1; }

# The injector (runs on the VM). Each fault waits for a new back-end pid before the next one, so
# every fault hits a back end that is up; "no new back end within 10 s" is logged as STUCK.
GAP_S=$(awk "BEGIN{print $GAP_MS/1000}")
vm "cat > /tmp/soak-inject.sh <<'EOF'
pid(){ pidin ar | grep -E '^ *[0-9]+ +/tmp/phoenix-be -u0' | awk '{print \$1}' | head -1; }
n=0; kills=0; hangs=0; upds=0; stuck=0; ver=1
while [ ! -e /tmp/soak.stop ]; do
  p=\$(pid)
  if [ -z \"\$p\" ]; then sleep 0.05; continue; fi
  r=\$((RANDOM % 100))
  if [ \$r -lt $UPD_PCT ]; then
    if [ \$ver -eq 1 ]; then new=phoenix-be.v2; nv=2; else new=phoenix-be.v1; nv=1; fi
    if /tmp/\$new -C -u0 >/dev/null 2>&1; then
      cp /tmp/\$new /tmp/stage/pbe.new && mv -f /tmp/stage/pbe.new /tmp/phoenix-be
      kill -9 \$p; ver=\$nv; upds=\$((upds+1)); kind=\"update->v\$nv\"
    else echo \"update to \$new REFUSED by -C\"; sleep 1; continue; fi
  elif [ \$r -lt \$(( $UPD_PCT + $HANG_PCT )) ]; then kill -STOP \$p; hangs=\$((hangs+1)); kind=hang
  else kill -9 \$p; kills=\$((kills+1)); kind=kill; fi
  n=\$((n+1))
  w=0
  while :; do q=\$(pid); if [ -n \"\$q\" ] && [ \"\$q\" != \"\$p\" ]; then break; fi; w=\$((w+1)); if [ \$w -ge 200 ]; then stuck=\$((stuck+1)); echo \"fault \$n \$kind pid \$p: STUCK (no new back end in 10 s)\"; break; fi; sleep 0.05; done
  echo \"fault \$n \$kind pid \$p -> \$q\"
  sleep $GAP_S
done
echo \"INJECTOR faults=\$n kills=\$kills hangs=\$hangs updates=\$upds stuck=\$stuck\"
EOF
echo injector written"

step "traffic: phoenix-harness, $N frames each way at $RATE/s, CAN FD 64 (detached on the VM)"
vm "cd /tmp; sudo sh -c 'nohup ./phoenix-harness -m phoenix -n $N -r $RATE -k 0 -f -W 500 >/tmp/soak-harness.txt 2>&1 &'; sleep 1; head -3 /tmp/soak-harness.txt"
step "faults: injector started (runs as root, detached)"
vm "cd /tmp; sudo sh -c 'nohup sh /tmp/soak-inject.sh >/tmp/soak-faults.txt 2>&1 &'; echo ok"

T_END=$((SECONDS + SOAK_S - 10))
while [ $SECONDS -lt $T_END ]; do
    sleep 60
    echo "[$(date '+%T')] faults so far: $(vm "grep -c '^fault ' /tmp/soak-faults.txt" | tr -d ' \r')  stuck: $(vm "grep -c STUCK /tmp/soak-faults.txt" | tr -d ' \r')  back-end starts: $(vm "grep -c 'serving, software' /tmp/be0.log" | tr -d ' \r')"
done
step "stop the injector (10 s before the traffic ends) and wait for the harness"
vm "sudo touch /tmp/soak.stop"
for i in $(seq 1 120); do [ "$(vm "grep -c '^RESULT tx ' /tmp/soak-harness.txt" | tr -d ' \r')" = 1 ] && break; sleep 5; done
sleep 3

step "injector summary"
vm "grep -v '^fault ' /tmp/soak-faults.txt; tail -3 /tmp/soak-faults.txt"
vm "cat /tmp/soak-faults.txt" > "$LOG.faults"
vm "cat /tmp/be0.log" > "$LOG.belog"
step "harness output"
vm "cat /tmp/soak-harness.txt" | tee "$LOG.harness"

INJ="$(grep '^INJECTOR ' "$LOG.faults" | tail -1)"
NF=$(echo "$INJ" | grep -oE 'faults=[0-9]+' | cut -d= -f2); NK=$(echo "$INJ" | grep -oE 'kills=[0-9]+' | cut -d= -f2)
NH=$(echo "$INJ" | grep -oE 'hangs=[0-9]+' | cut -d= -f2); NU=$(echo "$INJ" | grep -oE 'updates=[0-9]+' | cut -d= -f2)
NS=$(echo "$INJ" | grep -oE 'stuck=[0-9]+' | cut -d= -f2)
STARTS=$(grep -c 'serving, software' "$LOG.belog"); V2=$(grep -c 'serving, software v2' "$LOG.belog")
step "back-end recovery times (from its own log: start -> serving)"
grep -oE 'recovery took [0-9.]+ ms' "$LOG.belog" | awk '{print $3}' | sort -n | awk '{a[NR]=$1} END { i=int(NR*0.99); if (i<1) i=1; if (NR) printf "RECOVERY n=%d min=%.3f median=%.3f p99=%.3f max=%.3f ms\n", NR, a[1], a[int((NR+1)/2)], a[i], a[NR] }'
grep -E 'overrun|lost|guard' "$LOG.belog" | sort | uniq -c | sort -rn | head -5

step "checks"
check "injector finished and counted its faults ($INJ)" '[ -n "$INJ" ]'
check "at least 10000 faults ($NF)" '[ "${NF:-0}" -ge 10000 ]'
check "every kind of fault happened (kills=$NK hangs=$NH updates=$NU)" '[ "${NK:-0}" -ge 1 ] && [ "${NH:-0}" -ge 1 ] && [ "${NU:-0}" -ge 1 ]'
check "no fault left the back end down (stuck=$NS)" '[ "${NS:-1}" -eq 0 ]'
check "one new back end per fault (starts=$STARTS = faults+1=$(( ${NF:-0} + 1 )))" '[ "$STARTS" -eq $(( ${NF:-0} + 1 )) ]'
check "live updates ran software v2 ($V2 starts on v2)" '[ "$V2" -ge 1 ]'
for d in rx tx; do
    L=$(grep -E "^RESULT $d " "$LOG.harness")
    check "$d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors, 0 unknown ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
done
gzip -f "$LOG.faults" "$LOG.belog"
sup_stop
if [ "$FAILS" -eq 0 ]; then echo "RESULT PASS: soak ${SOAK_S}s, ${NF} faults (${NK} kill -9, ${NH} hangs, ${NU} live updates), 0 lost / 0 duplicated / 0 corrupt / 0 client errors both ways"; RC=0
else echo "RESULT FAIL: $FAILS check(s) failed"; RC=1; fi
step "done (log $LOG)"
exit $RC
