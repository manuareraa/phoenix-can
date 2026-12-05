#!/usr/bin/env bash
# SJA1000 back end (second controller, QEMU kvaser_pci) under the same front end, clients and harness
# as the CTU CAN FD back end. The harness peer is CTU core 1 on the same QEMU CAN bus (classic frames).
# Usage (on the Linux build host, with VM_IP set): [RATE=100] [N=2000] scripts/sja1000.sh
# Cases, each one harness run (lost / duplicated / corrupt counted per frame, both directions):
#   baseline         no kills
#   cp:<point>       the back end SIGKILLs itself at that point every 97 frames (PHOENIX_CRASH)
#   window-irqoff    test build: each 2-instruction section widened to 2 ms, random kills from the
#                    harness; the section runs with InterruptDisable() as in the real build
#   window-noirq     NEGATIVE CONTROL: the same, without InterruptDisable()      (expected: loss/dup)
#   split            NEGATIVE CONTROL: crash point between "consume/send" and "commit" (expected: loss/dup)
# Verdict: baseline, cp:* and window-irqoff must show 0 lost / 0 dup / 0 corrupt with restarts > 0
# (baseline: none); the two controls must show loss or duplicates (else the test proves nothing).
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/sja1000-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
RATE="${RATE:-100}"; N="${N:-2000}"
BASE="-n $N -r $RATE -k 0"
KILLS="-k 30 -K 400 -W 1000"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  rate $RATE/s, $N frames each way"
step "build (default + 3 test builds)"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || exit 1
make -C "$ROOT" >/dev/null || exit 1
make -C "$ROOT" OUT=build/sja-split EXTRA=-DPH_SJA_SPLIT build/sja-split/phoenix-be-sja >/dev/null || exit 1
make -C "$ROOT" OUT=build/sja-win EXTRA=-DPH_SJA_WINDOW_US=2000 build/sja-win/phoenix-be-sja >/dev/null || exit 1
make -C "$ROOT" OUT=build/sja-win-noirq EXTRA="-DPH_SJA_WINDOW_US=2000 -DPH_SJA_NO_IRQOFF" build/sja-win-noirq/phoenix-be-sja >/dev/null || exit 1
stop_all(){ vm "cd /tmp; sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-be-sja phoenix-be-sja-split phoenix-be-sja-win phoenix-be-sja-win-noirq phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1
B="$ROOT/build"
scp -q -o BatchMode=yes "$B"/x86_64/{phoenix-fe,phoenix-sup,phoenix-harness,phoenix-be-sja} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
for v in split win win-noirq; do scp -q -o BatchMode=yes "$B/sja-$v/phoenix-be-sja" "$V:/tmp/stage/phoenix-be-sja-$v" || { echo "FAIL: copy $v"; exit 1; }; done
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

# run_case <name> <binary on the VM> <PHOENIX_CRASH or -> <extra harness args>
run_case(){
    local name="$1" be="$2" crash="$3" extra="$4" env=""
    [ "$crash" != - ] && env="PHOENIX_CRASH=$crash "
    step "case $name: $be ${env:+($env)}harness $BASE $extra"
    stop_all
    vm "cd /tmp && sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; sudo sh -c '${env}./phoenix-sup -- $be -u0 >/tmp/drv.log 2>&1 &'"; sleep 1.5
    vm "cd /tmp && sudo ./phoenix-harness -m phoenix $BASE $extra" | sed "s/^RESULT /RESULT case=$name /;s/^backend: /BACKEND case=$name /"
    step "back-end log for $name:"
    vm "grep -c 'died' /tmp/drv.log | sed 's/^/deaths seen by phoenix-sup: /'; grep -Ev 'phoenix-sup|TEST crash' /tmp/drv.log | sed 's/^phoenix-be-sja.[0-9]*. gen [0-9]*: //; s/[0-9][0-9.]*/N/g' | sort | uniq -c | sort -rn | head -8"
}
run_case baseline /tmp/phoenix-be-sja - ""
for pn in rx_before_commit:97 rx_after_commit:97 tx_after_fill:97 tx_after_send:97 tx_after_done:97; do
    run_case "cp:${pn%%:*}" /tmp/phoenix-be-sja "$pn" ""
done
run_case window-irqoff /tmp/phoenix-be-sja-win - "$KILLS"
run_case window-noirq  /tmp/phoenix-be-sja-win-noirq - "$KILLS"
run_case split         /tmp/phoenix-be-sja-split in_section:97 ""
stop_all

step "summary"; grep -E '^RESULT case=|^BACKEND case=' "$LOG" | sort -u
clean(){ grep -E "^RESULT case=$1 " "$LOG" | grep -cE ' lost=0 duplicated=0 corrupt=0 .* unknown=0( |$)'; }
lines(){ grep -cE "^RESULT case=$1 " "$LOG"; }
killed(){ grep -E "^BACKEND case=$1 " "$LOG" | sort -u | grep -cv ' restarts during run 0,'; }
FAIL=0
for c in baseline cp:rx_before_commit cp:rx_after_commit cp:tx_after_fill cp:tx_after_send cp:tx_after_done window-irqoff; do
    L=$(lines "$c"); C=$(clean "$c"); K=$(killed "$c")
    if [ "$L" -eq 0 ] || [ "$C" -ne "$L" ]; then
        # still a FAIL; the overrun count (from the chip) tells a stalled back end (frames lost in the
        # 64-byte FIFO before any driver saw them) from a kill inside a section (see the ACTGAP lines)
        O=$(grep -E "^BACKEND case=$c " "$LOG" | sort -u | sed -n 's/.* overruns \([0-9]*\),.*/\1/p' | head -1)
        echo "VERDICT $c: FAIL ($C of $L result lines clean; chip-counted RX FIFO overruns: ${O:-?})"; FAIL=1
    elif [ "$c" != baseline ] && [ "$K" -eq 0 ]; then echo "VERDICT $c: FAIL (no restart happened: the test killed nothing)"; FAIL=1
    else echo "VERDICT $c: PASS ($C of $L result lines clean, restarts: $([ "$K" -gt 0 ] && echo yes || echo none))"; fi
done
for c in window-noirq split; do
    L=$(lines "$c"); C=$(clean "$c"); K=$(killed "$c")
    # a control only counts if its back end really ran and was killed (else "loss" just means no driver)
    if [ "$K" -eq 0 ]; then echo "VERDICT $c (control): INVALID (the back end never ran or was never killed)"; FAIL=1
    elif [ "$L" -gt 0 ] && [ "$C" -lt "$L" ]; then echo "VERDICT $c (control): PASS (loss/dup seen, as expected without the protection)"
    else echo "VERDICT $c (control): INCONCLUSIVE (no loss/dup: the control did not hit the window)"; FAIL=1; fi
done
step "RESULT sja1000: $([ $FAIL = 0 ] && echo PASS || echo FAIL)"
exit $FAIL
