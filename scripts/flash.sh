#!/usr/bin/env bash
# Diagnostic flash session across driver crashes: a 1 MiB image over UDS (0x10/0x34/0x36/0x37) on
# ISO-TP (ISO 15765-2) over CAN FD, while unit 0's driver is killed with kill -9 again and again.
#   [KILLS=10] [EVERY_MS=3000] [FIRST_MS=2000] [SIZE=1048576] [MODES="phoenix mono mono-retry"]
#   [VM_IP=...] scripts/flash.sh
# Both ends are tools/phx-isotp (clean-room ISO-TP + minimal UDS, written from public descriptions):
#   unit 1 = the ECU simulator, on a Phoenix stack (phoenix-sup) on CTU core 1; never killed.
#   unit 0 = the tester, on the driver under test (CTU core 0, same QEMU CAN bus):
#     phoenix     phoenix-fe + phoenix-be under QPLMS (config/phoenix.plms). The back end is
#                 killed KILLS times; the middle "kill" is a live update to a v2 build instead.
#     mono        the one-process baseline ctucan-mono under QPLMS (config/mono.plms), killed KILLS
#                 times. The tester reopens the device and resends after an error, but a lost frame
#                 is lost: ISO-TP then sees a gap or a timeout and the session aborts.
#     mono-retry  the same baseline, but the tester may resend a failed 0x36 block up to 5 times
#                 (-R 5): the fairest version of the baseline. Reported with its retries and time.
# Pass = the Phoenix session completes and the ECU's SHA-256 of what it received equals the image's
# (checked three ways: host sha256sum, tester, ECU). The mono runs are expected to fail; their
# result is reported as measured. Raw output goes to docs/results/flash-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/docs/results"
TS="$(date +%Y%m%d-%H%M%S)"
LOG="$ROOT/docs/results/flash-$TS.log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP=plms
KILLS="${KILLS:-10}"; EVERY_MS="${EVERY_MS:-3000}"; FIRST_MS="${FIRST_MS:-2000}"
SIZE="${SIZE:-1048576}"; MODES="${MODES:-phoenix mono mono-retry}"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  target $V  kills=$KILLS every=${EVERY_MS}ms first=${FIRST_MS}ms size=$SIZE modes: $MODES"

step "build with qcc (QNX SDP 8.0): v1 and the v2 back end used for the live update"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
make -C "$ROOT" OUT=build/v2 EXTRA=-DPH_BE_SW_VERSION=2 build/v2/phoenix-be >/dev/null || { echo "FAIL: build v2"; exit 1; }
B="$ROOT/build/$ARCH"
cp "$B/phoenix-be" "$B/phoenix-be.v1"; cp "$ROOT/build/v2/phoenix-be" "$ROOT/build/v2/phoenix-be.v2"

step "make a $SIZE-byte random image"
IMG="$ROOT/logs/flash-img-$TS.bin"; mkdir -p "$ROOT/logs"
head -c "$SIZE" /dev/urandom > "$IMG"
HOST_SHA="$(sha256sum "$IMG" | cut -d' ' -f1)"; echo "host sha256 $HOST_SHA"

step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$B"/{phoenix-fe,phoenix-be.v1,phoenix-sup,ctucan-mono,phx-isotp} "$ROOT/build/v2/phoenix-be.v2" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
scp -q -o BatchMode=yes "$IMG" "$V:/tmp/stage/flash.bin" || { echo "FAIL: copy image"; exit 1; }
. "$ROOT/scripts/sup-lib.sh"
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"

stop_all(){ vm "cd /tmp; sudo slay -f -9 plms phoenix-sup phoenix-be phoenix-fe ctucan-mono phx-isotp >/dev/null 2>&1; sleep 0.5; true"; }
BE0='sudo pidin ar | grep -E "^ *[0-9]+ +/tmp/phoenix-be -u0" | awk "{print \$1}" | head -1'
MONO='sudo pidin ar | grep -E "^ *[0-9]+ +/tmp/ctucan-mono -u0" | awk "{print \$1}" | head -1'

