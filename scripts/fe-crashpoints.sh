#!/usr/bin/env bash
# Front-end crash-point test: make phoenix-fe SIGKILL itself at each of its two exact RX crash
# windows (PHOENIX_FE_CRASH, src/phoenix_fe.c), over and over while traffic flows both ways, with
# phoenix-sup restarting it. The back end is never touched.
# Added after AI-written mutants that reorder the front end's queue/commit steps survived every
# random-kill test (ai/README.md): random kills almost never land between two adjacent stores.
#   fe_rx_after_queue  frame copied to the client queue, ring slot not yet released:
#                      the restarted front end must skip it in the ring: 0 lost, 0 duplicated
#   fe_rx_after_reply  frame replied to a client, queue not yet advanced: 0 lost; at most one
#                      repeated frame per crash (reply first, commit second, by design)
# TX: a client resends a write whose reply died with the front end, so TX may repeat at most one
# frame per crash, never lose one. Clients see each crash (open fd breaks) and reopen.
# Usage (on the Linux build host, with VM_IP set): [POINTS="p:n ..."] scripts/fe-crashpoints.sh [harness args...]
#   default args: -n 6000 -r 1000 -k 0
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/fe-crashpoints-$(date +%Y%m%d-%H%M%S).log"
exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
ARGS="${*:--n 6000 -r 1000 -k 0}"
step(){ echo "=== [$(date '+%F %T')] $*"; }
vm(){ ssh -o BatchMode=yes "$V" "$@"; }
step "log: $LOG  vm: ${VM_IP:-?}  harness args: $ARGS"
step "build"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || exit 1
stop_all(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d mono; sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-harness phoenix-sup phoenix-be phoenix-fe ctucan-mono >/dev/null 2>&1; sleep 0.5; true"; }
step "stop old copies, copy binaries"; stop_all
vm "mkdir -p /tmp/stage" || exit 1
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-harness} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done" || { echo "FAIL: install"; exit 1; }

FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
num(){ sed -nE "s/.* $2=([0-9]+).*/\1/p" <<<"$1" | head -1; }

POINTS="${POINTS:-fe_rx_after_queue:301 fe_rx_after_reply:301}"
for pn in $POINTS; do
    p=${pn%%:*}
    step "front-end crash point $pn"
    stop_all
    # clean shared memory, then front end and back end each under phoenix-sup; only the front end
    # gets the crash point (the restarted front end reuses /phoenix-can0, so no -c)
    vm "cd /tmp && sudo rm -f /dev/shmem/phoenix-can0*; sudo sh -c 'PHOENIX_FE_CRASH=$pn ./phoenix-sup -- /tmp/phoenix-fe -u0 >/tmp/fe.log 2>&1 &'; sleep 0.7; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/drv.log 2>&1 &'"; sleep 1.5
    OUT=$(vm "cd /tmp && sudo ./phoenix-harness -m phoenix $ARGS")
    echo "$OUT" | sed "s/^RESULT /RESULT point=$pn /"
    FD=$(vm "grep -c 'died' /tmp/fe.log"); BD=$(vm "grep -c 'died' /tmp/drv.log")
    step "front-end log for $pn"; vm "grep -m2 'TEST crash' /tmp/fe.log; grep -E 'gen [0-9]+: serving' /tmp/fe.log | tail -3"
    echo "DEATHS point=$pn front_end=$FD back_end=$BD"
    RX=$(grep '^RESULT rx' <<<"$OUT"); TX=$(grep '^RESULT tx' <<<"$OUT")
    check "$p: the crash point fired (front-end deaths $FD)" '[ "${FD:-0}" -gt 0 ]'
    check "$p: back end never restarted (deaths $BD)" '[ "${BD:-1}" -eq 0 ]'
    check "$p: RX 0 lost, 0 corrupt ($RX)" '[ -n "$RX" ] && [ "$(num "$RX" lost)" = 0 ] && [ "$(num "$RX" corrupt)" = 0 ]'
    if [ "$p" = fe_rx_after_queue ]; then
        check "$p: RX 0 duplicated (restart skips the queued frame in the ring)" '[ "$(num "$RX" duplicated)" = 0 ]'
    else
        check "$p: RX duplicated $(num "$RX" duplicated) <= front-end deaths $FD" '[ "$(num "$RX" duplicated)" -le "${FD:-0}" ]'
    fi
    check "$p: TX 0 lost, 0 corrupt, duplicated <= deaths ($TX)" '[ -n "$TX" ] && [ "$(num "$TX" lost)" = 0 ] && [ "$(num "$TX" corrupt)" = 0 ] && [ "$(num "$TX" duplicated)" -le "${FD:-0}" ]'
done
stop_all
step "summary"; grep -E '^RESULT point=|^DEATHS point=|^(PASS|FAIL) ' "$LOG" | sort -u
step "RESULT fe-crashpoints: $FAILS failure(s)"
[ "$FAILS" -eq 0 ]
