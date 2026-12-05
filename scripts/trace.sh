#!/usr/bin/env bash
# Kernel-trace proof of bounded recovery, with and without CPU load.
#   [VM_IP=...] scripts/trace.sh [-k kills] [-n frames] [-r rate]
# The QNX kernel's own event log (tracelogger + the instrumented kernel procnto-smp-instr) records
# each kill and each back-end restart, so recovery time is measured by the kernel's clock, not by our
# own code. phoenix-harness and phoenix-be add four user events with trace_logf():
#   EVENT:4 "phx kill pid P n K"      harness, just before kill(P, SIGKILL)
#   EVENT:1 "phx be start pid P gen G"   new back end entered main()
#   EVENT:2 "phx be serving pid P gen G" new back end is serving again
#   EVENT:3 "phx be hang ..."           (hang tests only)
# For every kill we pair, in kernel timestamp order:
#   kill -> PROCDESTROY of the victim (kernel) -> PROCCREATE_NAME of the next phoenix-be (kernel)
#   -> "be start" -> "be serving".   recovery = serving - kill.
# Runs:
#   A  idle:   no other load.
#   B  loaded: one busy-loop process per CPU at priority 9 (below the back end's default 10,
#              round-robin), pinned with "on -C". They make no kernel calls. Under QNX's priority
#              scheduler the restarted back end (priority 10) preempts them, so B should look like A.
#   Both runs use the shipped least-privilege types when the policy is loaded (see below).
#   C  fifo (FIFO=1 only): as B, but the back end runs SCHED_FIFO at priority 20 with its memory locked
#              (phoenix-be -P 20). Typed like A and B when the policy is loaded: phx_be_t holds the
#              "priority" and "mem_lock" abilities for this (granted 2026-12-05).
# HONEST CAVEAT: this VM is QEMU. Timestamps are real kernel ClockCycles, but an emulated CPU shares the
# host with other work; absolute numbers are QEMU numbers, not a hardware latency claim.
# Logs every step to logs/trace-<time>.log; keeps the .kev files and the printed text in logs/.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; mkdir -p "$ROOT/logs"
STAMP=$(date +%Y%m%d-%H%M%S)
LOG="$ROOT/logs/trace-$STAMP.log"; exec > >(tee -a "$LOG") 2>&1
. "$ROOT/scripts/env.sh"
SUP=plms
K=20; N=8000; R=500
while getopts "k:n:r:" o; do case $o in k) K=$OPTARG;; n) N=$OPTARG;; r) R=$OPTARG;; *) echo "usage: $0 [-k kills] [-n frames] [-r rate]"; exit 2;; esac; done
KI=600; WU=500                                   # ms between kills, warm-up before the first kill
DUR=$(( N / R + 3 ))                             # trace length (s): whole harness run plus margin
vm(){ ssh -o BatchMode=yes "$V" "$@" </dev/null 2>&1 | grep -v -i 'zoxide\|configuration issue\|filing an issue\|_ZO_DOCTOR\|github.com/ajeet'; }
step(){ echo; echo "=== [$(date '+%F %T')] $*"; }
FAILS=0
check(){ if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; FAILS=$((FAILS+1)); fi; }
step "log $LOG  target $V  kills $K every $KI ms  load $N frames at $R/s each way  trace $DUR s"

step "build"
source "$QNX_SDP/qnxsdp-env.sh" >/dev/null || { echo "FAIL: SDP env"; exit 1; }
make -C "$ROOT" >/dev/null || { echo "FAIL: build"; exit 1; }
command -v traceprinter >/dev/null || { echo "FAIL: traceprinter not found in the SDP"; exit 1; }
. "$ROOT/scripts/sup-lib.sh"
step "copy to the VM"
vm "mkdir -p /tmp/stage"
scp -q -o BatchMode=yes "$ROOT"/build/x86_64/{phoenix-fe,phoenix-be,phoenix-harness,phx-hog} "$V:/tmp/stage/" || { echo "FAIL: copy"; exit 1; }
sup_copy || { echo "FAIL: copy supervisor"; exit 1; }
sed '/stype/d' "$ROOT/config/phoenix.plms" > "$ROOT/logs/phoenix-trace.plms"
sed -e '/stype/d' -e 's/args = "-u0 -c0"/args = "-u0 -c0 -P 20"/' "$ROOT/config/phoenix.plms" > "$ROOT/logs/phoenix-fifo.plms"
sed -e 's/args = "-u0 -c0"/args = "-u0 -c0 -P 20"/' "$ROOT/config/phoenix.plms" > "$ROOT/logs/phoenix-fifo-typed.plms"
grep -q -- '-P 20' "$ROOT/logs/phoenix-fifo.plms" && grep -q -- '-P 20' "$ROOT/logs/phoenix-fifo-typed.plms" || { echo "FAIL: fifo config"; exit 1; }
scp -q -o BatchMode=yes "$ROOT/logs/phoenix-trace.plms" "$ROOT/logs/phoenix-fifo.plms" "$ROOT/logs/phoenix-fifo-typed.plms" "$V:/tmp/stage/" || { echo "FAIL: copy trace config"; exit 1; }
vm "sudo slay -f -9 secpolmonitor tracelogger phx-hog >/dev/null 2>&1; true"   # the trace system is exclusive
sup_stop
vm "cd /tmp/stage && for f in *; do mv -f \$f /tmp/\$f; done"
step "target facts"
vm "pidin info | head -1; uname -a; ls /proc/boot | grep procnto; secpol -Q 2>&1 | head -2"
NCPU=$(vm "pidin info" | grep -c '^Processor')
echo "CPUs: $NCPU"

