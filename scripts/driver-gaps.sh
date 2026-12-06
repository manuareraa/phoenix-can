#!/usr/bin/env bash
# Controller-gap checks for the CTU CAN FD back end, on the QNX 8.0 QEMU VM (scripts/driver-gaps.sh):
#   A  bit timing: BTR/BTR_FD from the rates (host unit test), bad rates refused, programmed at the controller
#      reset and held (not rewritten) when the back end restarts. QEMU reads BTR back as 0, so the read-back
#      check itself cannot be exercised here: the test checks what we wrote and says so.
#   B  RX timestamp: non-zero, advancing at the controller time-base rate, carried to ext.timestamp in microseconds.
#   C  RX filter: SET_MID + SET_MFILTER drop non-matching frames; exactly-once across kill -9 of the back end
#      and of the front end.
#   D  fault confinement: QEMU has none, so this runs a test build (phoenix-be-fakefault) that reads the fault
#      state from a file; it tests our state machine, counters, events and bus-off recovery request, not silicon.
# Usage: [VM_IP=...] scripts/driver-gaps.sh        Logs every step to logs/driver-gaps-<time>.log
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/driver-gaps-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1; }
FAIL=0; NCHK=0
chk(){ NCHK=$((NCHK+1)); if [ "$2" = 1 ]; then echo "PASS  $1"; else echo "FAIL  $1"; FAIL=$((FAIL+1)); fi; }
fld(){ echo "$1" | grep -o " $2=[^ ]*" | head -1 | cut -d= -f2; }
step "log $LOG  vm $VM_IP"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
step "host unit test of the bit-timing calculation (no QNX needed)"
gcc -Wall -Wextra -I"$ROOT/include" -o "$ROOT/build/ctu-timing-test" "$ROOT/tools/ctu-timing-test.c" "$ROOT/src/ctucan_timing.c" || { echo "FAIL: gcc"; exit 1; }
"$ROOT/build/ctu-timing-test" | tail -4; HRC=${PIPESTATUS[0]}
chk "ctu-timing-test: every accepted rate pair encodes, decodes and gives its rate and sample point; bad ones refused" $([ $HRC = 0 ] && echo 1 || echo 0)
W500=$("$ROOT/build/ctu-timing-test" 80000000 500000 2000000); W250=$("$ROOT/build/ctu-timing-test" 80000000 250000 1000000)
echo "expected words: 500k/2M $W500 ; 250k/1M $W250"
B500=$(echo "$W500" | grep -o 'BTR=0x[0-9a-f]*' | cut -d= -f2); F500=$(echo "$W500" | grep -o 'BTR_FD=0x[0-9a-f]*' | cut -d= -f2)
B250=$(echo "$W250" | grep -o 'BTR=0x[0-9a-f]*' | cut -d= -f2); F250=$(echo "$W250" | grep -o 'BTR_FD=0x[0-9a-f]*' | cut -d= -f2)

step "copy binaries"
vm "sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-be-fakefault phoenix-fe ctucan-mono >/dev/null 2>&1; mkdir -p /tmp/stage; sudo rm -f /tmp/ph-fake-fault*; true"
scp -q "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-be-fakefault,phoenix-sup,phoenix-stat,ctucan-reg,ctucan-mono} "$QNX_SDP"/target/qnx/x86_64/bin/canctl "$V:/tmp/stage/" && vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: copy"; exit 1; }
startfe(){ vm "cd /tmp; sudo sh -c './phoenix-fe $1 >>/tmp/fe$2.log 2>&1 &'; sleep 0.6"; }
stackup(){   # $1 = unit-0 back end command line (after phoenix-sup --)
    vm "sudo slay -f -9 phoenix-sup phoenix-be phoenix-be-fakefault phoenix-fe >/dev/null 2>&1; sudo rm -f /tmp/fe0.log /tmp/fe1.log /tmp/be0.log /tmp/be1.log; cd /tmp
        sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5
        sudo sh -c './phoenix-sup -- $1 >/tmp/be0.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'; sleep 1.2; true"
}
stat0(){ vm "sudo /tmp/phoenix-stat -u0 -f"; }
KILLBE='sudo kill -9 $(sudo pidin ar | grep -E "^ *[0-9]+ /tmp/phoenix-be(-fakefault)? -u0" | awk "{print \$1}" | head -1)'
KILLFE='sudo kill -9 $(sudo pidin ar | grep -E "^ *[0-9]+ \./phoenix-fe -c -u0" | awk "{print \$1}" | head -1)'

