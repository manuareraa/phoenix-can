#!/usr/bin/env bash
# Instruction-boundary kill sweep (docs/STEPKILL.md). tools/phoenix-step parks phoenix-be at the entry
# of a path (one RX frame, one TX frame, or the recovery that follows a first kill), single-steps it N
# instructions through /proc/<pid>/as, SIGKILLs it there, starts a fresh back end and checks that the
# frame arrived exactly once. N runs 0..K: every instruction boundary of the path in Phoenix's own code
# (a call into libc is stepped over as one unit). Each kill's PC is symbolised into a per-PC map.
# Usage (on the Linux build host, VM_IP set):
#   [SCENS="rx tx rxrec txrec"] [RXREC_M="pop mid commit"] [TXREC_M="journal wire done"] [STRIDE=1]
#   [MUTANT=1] scripts/stepkill.sh
#   MUTANT=1: the same sweep against a back end built with recovery compiled out
#   (-DPH_MUTANT_NO_RECOVERY, default SCENS="rx tx"): it is expected to FAIL at many boundaries.
# Log: docs/results/stepkill[-mutant]-<time>.log (every step, the per-PC map, the verdict). x86_64 only.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/docs/results"
TAG=""; [ "${MUTANT:-0}" = 1 ] && TAG="-mutant"
LOG="$ROOT/docs/results/stepkill$TAG-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
[ "$ARCH" = x86_64 ] || { echo "FAIL: stepkill.sh supports ARCH=x86_64 only"; exit 1; }
STRIDE="${STRIDE:-1}"
if [ "${MUTANT:-0}" = 1 ]; then SCENS="${SCENS:-rx tx}"; else SCENS="${SCENS:-rx tx rxrec txrec}"; fi
RXREC_M="${RXREC_M:-pop mid commit}"; TXREC_M="${TXREC_M:-journal wire done}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: $VM_IP  scenarios: $SCENS  stride: $STRIDE  mutant: ${MUTANT:-0}"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null && make -C "$ROOT" build/x86_64/phoenix-step >/dev/null || exit 1
BE="$ROOT/build/x86_64/phoenix-be"
if [ "${MUTANT:-0}" = 1 ]; then
    step "MUTANT build: recovery compiled out (this sweep is expected to FAIL)"
    make -C "$ROOT" OUT=build/mutant EXTRA=-DPH_MUTANT_NO_RECOVERY build/mutant/phoenix-be >/dev/null || exit 1
    BE="$ROOT/build/mutant/phoenix-be"
fi
TB="$QNX_HOST/usr/bin/x86_64-pc-nto-qnx8.0.0"
off(){ "$TB-nm" "$BE" | awk -v s="$1" '$3==s{print "0x"$1}'; }
RXD=$(off rx_drain); TXO=$(off tx_one); RXR=$(off rx_recover); TXR=$(off tx_recover)
step "offsets in $(basename "$BE"): rx_drain $RXD tx_one $TXO rx_recover ${RXR:-none} tx_recover ${TXR:-none}"
[ -n "$RXD" ] && [ -n "$TXO" ] || { echo "FAIL: path entry symbols not found"; exit 1; }
"$TB-objdump" -d --no-show-raw-insn "$BE" > "$ROOT/build/stepkill-be.dis"

stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-step phoenix-harness phoenix-sup phoenix-be phoenix-be-step phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1
scp -q -o BatchMode=yes "$ROOT/build/x86_64/phoenix-fe" "$ROOT/build/x86_64/phoenix-step" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
scp -q -o BatchMode=yes "$BE" "$V:/tmp/stage/phoenix-be-step" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do sudo mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }
vm "cd /tmp && sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'"; sleep 1

# one run of phoenix-step: "<name> <args>"; STEP/SUMMARY lines go to the log, TRACE lines (the path's
# PCs, from a -t run) to build/stepkill-<name>.pcs for the coverage check
runs=()
for s in $SCENS; do
    case $s in
        rx) runs+=("rx|-s rx -b $RXD");;
        tx) runs+=("tx|-s tx -b $TXO");;
        rxrec) [ -n "$RXR" ] || { echo "FAIL: no rx_recover in this build"; exit 1; }
               for m in $RXREC_M; do runs+=("rxrec-$m|-s rxrec -b $RXD -B $RXR -M $m"); done;;
        txrec) [ -n "$TXR" ] || { echo "FAIL: no tx_recover in this build"; exit 1; }
               for m in $TXREC_M; do runs+=("txrec-$m|-s txrec -b $TXO -B $TXR -M $m"); done;;
        *) echo "FAIL: unknown scenario $s"; exit 1;;
    esac
done
for r in "${runs[@]}"; do
    name="${r%%|*}"; args="${r#*|}"
    step "path trace $name: phoenix-step $args -t"
    vm "cd /tmp && sudo ./phoenix-step $args -e /tmp/phoenix-be-step -t" > "$ROOT/build/stepkill-$name.trace" 2>&1
    grep -v '^TRACE' "$ROOT/build/stepkill-$name.trace" | sed "s/^/TRACE-RUN $name: /"
    grep '^TRACE ' "$ROOT/build/stepkill-$name.trace" | grep -o 'ip=exe+0x[0-9a-f]*' | sort -u > "$ROOT/build/stepkill-$name.pcs"
    step "sweep $name: phoenix-step $args -S $STRIDE"
    vm "cd /tmp && sudo ./phoenix-step $args -e /tmp/phoenix-be-step -S $STRIDE" | sed "s/^STEP /STEP $name /;s/^SUMMARY /SUMMARY $name /;s/^K /K $name /"
done
stop_all

