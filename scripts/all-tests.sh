#!/usr/bin/env bash
# Run every Phoenix test on the QNX 8.0 QEMU VM, one after another, and print one line per test.
#   [VM_IP=...] [ONLY="name ..."] scripts/all-tests.sh
# Order matters: secpol first (it pushes the least-privilege policy that trace.sh then runs under);
# template swaps in its own policy and pushes Phoenix's back when it exits.
# Each test keeps its own detailed log in logs/; this script logs to logs/all-tests-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/all-tests-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
TESTS="secpol trace compare phoenix-demo crashpoints first-frame fe-crash fe-crashpoints fe-stall canctl-test fuzz corrupt poison hang standby wedge live-update template"
TESTS="${ONLY:-$TESTS}"
echo "=== [$(date '+%F %T')] all tests on $VM_IP: $TESTS   log $LOG"
declare -A RC
for t in $TESTS; do
    echo; echo "=== [$(date '+%F %T')] $t"
    timeout 1200 "$ROOT/scripts/$t.sh"; RC[$t]=$?
    echo "=== [$(date '+%F %T')] $t exit ${RC[$t]}"
done
echo; echo "=== summary"
F=0
for t in $TESTS; do
    if [ "${RC[$t]}" = 0 ]; then echo "PASS $t"; else echo "FAIL $t (exit ${RC[$t]})"; F=$((F+1)); fi
done
echo "=== RESULT all-tests: $F failure(s)"
exit $((F > 0))
