#!/usr/bin/env bash
# scripts/tla.sh: model-check Phoenix CAN's recovery with TLC (bounded sizes), plus the controls
# and the AI mutants that the checker must reject. One command, a few minutes. See docs/FORMAL.md.
#
# Needs: Java 11+ and tla2tools.jar (TLA+ tools v1.7.4). Get the jar from the official release:
#   https://github.com/tlaplus/tlaplus/releases/tag/v1.7.4   (asset: tla2tools.jar)
# Put it at ./formal/tla2tools.jar, or point TLA2TOOLS at it:
#   TLA2TOOLS=/path/to/tla2tools.jar scripts/tla.sh
#
# Usage: scripts/tla.sh            run everything
#        scripts/tla.sh main M03   run only models whose name contains one of the words
#
# Each model is formal/<name>.cfg against formal/PhoenixCAN.tla.
#   main*     must finish with no violation                  -> PASS (with the state count)
#   control*  must be rejected with the expected invariant   -> PASS; passing cleanly is a FAIL
#   mutant*   must be rejected (any invariant)               -> PASS; passing cleanly is a FAIL
#   finding*  reproduces a problem found in the old code (OLD_FLUSH = TRUE) -> PASS when it shows up
#   fixed*    the same models against the fixed code         -> PASS when there is no violation
#   overcount* shows the fixed count can be high (expected violation of the exact count)
# Exit code is non-zero if anything FAILs. Everything is logged to logs/tla-<time>.log.
set -u
cd "$(dirname "$0")/.." || exit 2
ROOT=$(pwd)
JAR=${TLA2TOOLS:-./formal/tla2tools.jar}
STAMP=$(date +%Y%m%d-%H%M%S)
mkdir -p logs
LOG="logs/tla-$STAMP.log"
META=$(mktemp -d "${TMPDIR:-/tmp}/phoenix-tla.XXXXXX")
trap 'rm -rf "$META"' EXIT

log() { echo "$*" | tee -a "$LOG"; }

# name|expected result: "none" = must pass, "any" = any violation, else comma-separated invariants
# that count as the right catch
MODELS="
main|none
main_rx|none
main_tx|none
main_arm|none
main_arm_quiet|none
main_liveness|none
control_liveness_M02|EventuallyAllDone
control_naive_tx|TxExactlyOnce
control_arm_read|RxExactlyOnce,RxComplete
control_arm_wrong_build|RxNoDupNoGarbage,RxCountedLoss
finding_arm_flush_race|RxNoSilentLoss
finding_arm_two_kills|RxNoSilentLoss
fixed_arm_flush_race|none
fixed_arm_two_kills|none
fixed_arm_kills|none
overcount_arm|RxCountedLoss
mutant_M01|any
mutant_M02|any
mutant_M03|any
mutant_M04|any
mutant_M05|any
mutant_M06|any
mutant_M07|any
mutant_M08|any
mutant_M09|any
mutant_M11|any
mutant_M12|any
mutant_M13|any
mutant_M23|any
mutant_M25|any
mutant_M26|any
mutant_M27|any
mutant_M30|any
mutant_M31|RxNoSilentLoss
mutant_M32|RxOvercountExplained
mutant_M33|RxNoSilentLoss
"

log "== Phoenix CAN TLA+ check, $STAMP"
log "jar: $JAR"
if [ ! -f "$JAR" ]; then
  log "ERROR: tla2tools.jar not found. Download v1.7.4 (see the header of this script) or set TLA2TOOLS."
  exit 2
fi
log "java: $(java -version 2>&1 | head -1)"
log "spec: formal/PhoenixCAN.tla  sha256 $(sha256sum formal/PhoenixCAN.tla | cut -c1-16)"
# Keep memory bounded: 2 GB cgroup cap when systemd-run is available, 1.5 GB Java heap, 2 workers.
if command -v systemd-run >/dev/null 2>&1 && systemd-run --user --scope -q true >/dev/null 2>&1; then
  CAP=(systemd-run --user --scope -q -p MemoryMax=2G)
  log "memory cap: systemd-run MemoryMax=2G"
