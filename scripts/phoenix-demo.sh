#!/usr/bin/env bash
# Phoenix in one minute, with stock QNX tools only (also the video demo scene).
#   [SUP=ham|sup] [VM_IP=...] scripts/phoenix-demo.sh
# Builds, copies the binaries and the SDP's own canctl (and ham/hamctrl) to the QNX 8.0 VM, then:
#   unit 0 = Phoenix on CTU core 0, its back end kept alive by HAM (SUP=ham, default) or phoenix-sup
#   unit 1 = a second Phoenix stack on core 1 of the same QEMU CAN bus, playing the other node
# Unit 1 sends 30 numbered frames while unit 0's back end is killed with kill -9 every 6 frames.
# Unit 0 must then read all 30, in order, once each, with stock canctl and no reconnect code.
# Logs every step to logs/demo-<time>.log.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
LOG="$ROOT/logs/demo-$(date +%Y%m%d-%H%M%S).log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP="${SUP:-ham}"
vm(){ ssh -o BatchMode=yes "$V" "$@" 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
step "log $LOG  target $V  supervisor $SUP"
step "build with qcc (QNX SDP 8.0)"; source "$QNX_SDP/qnxsdp-env.sh" >/dev/null && make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
step "copy to the VM"
SDP_T="$QNX_SDP/target/qnx/x86_64"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-sup,phoenix-ham} "$SDP_T"/bin/canctl "$SDP_T"/usr/sbin/{ham,hamctrl} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
cleanup(){ vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1; sudo slay -f -9 phoenix-sup phoenix-be phoenix-fe >/dev/null 2>&1; true"; }
cleanup; sleep 0.5

step "start the front ends (resource managers at /dev/can0 and /dev/can1)"
vm "cd /tmp; sudo sh -c './phoenix-fe -c -u0 >/tmp/fe0.log 2>&1 & ./phoenix-fe -c -u1 >/tmp/fe1.log 2>&1 &'; sleep 0.5; ls /dev/can0 /dev/can1"
step "start the back ends: unit 1 under phoenix-sup, unit 0 under $SUP"
vm "cd /tmp; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u1 -c1 >/tmp/be1.log 2>&1 &'"
if [ "$SUP" = ham ]; then
    vm "cd /tmp; [ -e /proc/ham/.info ] || { sudo sh -c './ham -t absolute >/tmp/ham.log 2>&1 &'; sleep 1; }; sudo ./phoenix-ham phoenix-be '/tmp/phoenix-be -u0 -c0'" || { echo "FAIL: HAM"; exit 1; }
else
    vm "cd /tmp; sudo sh -c './phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/be0.log 2>&1 &'"
fi
sleep 1
BE0='sudo pidin ar | grep -E "^ *[0-9]+ +/tmp/phoenix-be -u0" | awk "{print \$1}" | head -1'
step "unit 0 back end pid before:"; vm "$BE0"
step "stock canctl: info for unit 0"; vm "/tmp/canctl -u0 -i"

step "unit 1 sends frames 1..30 (id 0x123); kill -9 unit 0's back end after frames 6, 12, 18, 24"
vm "for i in \$(seq 1 30); do /tmp/canctl -u1 -w 0x123,0,f\$i >/dev/null; if [ \$((i % 6)) -eq 0 ] && [ \$i -lt 30 ]; then p=\$($BE0); echo \"frame \$i sent; kill -9 back end pid \$p\"; sudo kill -9 \$p; fi; sleep 0.02; done"
sleep 0.5
step "unit 0 back end pid after (a new process):"; vm "$BE0"

step "unit 0 reads with stock canctl (40 nonblocking reads; an empty queue prints nothing)"
OUT="$(vm 'for i in $(seq 1 40); do /tmp/canctl -u0 -n -r; done')"
echo "$OUT"
GOT="$(echo "$OUT" | grep -E '^ +f[0-9]+\.$' | grep -oE 'f[0-9]+' | tr '\n' ' ')"
WANT="$(seq 1 30 | sed 's/^/f/' | tr '\n' ' ')"
step "check"
echo "want: $WANT"; echo "got:  $GOT"
if [ "$GOT" = "$WANT" ]; then echo "RESULT PASS: 30 frames, in order, no loss, no duplicate, across 4 back-end kills"; RC=0
else echo "RESULT FAIL: frames differ"; RC=1; fi
step "unit 0 stats"; vm "/tmp/canctl -u0 -s"
step "clean up"; cleanup
step "done (log $LOG)"
exit $RC
