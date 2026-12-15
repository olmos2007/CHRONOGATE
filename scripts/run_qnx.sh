#!/bin/sh
# run_qnx.sh - supervisor of one CHRONOGATE run on the QNX target (Swiss-clock P0-07).
# Executed on a QNX 8.0 x86_64 QEMU target on 2026-12-13 (docs/qnx_qemu_run.md); not yet on hardware.
#
#   scripts/run_qnx.sh RUN_ID [CONFIG] [extra cg_replay arguments...]
#
# Phases, each with its own limit (seconds) and all inside TOTAL_TIMEOUT_S:
#   STARTUP   cg_monitor prints "serving"                       START_TIMEOUT_S=10
#   RUN       cg_replay ends                                    REPLAY_TIMEOUT_S=180
#   STOP      cg_monitor ends after SIGTERM                     STOP_TIMEOUT_S=15
#   VALIDATE  cg_runcheck seals the run (manifest.json)         VALIDATE_TIMEOUT_S=30
#   FINALIZE  run_status.txt written atomically
#   TOTAL_TIMEOUT_S (default: the sum of the four)   KILL_GRACE_S=3 (TERM -> KILL -> give up)
#   MAX_RUN_KB=0: if > 0, a run directory larger than this is not validated (INCOMPLETE)
# Environment: BIN=dir with cg_monitor, cg_replay, cg_runcheck (default qnx/build/gcc_ntox86_64),
#              RUNS=parent of run directories (default /tmp/chronogate_runs).
#              MONITOR_ARGS=extra cg_monitor options, split on spaces (e.g. --shm-ring).
#              TRANSPORT=msg (default) or ring: ring starts cg_monitor with --shm-ring and cg_replay
#              with --transport ring (FRAME_BATCH through shared memory, docs/shm_ring.md).
#
# What it guarantees (on the host, with stand-in programs: tests/script/test_run_qnx.sh):
#   - every wait is bounded; on a timeout only the processes started here, by PID, are stopped
#     (SIGTERM, SIGKILL after KILL_GRACE_S, then given up and reported - never waited for ever);
#   - SIGINT/SIGTERM starts the single cleanup; further signals during the cleanup are counted and
#     do not interrupt it; the run is INTERRUPTED;
#   - one config snapshot is taken before start-up and given to BOTH processes (P0-10), so they
#     cannot read two versions of the file; HELLO also checks the canonical digest;
#   - COMPLETE only if cg_replay, cg_monitor AND cg_runcheck all exit 0 within their limits; the
#     files are judged by cg_runcheck (manifest.json), never by exit codes alone.
# Result: RUN_DIR/run_status.txt and the exit code (0 = COMPLETE, 1 = anything else, 2 = usage,
# 3 = run_status.txt could not be written).
set -u

RUN_ID=${1:-}
if [ -z "$RUN_ID" ]; then
    echo "usage: $0 RUN_ID [CONFIG] [cg_replay args...]" >&2
    exit 2
fi
shift
CONFIG=config/demo.conf
if [ $# -gt 0 ]; then CONFIG=$1; shift; fi
BIN=${BIN:-qnx/build/gcc_ntox86_64}
RUNS=${RUNS:-/tmp/chronogate_runs}
START_TIMEOUT_S=${START_TIMEOUT_S:-10}
REPLAY_TIMEOUT_S=${REPLAY_TIMEOUT_S:-180}
STOP_TIMEOUT_S=${STOP_TIMEOUT_S:-15}
VALIDATE_TIMEOUT_S=${VALIDATE_TIMEOUT_S:-30}
TOTAL_TIMEOUT_S=${TOTAL_TIMEOUT_S:-$((START_TIMEOUT_S + REPLAY_TIMEOUT_S + STOP_TIMEOUT_S + VALIDATE_TIMEOUT_S))}
KILL_GRACE_S=${KILL_GRACE_S:-3}
MAX_RUN_KB=${MAX_RUN_KB:-0}
TRANSPORT=${TRANSPORT:-msg}
case "$TRANSPORT" in
    msg) TRANSPORT_MON="" ;;
    ring) TRANSPORT_MON="--shm-ring"; set -- ${1+"$@"} --transport ring ;;
    *) echo "run_qnx: TRANSPORT must be msg or ring" >&2; exit 2 ;;