step "per-PC outcome map (PC in phoenix-be, function, source line: kills ok fail)"
for r in "${runs[@]}"; do
    name="${r%%|*}"
    grep "^STEP $name " "$LOG" | grep -v " n=1000000 " | grep "ip=exe" | sed -E 's/.* ip=exe\+(0x[0-9a-f]+) .* verdict=([A-Z]+).*/\1 \2/' | sort > "$ROOT/build/stepkill-$name.out"
    cut -d' ' -f1 "$ROOT/build/stepkill-$name.out" | sort -u > "$ROOT/build/stepkill-$name.killed"
    "$TB-addr2line" -f -e "$BE" $(cat "$ROOT/build/stepkill-$name.killed") 2>/dev/null | paste - - > "$ROOT/build/stepkill-$name.sym"
    paste -d' ' "$ROOT/build/stepkill-$name.killed" "$ROOT/build/stepkill-$name.sym" | while read -r pc fn src; do
        ok=$(grep -c "^$pc OK" "$ROOT/build/stepkill-$name.out"); bad=$(grep -c "^$pc FAIL" "$ROOT/build/stepkill-$name.out")
        echo "PCMAP $name $pc $fn ${src##*/}: kills $((ok + bad)) ok $ok fail $bad"
    done
    tpcs=$(wc -l < "$ROOT/build/stepkill-$name.pcs")
    missing=$(sed 's/ip=exe+//' "$ROOT/build/stepkill-$name.pcs" | sort | comm -23 - "$ROOT/build/stepkill-$name.killed" | tr '\n' ' ')
    echo "COVERAGE $name: $(wc -l < "$ROOT/build/stepkill-$name.killed") distinct PCs killed at; the traced path has $tpcs; on the path but never killed at: ${missing:-none}"
    # Same execution? The trace's PC after k steps against the PC the sweep killed at after n = k steps.
    # All equal (and K the same) means the sweep killed at every instruction boundary of the traced path.
    tk=$(grep -c '^TRACE ' "$ROOT/build/stepkill-$name.trace")
    awk -v name="$name" -v tk="$tk" '
        NR == FNR { if ($1 == "TRACE") { sub(/^k=/, "", $2); sub(/^ip=/, "", $3); t[$2] = $3 } next }
        { n = ""; ip = ""
          for (i = 1; i <= NF; i++) { if ($i ~ /^n=/) n = substr($i, 3); if ($i ~ /^ip=/) ip = substr($i, 4) }
          if (n == "" || n == 1000000 || !(n in t)) next
          m++; if (t[n] != ip) { d++; if (d <= 5) ex = ex " n=" n ":" t[n] "/" ip } }
        END { printf "PATH-MATCH %s: %d of %d traced steps killed at, %d at a different PC than traced%s\n", name, m, tk, d + 0, d ? " (first:" ex ")" : "" }
    ' "$ROOT/build/stepkill-$name.trace" <(grep "^STEP $name " "$LOG")
    # Same path in every trial? Trial n+1's hash of its first n steps must equal trial n's hash of all n.
    grep "^STEP $name " "$LOG" | grep -v " n=1000000 " | awk -v name="$name" '
        { n = ""; p = ""; q = ""
          for (i = 1; i <= NF; i++) { if ($i ~ /^n=/) n = substr($i, 3); if ($i ~ /^path=/) p = substr($i, 6); if ($i ~ /^prev=/) q = substr($i, 6) }
          if (n == "" || p == "") next
          h[n] = p; v[n] = q; c++ }
        END { for (n in h) if ((n - 1) in h) { m++; if (v[n] != h[n - 1]) { d++; if (d <= 5) ex = ex " n=" n } }
              printf "PATH-CHAIN %s: %d consecutive trial pairs checked, %d where trial n+1 did not first walk trial n%cs path%s\n", name, m + 0, d + 0, 39, d ? " (first:" ex ")" : "" }'
done

step "summary"; grep -E '^(SUMMARY|COVERAGE|PATH-MATCH|PATH-CHAIN|K) ' "$LOG" | grep -v '^SUMMARY .* trace '
# Verdict: every sweep 0 fail, its measuring run OK, 0 post-kill drift, 0 late duplicates, 0 corrupt
# frames, and at least one kill; every traced PC on the path was killed at (stride 1 only).
NS=$(grep -E '^SUMMARY [a-z-]+ scen=' "$LOG" | sort -u | wc -l)
BAD=$(grep -E '^SUMMARY [a-z-]+ scen=' "$LOG" | sort -u | grep -cvE ' fail=0 measuring_fail=0 drift=0 .* late_dups=0 corrupt=0 ')
NOK=$(grep -E '^SUMMARY [a-z-]+ scen=' "$LOG" | sort -u | grep -c ' kills=0 ')
FAILS=$(grep -cE '^STEP .* verdict=FAIL' "$LOG"); KILLS=$(grep -E "^STEP [a-z-]+ " "$LOG" | grep -cv " n=1000000 ")
UNCOV=$(grep -E '^PATH-CHAIN ' "$LOG" | sort -u | grep -cv ' checked, 0 where ')
if [ "${MUTANT:-0}" = 1 ]; then
    step "RESULT stepkill (mutant): $FAILS of $KILLS kill(s) lost or duplicated the frame (expected: many)"; exit $((FAILS == 0))
fi
step "RESULT stepkill: $NS sweep(s), $KILLS kill(s), $FAILS failed, $BAD sweep(s) not clean, $UNCOV sweep(s) whose trials did not all walk one path (PATH-CHAIN); PATH-MATCH compares a separate fresh-state trace, info only"
[ "$NS" -gt 0 ] && [ "$BAD" -eq 0 ] && [ "$NOK" -eq 0 ] && [ "$FAILS" -eq 0 ] && { [ "$STRIDE" != 1 ] || [ "$UNCOV" -eq 0 ]; }