# extract.awk: traceprinter text -> one line per kill: kill destroy create start serving (ms after kill)
cat > "$ROOT/logs/trace-extract.awk" <<'AWK'
# traceprinter sometimes prints a user string event without its STR:"..." text, but always with the
# payload words d0..dN (little-endian bytes of the string), so we decode those ourselves.
function ts(s,   a) { split(s, a, "."); return a[1] * 1000 + a[2] + substr(a[3], 1, 3) / 1000 }   # "S.mmm.uuuus" -> ms
function hex(h,   i, v, c) { v = 0; h = tolower(h); for (i = 1; i <= length(h); i++) { c = index("0123456789abcdef", substr(h, i, 1)) - 1; v = v * 16 + c }; return v }
function str(line,   out, w, k, b, rest, tok) { out = ""; rest = line
    while (match(rest, /d[0-9]+:0x[0-9a-fA-F]+/)) { tok = substr(rest, RSTART, RLENGTH); w = hex(substr(tok, index(tok, "x") + 1)); rest = substr(rest, RSTART + RLENGTH)
        for (k = 0; k < 4; k++) { b = int(w / (256 ^ k)) % 256; if (b == 0) return out; out = out sprintf("%c", b) } }
    return out }
function ev(line,   m) { if (match(line, /:EVENT:[0-9]+/)) return substr(line, RSTART + 7, RLENGTH - 7) + 0; return -1 }
/USREVENT/ { e = ev($0); t = str($0)
    if (e == 4) { if (pend) fin(); match(t, /pid [0-9]+/); victim = substr(t, RSTART + 4, RLENGTH - 4); tk = ts($1); td = tc = tst = tsv = ""; pend = 1; nk++; next }
    if (pend && e == 1 && tst == "") { tst = ts($1); next }
    if (pend && e == 2 && tsv == "") { tsv = ts($1); fin(); next }
    next }
/CONTROL +:DROPPED/ { if (pend) dropped_in_window = 1; next }
pend && /PROCESS +:PROCDESTROY/ && $0 ~ (" pid:" victim "( |$)") && td == "" { td = ts($1); next }
pend && /PROCESS +:PROCCREATE_NAME/ { ctime = ts($1); wantname = 1; next }
wantname && /name:/ { wantname = 0; if ($0 ~ /phoenix-be/ && tc == "") tc = ctime; next }
function d(x) { return x == "" ? "-" : sprintf("%.3f", x - tk) }
function fin() { printf "KILL victim=%s destroyed_ms=%s created_ms=%s start_ms=%s serving_ms=%s%s\n", victim, d(td), d(tc), d(tst), d(tsv), dropped_in_window ? " TRACE_DROPPED" : ""; pend = 0; dropped_in_window = 0 }
END { if (pend) fin() }
AWK