# run_one <mode>: one full flash session; prints the tester and ECU results and the fault log.
run_one(){
    local mode="$1" pidq tflags="" upd_at=0
    step "[$mode] fresh start"
    stop_all
    vm "cd /tmp; sudo rm -f /tmp/be0.log /tmp/be1.log /tmp/drv.log /tmp/ecu.log /tmp/kill.log /tmp/plms.log /tmp/phoenix-be /tmp/stage/pbe.new; sudo cp /tmp/phoenix-be.v1 /tmp/phoenix-be"
    vm "cd /tmp; sudo sh -c './phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 & ./phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'"
    case "$mode" in
        phoenix) pidq="$BE0"; upd_at=$(( (KILLS + 1) / 2 ))
                 vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 &'"
                 vm "cd /tmp; sudo sh -c './plms -v -m 10 -s be /tmp/phoenix.plms >/tmp/plms.log 2>&1 &'" ;;
        mono|mono-retry) pidq="$MONO"
                 vm "cd /tmp; sudo sh -c './plms -v -m 10 -s mono /tmp/mono.plms >/tmp/plms.log 2>&1 &'"
                 [ "$mode" = mono-retry ] && tflags="-R 5" ;;
    esac
    sleep 2
    vm "ls /dev/can0 /dev/can1 >/dev/null && echo 'devices up: /dev/can0 /dev/can1'; echo \"unit 0 driver pid: \$($pidq)\""
    step "[$mode] ECU simulator on unit 1 (0x7E0 -> 0x7E8), then the fault injector, then the tester on unit 0"
    vm "cd /tmp; sudo sh -c './phx-isotp ecu -u1 -n1 -I 900 >/tmp/ecu.log 2>&1 &'"
    sleep 0.5
    # Fault injector: after FIRST_MS, every EVERY_MS kill -9 the unit-0 driver (the upd_at-th fault in
    # the phoenix run is a live update to v2: check, install, kill the old back end), KILLS faults in all.
    local first_s every_s
    first_s=$(awk "BEGIN{print $FIRST_MS/1000}"); every_s=$(awk "BEGIN{print $EVERY_MS/1000}")
    vm "cd /tmp; cat > /tmp/inject.sh <<'EOF'
sleep $first_s
i=1
while [ \$i -le $KILLS ]; do
  p=\$($pidq)
  if [ $upd_at -ne 0 ] && [ \$i -eq $upd_at ]; then
    if sudo /tmp/phoenix-be.v2 -C -u0 >/dev/null 2>&1; then
      if sudo cp /tmp/phoenix-be.v2 /tmp/stage/pbe.new && sudo mv -f /tmp/stage/pbe.new /tmp/phoenix-be; then
        echo \"fault \$i: LIVE UPDATE v1->v2, kill -9 old back end pid \$p\"
      else echo \"fault \$i: live update INSTALL FAILED (cp/mv), kill -9 old back end pid \$p\"; fi
    else echo \"fault \$i: live update REFUSED by -C check\"; fi
  else echo \"fault \$i: kill -9 pid \$p\"; fi
  [ -n \"\$p\" ] && sudo kill -9 \$p
  i=\$((i+1)); sleep $every_s
done
echo \"injector done\"
EOF
sh /tmp/inject.sh >/tmp/kill.log 2>&1 &
echo \$! >/tmp/inject.pid; echo injector started"
    local t0=$SECONDS
    vm "cd /tmp; sudo ./phx-isotp tester -u0 -f /tmp/flash.bin $tflags 2>&1" | tee "/tmp/flash-tester-$$.txt"
    local dt=$((SECONDS - t0))
    vm "kill -9 \$(cat /tmp/inject.pid) 2>/dev/null; true"   # stop the injector if the session ended first
    sleep 1
    step "[$mode] ECU simulator output"
    vm "sleep 2; cat /tmp/ecu.log | tail -25"
    step "[$mode] faults injected"
    vm "cat /tmp/kill.log"
    step "[$mode] unit 0 driver log (tail)"
    if [ "$mode" = phoenix ]; then vm "tail -15 /tmp/be0.log; echo; echo -n 'back end starts: '; grep -c 'serving' /tmp/be0.log; echo -n 'software v2 starts: '; grep -c 'serving, software v2' /tmp/be0.log"
    else vm "tail -15 /tmp/drv.log"; fi
    local tres ecures
    tres="$(grep -E '^RESULT flash:' "/tmp/flash-tester-$$.txt" | tail -1)"
    ecures="$(vm "grep -E 'ECU RESULT' /tmp/ecu.log | tail -1")"
    local nk; nk="$(vm "grep -c 'fault [0-9]' /tmp/kill.log" | tr -d ' \r')"
    local nv2=0 nupd=0
    if [ "$mode" = phoenix ]; then
        nv2="$(vm "grep -c 'serving, software v2' /tmp/be0.log" | tr -d ' \r')"
        nupd="$(vm "grep -c 'LIVE UPDATE v1->v2' /tmp/kill.log" | tr -d ' \r')"
        SUMMARY="$SUMMARY
[$mode] live updates installed: ${nupd:-0}; software v2 back-end starts: ${nv2:-0}"
    fi
    SUMMARY="$SUMMARY
[$mode] faults injected during the session: ${nk:-0}; wall ${dt}s
    tester: ${tres:-no RESULT line}
    ecu:    ${ecures:-no ECU RESULT line: the ECU was still waiting for the rest of the download when stopped}"
    eval "TRES_${mode//-/_}=\"\$tres\"; ECU_${mode//-/_}=\"\$ecures\"; NK_${mode//-/_}=\"\${nk:-0}\"; NV2_${mode//-/_}=\"\${nv2:-0}\"; NUPD_${mode//-/_}=\"\${nupd:-0}\""
    rm -f "/tmp/flash-tester-$$.txt"
    stop_all
}