step "A1 bad rates are refused with exit 2 before anything is touched (phoenix-be and ctucan-mono)"
for a in "-b 123457" "-d 400000" "-b 2000000" "-d 100000000" "-b 500000 -d 3000001" "-k 80000000 -b 1000" "-b abc"; do
    R=$(vm "sudo /tmp/phoenix-be -u0 $a; echo rc=\$?" | tail -3 | tr '\n' ' '); echo "phoenix-be $a -> $R"
    chk "phoenix-be $a refused (rc=2)" $(echo "$R" | grep -q 'rc=2' && echo 1 || echo 0)
done
R=$(vm "sudo /tmp/ctucan-mono -u0 -b 123457; echo rc=\$?" | tail -2 | tr '\n' ' '); echo "ctucan-mono -b 123457 -> $R"
chk "ctucan-mono -b 123457 refused (rc=2)" $(echo "$R" | grep -q 'rc=2' && echo 1 || echo 0)

step "A2 default rates 500k/2M at 80 MHz are programmed at the controller reset"
stackup "/tmp/phoenix-be -u0 -c0"
vm "cat /tmp/be0.log"; S=$(stat0); echo "$S"
chk "BTR written = $B500" $([ "$(fld "$S" btr_set)" = "$B500" ] && echo 1 || echo 0)
chk "BTR_FD written = $F500" $([ "$(fld "$S" btr_fd_set)" = "$F500" ] && echo 1 || echo 0)
chk "BE log says the registers could not be verified (QEMU reads them back as 0), timing_ok=2" $([ "$(fld "$S" timing_ok)" = 2 ] && vm 'grep -q "reads back 0" /tmp/be0.log && echo 1' | grep -q 1 && echo 1 || echo 0)
step "A2b QEMU ignores BTR/BTR_FD (raw register check on core 1, which no back end owns here: write, read back)"
vm "sudo /tmp/ctucan-reg -c 1 w 0x04 0x1; sudo /tmp/ctucan-reg -c 1 w 0x04 0x10; sudo /tmp/ctucan-reg -c 1 w 0x24 $B500; sudo /tmp/ctucan-reg -c 1 r 0x24; sudo /tmp/ctucan-reg -c 1 r 0x28" | tail -2
STAT_TIM=$(vm "sudo /tmp/canctl -u0 -i | grep -E 'Bitrate|prescaler|Time segment|Sync jump'" | tr '\n' ';'); echo "GET_INFO: $STAT_TIM"

step "A3 the timing is held, not rewritten, when the back end is killed (no controller reset)"
H0=$(vm "sudo /tmp/phoenix-stat -u0 | head -3"); echo "$H0"
vm "$KILLBE; sleep 1.2; true"; vm "tail -6 /tmp/be0.log"; S2=$(stat0); echo "$S2"
chk "restart recovered without reset (log)" $(vm 'grep -c "recovering without reset" /tmp/be0.log' | grep -qE '^[1-9]' && echo 1 || echo 0)
chk "BTR/BTR_FD words unchanged after the restart" $([ "$(fld "$S2" btr_set)" = "$B500" ] && [ "$(fld "$S2" btr_fd_set)" = "$F500" ] && echo 1 || echo 0)
chk "exactly one controller reset in total (core_resets=1)" $(vm "sudo /tmp/phoenix-stat -u0" | grep -o 'core_resets=[0-9]*' | grep -q '=1$' && echo 1 || echo 0)

step "A4 other rates: 250k/1M"
stackup "/tmp/phoenix-be -u0 -c0 -b 250000 -d 1000000"
S=$(stat0); echo "$S"
chk "250k/1M BTR written = $B250" $([ "$(fld "$S" btr_set)" = "$B250" ] && echo 1 || echo 0)
chk "250k/1M BTR_FD written = $F250" $([ "$(fld "$S" btr_fd_set)" = "$F250" ] && echo 1 || echo 0)
chk "the word differs from 500k/2M" $([ "$B250" != "$B500" ] && echo 1 || echo 0)
step "A5 the same rates with another clock: -k 40000000 -b 500000 gives other words than at 80 MHz"
stackup "/tmp/phoenix-be -u0 -c0 -k 40000000 -b 500000 -d 2000000"
S=$(stat0); W40=$("$ROOT/build/ctu-timing-test" 40000000 500000 2000000); echo "$S"; echo "expected $W40"
chk "40 MHz words match the host calculation and differ from 80 MHz" $([ "$(fld "$S" btr_set)" = "$(echo "$W40" | grep -o 'BTR=0x[0-9a-f]*' | cut -d= -f2)" ] && [ "$(fld "$S" btr_set)" != "$B500" ] && echo 1 || echo 0)

