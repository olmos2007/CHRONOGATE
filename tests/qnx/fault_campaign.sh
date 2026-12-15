#!/bin/sh
# fault_campaign.sh - process faults injected into supervised runs on a QNX target (CG-101, first part).
#
#   sh tests/qnx/fault_campaign.sh [REPEATS] [CASES]   (on the target, from the directory holding config/)
#
# Each run is scripts/run_qnx.sh on CONF (default config/episodes/normal.conf, 10 s of data). After
# INJECT_AT_S seconds one process of the run is found by name with pidin and signalled by PID:
#   none          no fault (control)
#   replay_kill   SIGKILL cg_replay (the producer dies mid-run)
#   replay_stop   SIGSTOP cg_replay (the producer freezes; the supervisor must time out and clean up)
#   monitor_kill  SIGKILL cg_monitor (the server dies; the client is REPLY- or SEND-blocked)
#   monitor_stop  SIGSTOP cg_monitor (the server freezes; the client stays blocked on it)
# The test does not judge the run: it records what happened, and tests/qnx/fault_oracle.py decides on
# the host from the artefacts. A fault that could not be injected is recorded as inject=INVALID_TEST.
# After every run the test lists cg_monitor / cg_replay / cg_runcheck processes still alive
# (leftovers), then stops them (SIGCONT, SIGKILL) so the next run starts clean.
# Output: $RUNS/<case>_<n>/ (the run) and $RUNS/campaign.csv. Only processes started for the run
# under test are signalled.
set -u
REPEATS=${1:-5}
CASES=${2:-"none replay_kill replay_stop monitor_kill monitor_stop"}
BIN=${BIN:-qnx/build/gcc_ntox86_64}
CONF=${CONF:-config/episodes/normal.conf}
RUNS=${RUNS:-/tmp/cg_faults}
INJECT_AT_S=${INJECT_AT_S:-4}
LIMIT_S=${LIMIT_S:-120}            # watchdog over run_qnx.sh itself
export BIN RUNS
export REPLAY_TIMEOUT_S=${REPLAY_TIMEOUT_S:-25} STOP_TIMEOUT_S=${STOP_TIMEOUT_S:-5} KILL_GRACE_S=${KILL_GRACE_S:-2}

pid_of() {   # pid of the running program whose name ends in /$1 (first match)
    pidin -f an 2>/dev/null | awk -v n="$1" '{ k = split($2, p, "/"); if (p[k] == n) { print $1; exit } }'
}
alive_list() {
    pidin -f an 2>/dev/null | awk '{ k = split($2, p, "/"); if (p[k] ~ /^cg_(monitor|replay|runcheck)$/) printf "%s:%s ", p[k], $1 }'
}

mkdir -p "$RUNS" || exit 2
CSV=$RUNS/campaign.csv
[ -f "$CSV" ] || echo "case,repeat,run_id,inject,inject_at_s,run_qnx_exit,supervisor,elapsed_s,leftovers" >"$CSV"
start_all=$(date +%s)
for c in $CASES; do
    i=1
    while [ "$i" -le "$REPEATS" ]; do
        id=${c}_$i
        rm -rf "$RUNS/$id" "$RUNS/$id".*
        leftover_before=$(alive_list)
        [ -n "$leftover_before" ] && echo "fault_campaign: processes alive before $id: $leftover_before" >&2
        t0=$(date +%s)
        sh scripts/run_qnx.sh "$id" "$CONF" >"$RUNS/$id.supervisor.out" 2>&1 &
        SUP=$!
        inject=none
        if [ "$c" != none ]; then
            sleep "$INJECT_AT_S"
            case "$c" in
                replay_*) prog=cg_replay ;;
                monitor_*) prog=cg_monitor ;;
            esac
            case "$c" in
                *_kill) sig=KILL ;;
                *_stop) sig=STOP ;;
            esac
            p=$(pid_of "$prog")
            if [ -n "$p" ] && kill -"$sig" "$p" 2>/dev/null; then inject="$sig:$prog:$p"; else inject=INVALID_TEST; fi
        fi
        supervisor=finished
        while kill -0 "$SUP" 2>/dev/null; do
            if [ $(( $(date +%s) - t0 )) -ge "$LIMIT_S" ]; then supervisor=hung; kill -KILL "$SUP" 2>/dev/null; break; fi
            sleep 1
        done
        wait "$SUP"; rc=$?
        elapsed=$(( $(date +%s) - t0 ))
        left=$(alive_list)
        for pp in $left; do kill -CONT "${pp#*:}" 2>/dev/null; kill -KILL "${pp#*:}" 2>/dev/null; done
        echo "$c,$i,$id,$inject,$INJECT_AT_S,$rc,$supervisor,$elapsed,${left:-none}" >>"$CSV"
        echo "fault_campaign: $id inject=$inject run_qnx=$rc ($(head -1 "$RUNS/$id/run_status.txt" 2>/dev/null)) ${elapsed}s leftovers=${left:-none}"
        i=$((i + 1))
    done
done
echo "fault_campaign: done in $(( $(date +%s) - start_all )) s; $CSV"