esac

RUN_DIR=$RUNS/$RUN_ID
MON_OUT=$RUNS/$RUN_ID.monitor.out
REP_OUT=$RUNS/$RUN_ID.replay.out
SNAPSHOT=$RUNS/$RUN_ID.config.snapshot
MON_PID=""
REP_PID=""
CHK_PID=""
MON_RC=""
REP_RC=""
CHECK_RC=""
STATUS=""
PHASE=INIT
END_PHASE=""
NOTES=""
SIGNALS=0
IN_FINISH=0
CG_MONOTIME=${CG_MONOTIME:-$BIN/cg_monotime}
monotime() {
    _now=$("$CG_MONOTIME") || return 1
    case "$_now" in ''|*[!0-9]*) return 1;; esac
    printf '%s\n' "$_now"
}
STARTED=$(monotime) || { echo "run_qnx: monotonic clock unavailable (build cg_monotime)" >&2; exit 2; }

case "$RUN_ID" in
    *[!A-Za-z0-9._-]*) echo "run_qnx: RUN_ID must use [A-Za-z0-9._-]" >&2; exit 2;;
esac
if [ -e "$RUN_DIR" ] || [ -e "$SNAPSHOT" ]; then
    echo "run_qnx: $RUN_DIR already exists; choose a new RUN_ID" >&2
    exit 2
fi
mkdir -p "$RUNS" || exit 2

note() { NOTES="$NOTES${NOTES:+;}$1"; echo "run_qnx: $1" >&2; }
alive() { [ -n "$1" ] && kill -0 "$1" 2>/dev/null; }

# seconds left of a phase limit inside the total budget
limit_for() {
    _current=$(monotime) || { echo 0; return; }
    _left=$((TOTAL_TIMEOUT_S - (_current - STARTED)))
    [ "$_left" -lt 0 ] && _left=0
    if [ "$1" -lt "$_left" ]; then echo "$1"; else echo "$_left"; fi
}

# reap PID -> WAIT_RC; a wait interrupted by a trapped signal is repeated
reap() {
    while :; do
        wait "$1" 2>/dev/null
        WAIT_RC=$?
        [ "$WAIT_RC" -le 128 ] && return 0
        alive "$1" || return 0
    done
}

# wait_bounded PID SECONDS -> 0 with WAIT_RC, or 1 on timeout (the process is left running)
wait_bounded() {
    _pid=$1; _limit=$2
    _begin=$(monotime) || return 1
    while alive "$_pid"; do
        _current=$(monotime) || return 1
        if [ "$((_current - _begin))" -ge "$_limit" ]; then return 1; fi
        sleep 1
    done
    reap "$_pid"
    return 0
}

# stop_child PID NAME [later]: TERM, then KILL, then give up (reported) - never an unbounded wait.
# With "later" a process that survives SIGKILL is not yet reported: on QNX a client REPLY-blocked on
# a server that handles unblock requests (_NTO_CHF_UNBLOCK) cannot die before that server replies
# or goes away, so cg_replay is tried again after cg_monitor has been stopped (finish).
stop_child() {
    _pid=$1
    alive "$_pid" || { [ -n "$_pid" ] && reap "$_pid"; return 0; }
    kill -TERM "$_pid" 2>/dev/null
    _t=0
    while alive "$_pid" && [ "$_t" -lt "$KILL_GRACE_S" ]; do sleep 1; _t=$((_t + 1)); done
    if alive "$_pid"; then
        kill -KILL "$_pid" 2>/dev/null
        _t=0
        while alive "$_pid" && [ "$_t" -lt "$KILL_GRACE_S" ]; do sleep 1; _t=$((_t + 1)); done
    fi
    if alive "$_pid"; then
        [ "${3:-}" = later ] && return 1
        note "$2 (pid $_pid) did not stop after SIGKILL"
        STATUS=ERROR
        return 1
    fi
    reap "$_pid"
    return 0
}

