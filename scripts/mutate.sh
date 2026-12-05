#!/usr/bin/env bash
# Mutation testing: are Phoenix's tests good enough to catch realistic recovery bugs?
# Each mutant (one small bug, written by an AI model with ai/mutate-gen.py and kept in ai/mutants-*.json)
# is applied to a fresh copy of the repo, built, and run through the test suite on the QNX 8.0 VM,
# fastest test first. The first test that fails "kills" the mutant. A mutant that passes every test
# "survived": either the tests miss that bug (a gap to close) or the change is harmless (equivalent).
#   [VM_IP=...] [IDS="M01 M07"] [SUITE="canctl-test fe-stall ..."] [BASELINE=1] scripts/mutate.sh ai/mutants-<time>.json
# BASELINE=1 (default) first runs the same suite on the unmutated code: every test must pass there,
# or a "kill" could just be a flaky test. A test that hits the per-test timeout (TMO, default 400 s)
# counts as a kill, marked as such. A mutant that does not compile is "stillborn" and not counted.
# Logs every step to logs/mutate-<time>.log; one line per mutant in logs/mutate-<time>.tsv.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
STAMP=$(date +%Y%m%d-%H%M%S)
LOG="$ROOT/logs/mutate-$STAMP.log"; TSV="$ROOT/logs/mutate-$STAMP.tsv"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"          # also takes the VM lock once for the whole run (children inherit it)
MJ="${1:?usage: scripts/mutate.sh ai/mutants-<time>.json}"; MJ="$(cd "$(dirname "$MJ")" && pwd)/$(basename "$MJ")"
SUITE="${SUITE:-canctl-test fe-stall fe-crash fe-crashpoints poison crashpoints first-frame hang fuzz wedge standby compare live-update}"
TMO="${TMO:-400}"
WORK="${WORK:-/tmp/phoenix-mutants-$STAMP}"
IDS="${IDS-$(python3 "$ROOT/ai/mutate-apply.py" "$MJ" --list)}"
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  mutants $MJ  ids: $(echo $IDS | wc -w)  suite: $SUITE  per-test timeout ${TMO}s  work $WORK"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
printf 'id\tverdict\tkilled_by\tseconds\tarea\tbug\n' > "$TSV"

copy(){ mkdir -p "$1" && rsync -a --delete --exclude .git --exclude build --exclude logs --exclude docs/results "$ROOT/" "$1/"; }
# run_suite <dir> <label>: progress on stderr; prints "PASS" or "KILL <test> <exit>" on stdout
run_suite(){
    local d=$1 t rc
    for t in $SUITE; do
        timeout "$TMO" "$d/scripts/$t.sh" > "$d/$t.out" 2>&1; rc=$?
        echo "    $2 $t exit $rc  $(grep -E '^=== \[.*\] RESULT|^RESULT ' "$d/$t.out" | tail -1 | cut -c1-150)" >&2   # progress shows live
        [ "$rc" = 0 ] || { echo "KILL $t $rc"; return; }
    done
    echo "PASS"
}

if [ "${BASELINE:-1}" = 1 ]; then
    step "baseline: unmutated code through the whole suite"
    copy "$WORK/base"; R=$(run_suite "$WORK/base" base); echo "$R"
    [ "$(echo "$R" | tail -1)" = PASS ] || { step "RESULT mutate: baseline FAILED ($(echo "$R" | tail -1)); kills would not mean anything"; exit 1; }
fi

K=0; S=0; B=0; TO=0
for id in $IDS; do
    d="$WORK/$id"; t0=$(date +%s)
    step "mutant $id"; copy "$d"
    INFO=$(python3 "$ROOT/ai/mutate-apply.py" "$MJ" "$id" "$d") || { echo "$INFO"; echo "skip: does not apply"; continue; }
    echo "$INFO"; diff -ru "$ROOT/src" "$d/src" | head -20; diff -ru "$ROOT/include" "$d/include" | head -20
    AREA=$(sed -nE 's/.*\[([a-z-]+)\].*/\1/p' <<<"$INFO"); BUG=${INFO#*]: }
    if ! make -C "$d" >"$d/build.out" 2>&1; then
        echo "STILLBORN: does not compile"; grep -m3 -E 'error' "$d/build.out"; B=$((B+1))
        printf '%s\tstillborn\t-\t%s\t%s\t%s\n' "$id" $(( $(date +%s) - t0 )) "$AREA" "$BUG" >> "$TSV"; continue
    fi
    R=$(run_suite "$d" "$id"); echo "$R"; L=$(echo "$R" | tail -1)
    if [ "$L" = PASS ]; then V=survived; BY=-; S=$((S+1))
    else V=killed; BY=$(awk '{print $2}' <<<"$L"); K=$((K+1)); [ "$(awk '{print $3}' <<<"$L")" = 124 ] && { BY="$BY(timeout)"; TO=$((TO+1)); }
    fi
    echo "VERDICT $id $V $BY"
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$id" "$V" "$BY" $(( $(date +%s) - t0 )) "$AREA" "$BUG" >> "$TSV"
done
step "per mutant"; column -t -s $'\t' "$TSV" | cut -c1-200
N=$((K+S))
step "RESULT mutate: $K of $N compiled mutants killed ($TO by timeout), $S survived, $B stillborn  (tsv $TSV)"
