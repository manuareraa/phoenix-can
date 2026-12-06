#!/usr/bin/env bash
# Run the kill -9 comparison N times (default 20) with the strongest conventional baselines next to Phoenix,
# keep each run's own log, and write a summary table.
#   [VM_IP=...] [N=20] [SETUPS="..."] scripts/baseline-20.sh [harness args...]
# Each run is scripts/compare.sh (same load and kill schedule for every setup). Logs: logs/baseline-20-<time>.log
# (this script) and one logs/compare-*.log per run; the table comes from scripts/baseline-summary.py.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
STAMP="$(date +%Y%m%d-%H%M%S)"
LOG="$ROOT/logs/baseline-20-$STAMP.log"; exec > >(tee -a "$LOG") 2>&1
N="${N:-20}"
export SETUPS="${SETUPS:-restart restart-fast noreset noreset-fast ham-fast phoenix}"
LIST="$ROOT/logs/baseline-20-$STAMP.runs"; : > "$LIST"
echo "=== [$(date '+%F %T')] $N runs, setups: $SETUPS, harness args: ${*:-default}   log $LOG"
for i in $(seq 1 "$N"); do
    echo "=== [$(date '+%F %T')] run $i of $N"
    before=$(ls "$ROOT"/logs/compare-*.log 2>/dev/null | sort)
    "$ROOT/scripts/compare.sh" "$@" >/dev/null 2>&1; rc=$?
    new=$(comm -13 <(echo "$before") <(ls "$ROOT"/logs/compare-*.log | sort) | tail -1)
    echo "run $i compare.sh exit $rc log $new"
    [ -n "$new" ] && echo "$new" >> "$LIST"
done
echo "=== [$(date '+%F %T')] summary"
python3 "$ROOT/scripts/baseline-summary.py" "$LIST" | tee "$ROOT/logs/baseline-20-$STAMP.md"
echo "=== table: logs/baseline-20-$STAMP.md"