write_status() {
    _end=$(monotime) || return 1
    {
        echo "status=$STATUS"
        echo "run_id=$RUN_ID"
        echo "end_phase=$END_PHASE"
        echo "replay_exit=${REP_RC:-none}"
        echo "monitor_exit=${MON_RC:-none}"
        echo "runcheck_exit=${CHECK_RC:-none}"
        echo "signals=$SIGNALS"
        echo "elapsed_s=$((_end - STARTED))"
        echo "notes=$NOTES"
    } > "$RUN_DIR/run_status.txt.tmp" && mv "$RUN_DIR/run_status.txt.tmp" "$RUN_DIR/run_status.txt"
}

finish() {
    [ "$IN_FINISH" -eq 1 ] && return
    IN_FINISH=1
    trap 'SIGNALS=$((SIGNALS + 1))' INT TERM   # counted; the cleanup is not interrupted
    END_PHASE=${END_PHASE:-$PHASE}
    PHASE=STOP
    _blocked=""
    stop_child "$REP_PID" cg_replay later || _blocked=$REP_PID
    stop_child "$MON_PID" cg_monitor
    if [ -n "$_blocked" ]; then
        # SIGKILL is pending on it; with the monitor gone the kernel can deliver it
        if stop_child "$_blocked" cg_replay; then
            note "cg_replay (pid $_blocked) ended only after cg_monitor was stopped (blocked on the monitor)"
        fi
    fi
    if [ -d "$RUN_DIR" ]; then
        [ -f "$MON_OUT" ] && mv "$MON_OUT" "$RUN_DIR/monitor.out"
        [ -f "$REP_OUT" ] && mv "$REP_OUT" "$RUN_DIR/replay.out"
        if [ -f "$SNAPSHOT" ] && [ -f "$RUN_DIR/config.conf" ] && ! cmp -s "$SNAPSHOT" "$RUN_DIR/config.conf"; then
            note "config.conf in the run differs from the snapshot given to both processes"
            [ -z "$STATUS" ] && STATUS=INCOMPLETE
        fi
        PHASE=VALIDATE
        if [ "$MAX_RUN_KB" -gt 0 ] && [ "$(du -sk "$RUN_DIR" | cut -f1)" -gt "$MAX_RUN_KB" ]; then
            note "run directory larger than MAX_RUN_KB=$MAX_RUN_KB: not validated"
            [ -z "$STATUS" ] && STATUS=INCOMPLETE
        else
            "$BIN/cg_runcheck" "$RUN_DIR" > "$RUN_DIR/runcheck.out" 2>&1 &
            CHK_PID=$!
            if wait_bounded "$CHK_PID" "$(limit_for "$VALIDATE_TIMEOUT_S")"; then
                CHECK_RC=$WAIT_RC
            else
                note "cg_runcheck exceeded its limit"
                END_PHASE=VALIDATE
                stop_child "$CHK_PID" cg_runcheck
                [ -z "$STATUS" ] || [ "$STATUS" = INCOMPLETE ] && STATUS=TIMEOUT
            fi
            CHK_PID=""
        fi
    fi
    rm -f "$SNAPSHOT"
    PHASE=FINALIZE
    if [ -z "$STATUS" ]; then
        if [ "$REP_RC" = "0" ] && [ "$MON_RC" = "0" ] && [ "$CHECK_RC" = "0" ]; then
            STATUS=COMPLETE
            END_PHASE=FINALIZE
        else
            STATUS=INCOMPLETE
            [ "$CHECK_RC" != "0" ] && [ "$REP_RC" = "0" ] && [ "$MON_RC" = "0" ] && END_PHASE=VALIDATE
        fi
    fi
    if [ "$SIGNALS" -gt 0 ] && [ "$STATUS" = COMPLETE ]; then STATUS=INTERRUPTED; fi
    WRITE_FAILED=0
    if [ -d "$RUN_DIR" ]; then
        write_status || { echo "run_qnx: cannot write $RUN_DIR/run_status.txt" >&2; WRITE_FAILED=1; }
    fi
    echo "run_qnx: $STATUS ($RUN_DIR) phase=$END_PHASE replay=${REP_RC:-none} monitor=${MON_RC:-none} runcheck=${CHECK_RC:-none}"
}

