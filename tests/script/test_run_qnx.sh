#!/bin/sh
# Host test of scripts/run_qnx.sh with stand-in programs: checks that every wait is bounded and
# that COMPLETE needs all three exit codes to be 0. It does NOT test QNX behaviour.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${1:-/tmp/cg_script_test}
rm -rf "$WORK"; mkdir -p "$WORK/bin"
FAILS=0

cat > "$WORK/bin/cg_monitor" <<'S'
#!/bin/sh
# stand-in: -c CFG -o DIR -r ID ; FAKE_MON=ok|fail|ignore_int
echo "args: $*"
while [ $# -gt 0 ]; do case "$1" in -o) DIR=$2; shift;; esac; shift; done
mkdir -p "$DIR"
case "${FAKE_MON:-ok}" in
  fail) echo "startup failed" >&2; exit 1;;
  ignore_int) trap '' INT TERM; echo serving; while :; do sleep 1; done;;
  *) trap 'exit 0' TERM; echo serving; while :; do sleep 1; done;;
esac
S
cat > "$WORK/bin/cg_replay" <<'S'
#!/bin/sh
echo "args: $*"
[ -n "${FAKE_REP_IGNORE_TERM:-}" ] && trap '' TERM INT
sleep "${FAKE_REP_SLEEP:-0}"
exit "${FAKE_REP_RC:-0}"
S
cat > "$WORK/bin/cg_runcheck" <<'S'
#!/bin/sh
sleep "${FAKE_CHECK_SLEEP:-0}"
exit "${FAKE_CHECK_RC:-0}"
S
chmod +x "$WORK/bin/"*

expect() { # name expected_status expected_exit env...
    name=$1; want=$2; want_rc=$3; shift 3
    start=$(date +%s)
    env BIN="$WORK/bin" RUNS="$WORK/runs" START_TIMEOUT_S=3 REPLAY_TIMEOUT_S=3 STOP_TIMEOUT_S=3 "$@" \
        sh "$ROOT/scripts/run_qnx.sh" "$name" config/normal.conf > "$WORK/$name.log" 2>&1
    rc=$?
    took=$(( $(date +%s) - start ))
    got=$(sed -n 's/^status=//p' "$WORK/runs/$name/run_status.txt" 2>/dev/null)
    if [ "$got" = "$want" ] && [ "$rc" = "$want_rc" ] && [ "$took" -le 15 ]; then
        echo "ok   $name: status=$got exit=$rc ${took}s"
    else
        echo "FAIL $name: status=$got (want $want) exit=$rc (want $want_rc) ${took}s"; cat "$WORK/$name.log"
        FAILS=$((FAILS + 1))
    fi
}

cd "$ROOT" || exit 1
expect complete        COMPLETE   0
expect replay_fails    INCOMPLETE 1 FAKE_REP_RC=1
expect runcheck_fails  INCOMPLETE 1 FAKE_CHECK_RC=1
expect replay_hangs    TIMEOUT    1 FAKE_REP_SLEEP=30
expect monitor_stuck   TIMEOUT    1 FAKE_MON=ignore_int
# start-up failure: no run_status.txt beyond INCOMPLETE is possible, the script must still end
expect monitor_fails   INCOMPLETE 1 FAKE_MON=fail
# Swiss-clock P0-07: the validator is supervised too (VALIDATE phase)
expect runcheck_hangs  TIMEOUT    1 FAKE_CHECK_SLEEP=60 VALIDATE_TIMEOUT_S=3
grep -q "^end_phase=VALIDATE" "$WORK/runs/runcheck_hangs/run_status.txt" || { echo "FAIL runcheck_hangs: end_phase"; FAILS=$((FAILS + 1)); }
grep -q "^end_phase=FINALIZE" "$WORK/runs/complete/run_status.txt" || { echo "FAIL complete: end_phase"; FAILS=$((FAILS + 1)); }
# TRANSPORT=ring: the monitor gets --shm-ring and the replay --transport ring; the default gets neither
expect transport_ring  COMPLETE   0 TRANSPORT=ring
grep -q "^args:.* --shm-ring" "$WORK/runs/transport_ring/monitor.out" || { echo "FAIL transport_ring: monitor without --shm-ring"; FAILS=$((FAILS + 1)); }
grep -q "^args:.* --transport ring" "$WORK/runs/transport_ring/replay.out" || { echo "FAIL transport_ring: replay without --transport ring"; FAILS=$((FAILS + 1)); }
if grep -q -e "--shm-ring" "$WORK/runs/complete/monitor.out" || grep -q -e "--transport" "$WORK/runs/complete/replay.out"; then
    echo "FAIL complete: the default run is not plain MsgSend"; FAILS=$((FAILS + 1))