step "B RX timestamp: frames 2 s apart from unit 1 to unit 0"
stackup "/tmp/phoenix-be -u0 -c0"
TS=$(vm 'for i in 1 2 3; do sudo /tmp/canctl -u1 -w 0x130,0,t >/dev/null; sleep 0.1; sudo /tmp/canctl -u0 -n -r | grep timestamp; sleep 2; done')
echo "$TS"
T1=$(echo "$TS" | sed -n 1p | grep -o '0x[0-9A-F]*'); T2=$(echo "$TS" | sed -n 2p | grep -o '0x[0-9A-F]*'); T3=$(echo "$TS" | sed -n 3p | grep -o '0x[0-9A-F]*')
D1=$(( (T2 - T1) & 0xFFFFFFFF )); D2=$(( (T3 - T2) & 0xFFFFFFFF ))
echo "ts: $T1 $T2 $T3  deltas (us): $D1 $D2   (sleep 2.1 s plus three canctl start-ups per step)"
chk "timestamps are non-zero" $([ $((T1)) != 0 ] && [ $((T2)) != 0 ] && echo 1 || echo 0)
chk "deltas are 2.1 s to 3.5 s in microseconds (unit conversion from the 80 MHz time base is right)" $([ $D1 -gt 2100000 ] && [ $D1 -lt 3500000 ] && [ $D2 -gt 2100000 ] && [ $D2 -lt 3500000 ] && echo 1 || echo 0)
chk "GET_FAULT reports ts_hz=80000000" $(stat0 | grep -q 'ts_hz=80000000' && echo 1 || echo 0)

step "C RX filter on unit 0 (frames come from unit 1). SET_MID 0x48C0000 = standard 0x123; SET_MFILTER 0x1FFC0000 = all 11 id bits"
send(){ vm "for p in $1; do sudo /tmp/canctl -u1 -w \$p >/dev/null; done"; }
reads(){ vm "for i in 1 2 3 4 5 6 7 8; do sudo /tmp/canctl -u0 -n -r; done" | grep -E '^   (mid|dat) =|^          ' | tr -s ' ' | tr '\n' ' '; }
vm "sudo /tmp/canctl -u0,rx0 -m 0x48C0000; sudo /tmp/canctl -u0,rx0 -f 0x1FFC0000; sudo /tmp/canctl -u0,rx0 -F; sudo /tmp/canctl -u0,rx0 -M"
send "0x122,0,a1 0x123,0,b1 0x124,0,c1 0x123,0,d1 0x1abcdef,1,e1 0x7ff,0,f1"; sleep 0.3
OUT=$(reads); echo "reads: $OUT"
chk "only the 0x123 frames (b1, d1) are delivered, in order, then nothing" $([ "$(echo "$OUT" | grep -o 'mid = 0x[0-9A-Fa-f]*' | tr '\n' ' ')" = "mid = 0x123 mid = 0x123 " ] && echo "$OUT" | grep -q 'b1' && echo "$OUT" | grep -q 'd1' && ! echo "$OUT" | grep -qE 'a1|c1|e1|f1' && echo 1 || echo 0)
chk "GET_MFILTER returns what was set" $(vm "sudo /tmp/canctl -u0,rx0 -F" | grep -qi '1FFC0000' && echo 1 || echo 0)

step "C2 kill -9 of the back end between filtered and accepted frames: accepted frames come exactly once"
send "0x123,0,g1 0x300,0,h1"; vm "$KILLBE; true"; send "0x123,0,g2 0x300,0,h2 0x123,0,g3"; sleep 1.5
OUT=$(reads); echo "reads: $OUT"
chk "g1 g2 g3 once each in order, no h" $(echo "$OUT" | grep -oE 'g[0-9]' | tr '\n' ' ' | grep -qx 'g1 g2 g3 ' && ! echo "$OUT" | grep -q 'h[12]' && echo 1 || echo 0)

step "C3 kill -9 of the front end: queued frames, the id and the filter survive; the filter keeps applying to frames that arrive while it is down"
send "0x123,0,i1 0x124,0,j1"; sleep 0.3; vm "$KILLFE; sleep 0.2; true"
send "0x123,0,i2 0x125,0,j2 0x123,0,i3"; sleep 0.3
startfe "-u0" 0
chk "GET_MFILTER after the restart still 0x1FFC0000" $(vm "sudo /tmp/canctl -u0,rx0 -F" | grep -qi '1FFC0000' && echo 1 || echo 0)
chk "GET_MID after the restart still 0x48C0000" $(vm "sudo /tmp/canctl -u0,rx0 -M" | grep -qi '48C0000' && echo 1 || echo 0)
OUT=$(reads); echo "reads: $OUT"
chk "i1 i2 i3 once each in order, no j" $(echo "$OUT" | grep -oE 'i[0-9]' | tr '\n' ' ' | grep -qx 'i1 i2 i3 ' && ! echo "$OUT" | grep -q 'j[12]' && echo 1 || echo 0)

