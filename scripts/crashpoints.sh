#!/usr/bin/env bash
# Crash-point tests: make phoenix-be SIGKILL itself at each exact crash window (PHOENIX_CRASH),
# over and over while traffic flows both ways, and check that clients lose nothing.
# Usage (on the Linux build host, with VM_IP set): [POINTS="p:n ..."] [MUTANT=1] scripts/crashpoints.sh [harness args...]
#   default args: -n 6000 -r 1500 -k 0.  MUTANT=1 runs the same tests against a back end built with
#   recovery compiled out (-DPH_MUTANT_NO_RECOVERY); those runs should show loss/duplicates.
# Each line of the summary: the point, how often it fired, the backend recovery counters, RX/TX results.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/crashpoints-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
ARGS="${*:--n 6000 -r 1500 -k 0}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  harness args: $ARGS"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
BE="$ROOT/build/x86_64/phoenix-be"
if [ "${MUTANT:-0}" = 1 ]; then   # negative control: same tests against a back end with recovery compiled out
    step "MUTANT build: recovery disabled (these runs are expected to FAIL)"
    make -C "$ROOT" OUT=build/mutant EXTRA=-DPH_MUTANT_NO_RECOVERY build/mutant/phoenix-be >/dev/null || exit 1
    BE="$ROOT/build/mutant/phoenix-be"
fi
stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-sup,phoenix-harness} "$BE" "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

# point:n  (n = passes between crashes; RX word points count words, the rest count frames)
POINTS="${POINTS:-rx_after_pop:401 rx_after_count:401 rx_before_commit:211 rx_after_commit:211 tx_after_fill:211 tx_after_journal:211 tx_after_send:211}"
for pn in $POINTS; do
    step "crash point $pn"
    stop_all
    vm "cd /tmp && sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; sudo sh -c 'PHOENIX_CRASH=$pn ./phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &'"; sleep 1.5
    vm "cd /tmp && sudo ./phoenix-harness -m phoenix $ARGS" | sed "s/^RESULT /RESULT ${MUTANT:+mutant=$MUTANT }point=$pn /;s/^backend: /BACKEND point=$pn /"
    step "back-end log for $pn (recovery lines):"
    vm "grep -c 'died' /tmp/drv.log | sed 's/^/deaths seen by phoenix-sup: /'; grep -Ev 'phoenix-sup|serving|TEST crash' /tmp/drv.log | sed 's/^phoenix-be.[0-9]*. gen [0-9]*: //; s/[0-9][0-9]*/N/g' | sort | uniq -c | sort -rn | head -8; grep -E 'unclear|lost' /tmp/drv.log | head -5"
done
stop_all
step "summary"; grep -E '^RESULT (mutant=1 )?point=|^BACKEND point=' "$LOG"
# Verdict (exit code): every RESULT line 0 lost / 0 dup / 0 corrupt, no crash-loop guard drop,
# every point really fired (restarts > 0; a mistyped point name is ignored by the back end and
# would otherwise pass with no kills), and a guard line for every run. With MUTANT=1 failures are the expected outcome, so the verdict is inverted.
BAD=$(grep -E '^RESULT (mutant=1 )?point=' "$LOG" | grep -cvE ' lost=0 duplicated=0 corrupt=0 .* unknown=0( |$)')
DROPS=$(grep -E '^guard:' "$LOG" | grep -cv 'drops rx 0 tx 0, fifo flushes 0')
RUNS=$(grep -cE '^RESULT (mutant=1 )?point=' "$LOG")
# (the summary above echoes BACKEND lines into the log again: count each line once)
NB=$(grep -E '^BACKEND point=' "$LOG" | sort -u | wc -l); NOKILL=$(grep -E '^BACKEND point=.* restarts during run 0,' "$LOG" | sort -u | wc -l)
NG=$(grep -cE '^guard:' "$LOG")
if [ -n "${MUTANT:-}" ]; then
    step "RESULT crashpoints (mutant): $BAD of $RUNS result line(s) show loss/dup/corrupt (expected: some)"; exit $((BAD == 0))
fi
step "RESULT crashpoints: $RUNS result line(s), $BAD with loss/dup/corrupt, $DROPS run(s) with guard drops, $NOKILL of $NB run(s) with no crash, $NG guard line(s)"
[ "$RUNS" -gt 0 ] && [ "$BAD" -eq 0 ] && [ "$DROPS" -eq 0 ] && [ "$NB" -gt 0 ] && [ "$NOKILL" -eq 0 ] && [ "$NG" -ge "$NB" ]
