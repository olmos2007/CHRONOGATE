#!/bin/sh
# log_hang.sh - target test of CG-104: a log writer really blocked in I/O must not hang the monitor.
#
#   sh tests/qnx/log_hang.sh [BUDGET]        (on the QNX target, from the directory holding config/)
#
# events.csv of the run is a FIFO whose only reader is stopped with SIGSTOP once the run has
# started, so the async writer of cg_monitor blocks in write(2) as soon as the FIFO is full. A
# monitor with --async-log --log-wait-budget BUDGET (default 500ms) must then, within a bounded
# time, stop serving, write server_summary.json with status INCOMPLETE and stop reason
# log_timeout, and exit non-zero, while the writer thread is still blocked. Only processes
# started here are signalled, by PID. Not run through run_qnx.sh: cg_runcheck would block on the
# FIFO too. BUDGET_ARGS="" runs a monitor without the option (a build before CG-104 must FAIL here).
# Result: PASS / FAIL lines and exit 0 only if every check holds.
set -u
BIN=${BIN:-qnx/build/gcc_ntox86_64}
BUDGET=${1:-500ms}
CONF=${CONF:-config/usecases/vibration.conf}
RD=${RD:-/tmp/cg_log_hang}
LIMIT_S=${LIMIT_S:-60}
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }

rm -rf "$RD" && mkdir -p "$RD" || exit 2
mkfifo "$RD/events.csv" || { echo "FAIL mkfifo"; exit 2; }
cat "$RD/events.csv" > /dev/null &
CAT=$!
"$BIN/cg_monitor" -c "$CONF" -o "$RD" -r log_hang --overwrite --async-log ${BUDGET_ARGS---log-wait-budget $BUDGET} \
    > "$RD.monitor.out" 2>&1 &
MON=$!
n=0
while ! grep -q serving "$RD.monitor.out" 2>/dev/null && [ "$n" -lt 20 ]; do sleep 1; n=$((n + 1)); done
kill -STOP "$CAT"                                   # the FIFO fills up and the writer blocks
"$BIN/cg_replay" -c "$CONF" -o "$RD" -r log_hang > "$RD.replay.out" 2>&1 &
REP=$!

start=$(date +%s)
while kill -0 "$MON" 2>/dev/null && [ $(( $(date +%s) - start )) -lt "$LIMIT_S" ]; do sleep 1; done
elapsed=$(( $(date +%s) - start ))
if kill -0 "$MON" 2>/dev/null; then
    mon_rc=hung
    kill -KILL "$MON" 2>/dev/null
else
    wait "$MON"; mon_rc=$?
fi
kill -TERM "$REP" 2>/dev/null; wait "$REP" 2>/dev/null
kill -CONT "$CAT" 2>/dev/null; kill -TERM "$CAT" 2>/dev/null; wait "$CAT" 2>/dev/null

echo "monitor exit: $mon_rc after ${elapsed}s (limit ${LIMIT_S}s, budget $BUDGET)"
sed 's/^/  monitor: /' "$RD.monitor.out"
check "monitor ended within ${LIMIT_S}s" '[ "$mon_rc" != hung ]'
check "monitor exit status non-zero" '[ "$mon_rc" != hung ] && [ "$mon_rc" -ne 0 ]'
check "server_summary.json written" '[ -s "$RD/server_summary.json" ]'
check "status INCOMPLETE" 'grep -q "\"status\": *\"INCOMPLETE\"" "$RD/server_summary.json"'
check "stop reason log_timeout" 'grep -q "\"stop_reason\": *\"log_timeout\"" "$RD/server_summary.json"'
check "log_close_ok false" 'grep -q "\"log_close_ok\": *false" "$RD/server_summary.json"'
cp "$RD/server_summary.json" "$RD.server_summary.json" 2>/dev/null
[ "$fail" -eq 0 ] && echo "LOG HANG TEST: PASS" || echo "LOG HANG TEST: FAIL"
exit "$fail"