fi
env BIN="$WORK/bin" RUNS="$WORK/runs" TRANSPORT=shm sh "$ROOT/scripts/run_qnx.sh" transport_bad config/normal.conf > "$WORK/transport_bad.log" 2>&1
rc=$?
if [ "$rc" = 2 ] && [ ! -e "$WORK/runs/transport_bad" ]; then echo "ok   transport_bad: exit=2, nothing started"; else echo "FAIL transport_bad: exit=$rc"; cat "$WORK/transport_bad.log"; FAILS=$((FAILS + 1)); fi
# both processes were given the same snapshot, which is removed afterwards
[ ! -e "$WORK/runs/complete.config.snapshot" ] || { echo "FAIL complete: snapshot left behind"; FAILS=$((FAILS + 1)); }

# Swiss-clock P0-07: a second signal during cleanup must not abort the cleanup half-way
name=double_signal
start=$(date +%s)
env BIN="$WORK/bin" RUNS="$WORK/runs" START_TIMEOUT_S=3 REPLAY_TIMEOUT_S=30 STOP_TIMEOUT_S=3 \
    FAKE_REP_SLEEP=60 FAKE_REP_IGNORE_TERM=1 sh "$ROOT/scripts/run_qnx.sh" "$name" config/normal.conf \
    > "$WORK/$name.log" 2>&1 &
SUP=$!
_t=0
until grep -q "serving" "$WORK/runs/$name.monitor.out" 2>/dev/null || [ "$_t" -ge 10 ]; do sleep 1; _t=$((_t + 1)); done
sleep 1
kill -TERM "$SUP" 2>/dev/null       # first signal: cleanup starts, the replay ignores TERM
sleep 1
kill -TERM "$SUP" 2>/dev/null       # second signal while the cleanup waits for the replay
_t=0
while kill -0 "$SUP" 2>/dev/null && [ "$_t" -lt 20 ]; do sleep 1; _t=$((_t + 1)); done
took=$(( $(date +%s) - start ))
got=$(sed -n 's/^status=//p' "$WORK/runs/$name/run_status.txt" 2>/dev/null)
if kill -0 "$SUP" 2>/dev/null; then
    echo "FAIL $name: supervisor still running after ${took}s"; kill -KILL "$SUP"; FAILS=$((FAILS + 1))
elif pgrep -f "$WORK/bin/cg_" > /dev/null; then
    echo "FAIL $name: children left running after the second signal"; cat "$WORK/$name.log"; FAILS=$((FAILS + 1))
elif [ "$got" != "INTERRUPTED" ]; then
    echo "FAIL $name: status=$got (want INTERRUPTED)"; cat "$WORK/$name.log"; FAILS=$((FAILS + 1))
else
    echo "ok   $name: status=$got, children stopped, ${took}s"
fi

# the stuck processes must be gone
if pgrep -f "$WORK/bin/cg_" > /dev/null; then
    echo "FAIL leftover child processes"; pkill -KILL -f "$WORK/bin/cg_"; FAILS=$((FAILS + 1))
fi
[ "$FAILS" -eq 0 ] && echo "run_qnx.sh: all cases passed" && exit 0
exit 1