step "C4 MFILTER 0 switches filtering off: SET_MID alone changes nothing"
vm "sudo /tmp/canctl -u0,rx0 -f 0"; send "0x122,0,k1 0x123,0,k2 0x7ff,0,k3"; sleep 0.3
OUT=$(reads); echo "reads: $OUT"
chk "all three frames delivered" $(echo "$OUT" | grep -oE 'k[0-9]' | tr '\n' ' ' | grep -qx 'k1 k2 k3 ' && echo 1 || echo 0)

step "D fault confinement with the fake-fault back end (the fault state is a file, ERCRST is logged)"
stackup "/tmp/phoenix-be-fakefault -u0 -c0"
FF(){ vm "echo '$1' > /tmp/ph-fake-fault; sleep 0.25; true"; }
FF "0 0 0 0 0 0"; S=$(stat0); echo "$S"
chk "starts error-active (after the integrating phase)" $([ "$(fld "$S" state)" = error-active ] && echo 1 || echo 0)
E0=$(fld "$S" event_seq)
FF "0 100 0 3 0 1"; S=$(stat0); echo "$S"
chk "error warning limit counted once, REC/TEC and error counters published" $([ "$(fld "$S" err_warning)" = 1 ] && [ "$(fld "$S" rec)" = 100 ] && [ "$(fld "$S" err_norm)" = 3 ] && echo 1 || echo 0)
FF "1 140 0 9 0 1"; S=$(stat0); echo "$S"
chk "error-passive, counted once, event_seq advanced" $([ "$(fld "$S" state)" = error-passive ] && [ "$(fld "$S" err_passive)" = 1 ] && [ "$(fld "$S" event_seq)" -gt "$E0" ] && echo 1 || echo 0)
FF "2 0 256 9 0 1"; S=$(stat0); echo "$S"; sleep 0.3
NERC=$(vm "wc -l < /tmp/ph-fake-fault.ercrst 2>/dev/null || echo 0" | tr -d ' ')
chk "bus-off detected, counted once, one ERCRST requested (and not repeated while it lasts: $NERC)" $([ "$(fld "$S" state)" = bus-off ] && [ "$(fld "$S" bus_off)" = 1 ] && [ "$NERC" = 1 ] && echo 1 || echo 0)
S=$(vm "sudo /tmp/canctl -u0 -s" | grep -E 'Bus off|Error passive|Error warning' | tr -s ' ' | tr '\n' ';'); echo "GET_STATS: $S"
chk "GET_STATS carries the counters (warning 1, passive 1, bus off 1)" $(echo "$S" | grep -q 'Error warning state #: 1' && echo "$S" | grep -q 'Error passive state #: 1' && echo "$S" | grep -q 'Bus off state #: 1' && echo 1 || echo 0)
step "D2 kill -9 of the back end while bus-off: the restart sees bus-off again, repeats ERCRST, does not count a second bus-off"
vm "$KILLBE; sleep 1.2; true"; vm "tail -5 /tmp/be0.log"; S=$(stat0); echo "$S"
NERC=$(vm "wc -l < /tmp/ph-fake-fault.ercrst" | tr -d ' ')
chk "still bus-off, bus_off still 1, ERCRST repeated (now $NERC)" $([ "$(fld "$S" state)" = bus-off ] && [ "$(fld "$S" bus_off)" = 1 ] && [ "$NERC" = 2 ] && echo 1 || echo 0)
step "D3 the controller reintegrates: back to error-active, recovery counted"
FF "0 0 0 9 0 0"; S=$(stat0); echo "$S"
chk "error-active again, bus_off_recovered=1" $([ "$(fld "$S" state)" = error-active ] && [ "$(fld "$S" bus_off_recovered)" = 1 ] && echo 1 || echo 0)
step "D4 data still flows after bus-off recovery"
send "0x123,0,m1"; sleep 0.3; vm "sudo /tmp/canctl -u0,rx0 -f 0"; OUT=$(reads); echo "reads: $OUT"
chk "frame delivered after the recovery" $(echo "$OUT" | grep -q 'm1' && echo 1 || echo 0)
vm "sudo slay -f -9 phoenix-sup phoenix-be phoenix-be-fakefault phoenix-fe >/dev/null 2>&1; true"
step "RESULT driver-gaps: $NCHK checks, $FAIL failed"
exit $((FAIL>0))
