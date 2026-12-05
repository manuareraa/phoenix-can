#!/usr/bin/env bash
# Front-end crash test: kill -9 phoenix-fe (the resource manager clients talk to) under load,
# with phoenix-sup restarting it. The restarted front end reuses /phoenix-canN, so frames
# queued for clients and the mailbox IDs survive. Clients DO see the crash: their open fd
# breaks (QNX has no transparent reconnect to a new resource manager), so they reopen.
# What to expect, honestly:
#   - RX: no frame lost; a crash between "reply sent" and "queue advanced" can repeat ONE frame.
#   - TX: a write whose reply was lost is retried by the client, so it can be sent twice.
# Usage (on the Linux build host, with VM_IP set): scripts/fe-crash.sh [harness args...]   (default: -n 10000 -r 1000 -k 20 -K 400)
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/fe-crash-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
ARGS="${*:--n 10000 -r 1000 -k 20 -K 400}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  harness args: $ARGS"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-harness} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

step "clean start: remove /dev/shmem/phoenix-can0, front end under phoenix-sup, back end under phoenix-sup"
vm "cd /tmp && sudo rm -f /dev/shmem/phoenix-can0*; sudo sh -c './phoenix-sup -- /tmp/phoenix-fe -u0 >/tmp/fe.log 2>&1 &'; sleep 0.7; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &'"; sleep 1.5
step "harness: kill the FRONT END"
vm "cd /tmp && sudo ./phoenix-harness -m phoenix -T fe $ARGS" | sed "s/^RESULT /RESULT victim=fe /"
step "front-end log (restarts, frames still queued at each restart):"
vm "grep -c 'died' /tmp/fe.log | sed 's/^/front-end deaths seen by phoenix-sup: /'; grep -E 'gen [0-9]+: serving|reusing|clean' /tmp/fe.log | tail -25"
step "back-end log (must show no back-end restart):"
vm "grep -c 'died' /tmp/drv.log | sed 's/^/back-end deaths: /'"
stop_all
step "summary"; grep -E '^RESULT victim=fe|^LATENCY|^frontend:|deaths' "$LOG"
# Verdict: no frame lost or corrupt, the front end really was killed (client errors > 0 on every
# line), and the back end never restarted. Duplicates are allowed in both directions (see
# docs/DESIGN.md "Front-end restart": a crash between a reply and its commit can hand an RX frame
# out twice; a client resends a TX frame whose reply died with the front end).
BAD=$(grep -E '^RESULT victim=fe' "$LOG" | grep -cvE ' lost=0 duplicated=[0-9]+ corrupt=0 client_errors=[1-9][0-9]* .* unknown=0( |$)')
RUNS=$(grep -cE '^RESULT victim=fe' "$LOG")
BED=$(grep -E '^back-end deaths: ' "$LOG" | tail -1 | grep -oE '[0-9]+$')
step "RESULT fe-crash: $RUNS result line(s), $BAD with loss/corrupt, back-end deaths ${BED:-?}"
[ "$RUNS" -gt 0 ] && [ "$BAD" -eq 0 ] && [ "${BED:-1}" -eq 0 ]