SUMMARY=""
for m in $MODES; do run_one "$m"; done

step "summary (image sha256 $HOST_SHA)"
echo "$SUMMARY"
RC=0
if [[ " $MODES " == *" phoenix "* ]]; then
    UPD_OK=1
    if [ "$KILLS" -ge 1 ] && { [ "${NUPD_phoenix:-0}" -lt 1 ] || [ "${NV2_phoenix:-0}" -lt 1 ]; }; then UPD_OK=0; fi
    if [ "$UPD_OK" -eq 0 ]; then echo "RESULT FAIL: the live-update fault did not take effect (updates installed ${NUPD_phoenix:-0}, software v2 starts ${NV2_phoenix:-0})"; RC=1
    elif [[ "${TRES_phoenix:-}" == *"PASS"* && "${TRES_phoenix:-}" == *"$HOST_SHA"* && "${ECU_phoenix:-}" == *"complete"* && "${ECU_phoenix:-}" == *"$HOST_SHA"* && ( "$KILLS" -eq 0 || "${NK_phoenix:-0}" -ge 1 ) ]]; then
        if [ "$KILLS" -eq 0 ]; then echo "RESULT PASS (reference, no faults injected): Phoenix flash session completed; ECU SHA-256 = image SHA-256"
        else echo "RESULT PASS: Phoenix flash session completed across ${NK_phoenix} back-end faults (incl. 1 live update; software v2 served ${NV2_phoenix} back-end starts); ECU SHA-256 = image SHA-256"; fi
    elif [[ "$KILLS" -ne 0 && "${NK_phoenix:-0}" -lt 1 ]]; then echo "RESULT FAIL: no fault landed during the Phoenix session, so it proves nothing"; RC=1
    else echo "RESULT FAIL: Phoenix flash session did not complete with a matching SHA-256"; RC=1; fi
fi
for m in mono mono-retry; do
    [[ " $MODES " == *" $m "* ]] || continue
    v="TRES_${m//-/_}"; t="${!v:-}"
    if [[ "$t" == *"PASS"* ]]; then echo "baseline $m: completed (see retries/time above)"
    else echo "baseline $m: session aborted, as expected for a driver that loses frames on restart"; fi
done
rm -f "$IMG"
step "done (log $LOG)"
exit $RC