# run <name> <config> <load:0|1>: one traced harness run; prints per-kill lines and a summary
run(){
    local name=$1 cfg=$2 load=$3 kev=/tmp/phx-$1.kev
    step "run $name: config $cfg, CPU hogs: $load"
    sup_stop
    vm "sudo slay -f -9 phx-hog tracelogger >/dev/null 2>&1; sudo rm -f /dev/shmem/phoenix-can0* /tmp/be0.log /tmp/fe0.log $kev; true"
    vm "cd /tmp; sudo sh -c './plms -v -m 10 -s all $cfg >/tmp/plms.log 2>&1 </dev/null &'; sleep 1.5; sudo pidin -p phoenix-be | head -3; sudo pidin -f a_n | grep -E 'phoenix-(fe|be)'" | tee "$LOG.$name.types"
    if [ "$load" = 1 ]; then
        local i; for i in $(seq 0 $((NCPU - 1))); do
            vm "sh -c 'on -p 9r -C $i /tmp/phx-hog >/dev/null 2>&1 </dev/null &'"
        done
        sleep 1
        vm "pidin -p phx-hog | head -$((NCPU + 1)); pidin -p phx-hog | grep -c phx-hog" | tee "$LOG.$name.hogs"
    fi
    vm "sudo sh -c 'tracelogger -s $DUR -F 1 -f $kev >/tmp/tl.log 2>&1 </dev/null &'; sleep 0.5"
    vm "cd /tmp && sudo ./phoenix-harness -m phoenix -n $N -r $R -k $K -K $KI -W $WU" > "$LOG.$name.harness" 2>&1
    cat "$LOG.$name.harness"
    vm "sudo slay -f -9 phx-hog >/dev/null 2>&1; sleep $((DUR - N / R + 1)); cat /tmp/tl.log | tail -3; ls -l $kev"
    scp -q -o BatchMode=yes "$V:$kev" "$ROOT/logs/trace-$STAMP-$name.kev" || { echo "FAIL: fetch $kev"; FAILS=$((FAILS+1)); return; }
    traceprinter -f "$ROOT/logs/trace-$STAMP-$name.kev" -p '%t CPU:%02C %-16Z:%-18z' > "$ROOT/logs/trace-$STAMP-$name.txt" 2>&1
    grep -m1 TRACE_CYCLES_PER_SEC "$ROOT/logs/trace-$STAMP-$name.txt"
    awk -f "$ROOT/logs/trace-extract.awk" "$ROOT/logs/trace-$STAMP-$name.txt" > "$LOG.$name.kills"
    cat "$LOG.$name.kills"
    awk -v n="$name" '{ for (i = 1; i <= NF; i++) if ($i ~ /^serving_ms=/) { v = substr($i, 12); if (v != "-") print v } }' "$LOG.$name.kills" \
        | sort -n | awk -v n="$name" '{ a[NR] = $1; s += $1 } END { if (NR) printf "TRACE run=%s recoveries=%d kill_to_serving_ms min=%.3f median=%.3f p95=%.3f max=%.3f mean=%.3f\n", n, NR, a[1], a[int((NR+1)/2)], a[int(NR*0.95+0.999)], a[NR], s/NR; else printf "TRACE run=%s recoveries=0\n", n }'
    local nk ns
    nk=$(grep -c '^KILL' "$LOG.$name.kills"); ns=$(grep -c 'serving_ms=[0-9]' "$LOG.$name.kills")
    check "$name: the kernel trace holds all $K kills ($nk) and a serving event after each ($ns)" '[ "$nk" -eq "$K" ] && [ "$ns" -eq "$K" ]'
    check "$name: every kill is followed by the kernel's PROCDESTROY and PROCCREATE of phoenix-be and by be start" '! grep -E "destroyed_ms=- |created_ms=- |start_ms=- " "$LOG.$name.kills" | grep -q .'
    check "$name: no trace events dropped during any recovery window" '! grep -q TRACE_DROPPED "$LOG.$name.kills"'
    for d in rx tx; do
        local L; L=$(grep -E "^RESULT $d " "$LOG.$name.harness")
        check "$name $d: 0 lost, 0 duplicated, 0 corrupt, 0 client errors ($L)" "echo '$L' | grep -qE 'sent=[1-9][0-9]* .*lost=0 duplicated=0 corrupt=0 client_errors=0 .* unknown=0( |\$)'"
    done
    [ "$TYPED" = 1 ] && check "$name: back end ran typed (phx_be_t, then phx_be_run_t) and front end as phx_fe_t" 'grep -qE "phx_be_(run_)?t .*phoenix-be" "$LOG.$name.types" && grep -q "phx_fe_t .*phoenix-fe" "$LOG.$name.types"'
    [ "$load" = 1 ] && check "$name: $NCPU CPU hogs were running during the run" '[ "$(tail -1 "$LOG.$name.hogs" | tr -d " \r")" -ge "$NCPU" ]'
}

# Use the shipped config (phx_be_t / phx_fe_t types) when the least-privilege policy is loaded
# (scripts/secpol.sh pushes it; it stays until reboot). Without a policy the "stype" lines would make
# QPLMS fail to start the components, so we strip them. Checked 2026-12-04: typed processes may call
# trace_logf (all their events appear) although the policy grants no trace ability.
Q=$(vm "secpol -Q 2>&1")   # same test as scripts/secpol.sh: a policy id that is not 0
if echo "$Q" | grep -q 'policy id:' && ! echo "$Q" | grep -q 'policy id:0$'; then CFG=/tmp/phoenix.plms; TYPED=1; else CFG=/tmp/phoenix-trace.plms; TYPED=0; fi
echo "config: $CFG (typed=$TYPED)"
run idle   $CFG 0
run loaded $CFG 1
if [ "${FIFO:-0}" = 1 ]; then
    if [ "$TYPED" = 1 ]; then run fifo /tmp/phoenix-fifo-typed.plms 1; else run fifo /tmp/phoenix-fifo.plms 1; fi
    NF=$(vm "grep -c 'SCHED_FIFO priority 20, memory locked' /tmp/be0.log" | tr -d ' \r')
    check "fifo: every back end ran SCHED_FIFO 20 with memory locked ($NF starts)" '[ "${NF:-0}" -ge "$K" ]'
fi

sup_stop
vm "sudo slay -f -9 phx-hog tracelogger >/dev/null 2>&1; true"

step "summary (QEMU timing: real kernel timestamps on an emulated CPU, not a hardware claim)"
grep -E '^TRACE run=|^config:|^(PASS|FAIL) ' "$LOG" | sort -u
step "RESULT trace: $FAILS failure(s)"
exit $((FAILS > 0))
