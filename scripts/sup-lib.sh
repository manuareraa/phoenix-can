# Supervisor helpers shared by the test scripts (sourced, not run). Needs $V, $ROOT, $QNX_SDP and vm().
#   SUP=plms  QNX's Process Launch and Monitor Service (QPLMS); QNX 8.0 documents migrating from HAM/HAF to it:
#             plms starts /tmp/phoenix-be -u0 -c0 from config/phoenix.plms, restarts it on death
#             and, with the watchdog on, kills and restarts it when its heartbeat stops (a hang).
#   SUP=sup   our minimal phoenix-sup (restart on death only).
#   SUP=ham   QNX HAM (deprecated in QNX 8.0; kept for the earlier comparison runs).
# sup_copy: copy what the supervisor needs into /tmp/stage on the VM (the caller moves it to /tmp).
# sup_start_be [extra env]: start unit 0's back end under the supervisor.  sup_stop: stop everything.
# sup_be_log: the file on the VM that holds the back end's stderr.
SUP="${SUP:-plms}"   # QPLMS by default: the supervisor QNX 8.0 ships for this job
SDP_SBIN="$QNX_SDP/target/qnx/x86_64/usr/sbin"
SDP_LIB="$QNX_SDP/target/qnx/x86_64/usr/lib"

sup_copy(){
    case "$SUP" in
        plms) scp -q -o BatchMode=yes "$SDP_SBIN"/{plms,plmsctrl} "$SDP_LIB/libplms.so.1" "$ROOT"/config/{phoenix,mono}.plms "$ROOT/build/x86_64/phoenix-stat" "$V:/tmp/stage/" ;;   # phoenix-stat: component "health" (-s all)
        ham)  scp -q -o BatchMode=yes "$SDP_SBIN"/{ham,hamctrl} "$ROOT/build/x86_64/phoenix-ham" "$V:/tmp/stage/" ;;
        sup)  true ;;
        *)    echo "unknown SUP=$SUP"; return 1 ;;
    esac
}

sup_stop(){
    vm "cd /tmp; if [ -e /proc/ham/.info ]; then sudo ./phoenix-ham -d phoenix-be; fi >/dev/null 2>&1
        sudo slay -f -9 plms phoenix-harness phoenix-sup phoenix-be phoenix-fe phoenix-stat >/dev/null 2>&1; sleep 0.5; true"
}

sup_start_be(){
    local env="${1:-}"
    case "$SUP" in
        plms) vm "cd /tmp; sudo rm -f /tmp/be0.log; sudo sh -c '$env ./plms -v -m 10 -s be /tmp/phoenix.plms >/tmp/plms.log 2>&1 &'; sleep 1; tail -5 /tmp/plms.log" ;;
        ham)  vm "cd /tmp; [ -e /proc/ham/.info ] || { sudo sh -c './ham -t absolute >/tmp/ham.log 2>&1 &'; sleep 1; }; sudo sh -c '$env ./phoenix-ham phoenix-be \"/tmp/phoenix-be -u0 -c0\"'" ;;
        sup)  vm "cd /tmp; sudo sh -c '$env ./phoenix-sup -- /tmp/phoenix-be -u0 -c0 >/tmp/be0.log 2>&1 &'" ;;
    esac
}

sup_be_log(){
    case "$SUP" in
        plms) echo /tmp/be0.log ;;
        ham)  echo /tmp/ham.log ;;
        sup)  echo /tmp/be0.log ;;
    esac
}