exit_with_status() {
    [ "${WRITE_FAILED:-0}" -eq 1 ] && exit 3
    [ "$STATUS" = "COMPLETE" ] && exit 0
    exit 1
}

on_signal() {
    SIGNALS=$((SIGNALS + 1))
    [ "$IN_FINISH" -eq 1 ] && return
    STATUS=INTERRUPTED
    finish
    exit 130
}
trap on_signal INT TERM

# ---- one config snapshot for both processes (P0-10) ----
cp "$CONFIG" "$SNAPSHOT" || { echo "run_qnx: cannot snapshot $CONFIG" >&2; exit 2; }

# ---- STARTUP ----
PHASE=STARTUP
# shellcheck disable=SC2086 # MONITOR_ARGS and TRANSPORT_MON are lists of options: word splitting intended
"$BIN/cg_monitor" -c "$SNAPSHOT" -o "$RUN_DIR" -r "$RUN_ID" ${MONITOR_ARGS:-} $TRANSPORT_MON > "$MON_OUT" 2>&1 &
MON_PID=$!
_limit=$(limit_for "$START_TIMEOUT_S")
_start_phase=$(monotime) || { STATUS=ERROR; finish; exit_with_status; }
until grep -q "serving" "$MON_OUT" 2>/dev/null; do
    if ! alive "$MON_PID"; then
        reap "$MON_PID"; MON_RC=$WAIT_RC; MON_PID=""
        note "cg_monitor exited during start-up (exit $MON_RC)"
        cat "$MON_OUT" >&2
        STATUS=INCOMPLETE; finish; exit_with_status
    fi
    _current=$(monotime) || { STATUS=ERROR; finish; exit_with_status; }
    if [ "$((_current - _start_phase))" -ge "$_limit" ]; then
        note "cg_monitor did not start within ${_limit}s"
        STATUS=TIMEOUT; finish; exit_with_status
    fi
    sleep 1
done

# ---- RUN ----
PHASE=RUN
# ${1+"$@"}, not "$@": with set -u the QNX 8.0 ksh treats an empty "$@" as an unset parameter
# ("@: parameter not set") and the run never starts (found on the first QEMU run, 2026-12-13).
"$BIN/cg_replay" -c "$SNAPSHOT" -o "$RUN_DIR" -r "$RUN_ID" ${1+"$@"} > "$REP_OUT" 2>&1 &
REP_PID=$!
if wait_bounded "$REP_PID" "$(limit_for "$REPLAY_TIMEOUT_S")"; then
    REP_RC=$WAIT_RC
    REP_PID=""
else
    note "cg_replay exceeded its limit"
    STATUS=TIMEOUT
    END_PHASE=RUN
    stop_child "$REP_PID" cg_replay later && REP_PID=""
fi

# ---- STOP ----
# SIGTERM, not SIGINT: a non-interactive shell starts background jobs with SIGINT ignored.
PHASE=STOP
kill -TERM "$MON_PID" 2>/dev/null
if wait_bounded "$MON_PID" "$(limit_for "$STOP_TIMEOUT_S")"; then
    MON_RC=$WAIT_RC
    MON_PID=""
else
    note "cg_monitor did not stop within its limit"
    STATUS=TIMEOUT
    END_PHASE=${END_PHASE:-STOP}
fi

finish
# The final receipt (tools/run_receipt.py, off target) binds this run_status.txt to the manifest.
exit_with_status
