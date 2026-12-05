#!/usr/bin/env bash
# devctl fuzzing of phoenix-fe, then a clean traffic run to show the stack still works exactly.
# Usage (on the Linux build host, with VM_IP set): [SEED=n] [ITERS=n] scripts/fuzz.sh     Logs to logs/fuzz-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/fuzz-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo "=== [$(date '+%F %T')] $*"; }
SEED="${SEED:-$(date +%s)}"; ITERS="${ITERS:-20000}"
step "log $LOG seed $SEED iterations $ITERS"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
vm "mkdir -p /tmp/stage"
scp -q "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-harness,phoenix-fuzz} "$V:/tmp/stage/" && vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
vm "sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; true"; sleep 0.5
step "start: phoenix-fe -c (no supervisor, so a crash is visible), back end under phoenix-sup"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe.log 2>&1 &'; sleep 0.5; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &'; sleep 1"
step "fuzz"; vm "cd /tmp && sudo ./phoenix-fuzz -u0 -n $ITERS -s $SEED; echo fuzz_exit=\$?"
step "front end still serving? back-end deaths?"; vm "sudo pidin ar | grep -c '[p]hoenix-fe -c -u0' | sed 's/^/phoenix-fe processes: /'; grep -c died /tmp/drv.log | sed 's/^/back-end deaths: /'; cat /tmp/fe.log"
step "traffic after fuzzing (must be exact)"; vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n 3000 -r 1000 -k 0" | grep -E '^RESULT|^frontend|^backend'
vm "sudo slay -f -9 phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"
step "summary"; grep -E '^FUZZ|fuzz_exit|^RESULT|processes|deaths' "$LOG"
# Verdict: front end still running, back end never died, exact traffic afterwards.
PROCS=$(grep -oE '^phoenix-fe processes: [0-9]+' "$LOG" | grep -oE '[0-9]+$' | tail -1)
BED=$(grep -oE '^back-end deaths: [0-9]+' "$LOG" | grep -oE '[0-9]+$' | tail -1)
BAD=$(grep -E '^RESULT' "$LOG" | grep -cvE ' lost=0 duplicated=0 corrupt=0 .* unknown=0( |$)')
RUNS=$(grep -cE '^RESULT' "$LOG")
step "RESULT fuzz: front ends ${PROCS:-?}, back-end deaths ${BED:-?}, $BAD of $RUNS traffic line(s) inexact"
[ "${PROCS:-0}" -eq 1 ] && [ "${BED:-1}" -eq 0 ] && [ "$RUNS" -gt 0 ] && [ "$BAD" -eq 0 ]