else
  CAP=()
  log "memory cap: none (systemd-run not available); Java heap still capped at 1500m"
fi
log ""

fails=0; t_all=$(date +%s)
for line in $MODELS; do
  name=${line%%|*}; expect=${line#*|}
  [ -f "formal/$name.cfg" ] || { log "FAIL  $name: formal/$name.cfg missing"; fails=$((fails+1)); continue; }
  if [ $# -gt 0 ]; then
    hit=0; for w in "$@"; do case "$name" in *"$w"*) hit=1;; esac; done
    [ $hit = 1 ] || continue
  fi
  log "---- $name (expect: $expect)"
  log "$(grep '^\\\*' "formal/$name.cfg" | head -1)"
  log "constants: $(sed -n '/^CONSTANTS/,/^INVARIANTS/p' "formal/$name.cfg" | grep '=' | tr -s ' ' | tr '\n' ' ')"
  log "$(grep -E '^(SPECIFICATION|INVARIANTS|PROPERTY)' "formal/$name.cfg" | tr '\n' ' ')"
  out="$META/$name.out"; t0=$(date +%s)
  ( cd formal && ${CAP[@]+"${CAP[@]}"} java -Xmx1500m -XX:+UseParallelGC -cp "$( cd "$ROOT" && realpath "$JAR")" tlc2.TLC \
      -workers 2 -deadlock -cleanup -metadir "$META/meta-$name" -config "$name.cfg" PhoenixCAN.tla ) > "$out" 2>&1
  rc=$?; secs=$(( $(date +%s) - t0 ))
  cat "$out" >> "$LOG"
  states=$(grep -E 'states generated' "$out" | tail -1 | sed -E 's/^([0-9,]+) states generated, ([0-9,]+) distinct.*/\1 generated, \2 distinct/')
  depth=$(grep -oE 'depth of the complete state graph search is [0-9]+' "$out" | grep -oE '[0-9]+$')
  viol=$(grep -oE 'Invariant [A-Za-z0-9_]+ is violated' "$out" | head -1 | awk '{print $2}')
  if [ -z "$viol" ] && grep -q 'Temporal properties were violated' "$out"; then
    viol=$(grep -m1 '^PROPERTY' "formal/$name.cfg" | awk '{print $2}'); fi
  tlen=$(grep -cE '^State [0-9]+:' "$out")
  if grep -q 'Model checking completed. No error has been found' "$out"; then res=clean
  elif [ -n "$viol" ]; then res=violated
  else res=error; fi

  verdict=FAIL
  if [ "$expect" = none ]; then
    [ $res = clean ] && verdict=PASS
    msg="no violation; states: $states; depth ${depth:-?}"
  else
    if [ $res = violated ]; then
      if [ "$expect" = any ]; then verdict=PASS
      else for e in ${expect//,/ }; do [ "$e" = "$viol" ] && verdict=PASS; done; fi
      msg="violated $viol (trace $tlen states); states: $states"
    elif [ $res = clean ]; then msg="UNEXPECTEDLY PASSED (no violation); states: $states"
    else msg="TLC error (exit $rc), see log"; fi
  fi
  if [ $res = clean ] && [ "$expect" != none ]; then verdict=FAIL; fi
  if [ $res = error ]; then verdict=FAIL; msg="TLC error (exit $rc): $(grep -m1 -iE 'error|exception' "$out")"; fi
  if [ $res = violated ] && [ -n "$viol" ]; then
    log "trace: $(grep -E '^State [0-9]+:' "$out" | sed -E 's/^State [0-9]+: <([A-Za-z0-9_]+).*/\1/;s/^State 1: .*/Init/' | tr '\n' ' ')"
  fi
  log "$verdict  $name: $msg; ${secs}s"
  [ $verdict = PASS ] || fails=$((fails+1))
  log ""
done
log "== done in $(( $(date +%s) - t_all ))s; failures: $fails; log: $LOG"
[ $fails = 0 ]
