#!/bin/sh
# Host test of scripts/run_qnx_bench.sh with stand-in programs (NOT QNX behaviour): every cell of
# the matrix is run under the supervisor and recorded, failures included; the summary contains
# every run and takes metrics only from verified reports (stand-ins produce none).
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK=${1:-/tmp/cg_bench_test}
rm -rf "$WORK"; mkdir -p "$WORK/bin"
FAILS=0

cat > "$WORK/bin/cg_monitor" <<'S'
#!/bin/sh
while [ $# -gt 0 ]; do case "$1" in -o) DIR=$2; shift;; esac; shift; done
mkdir -p "$DIR"
trap 'exit 0' TERM; echo serving; while :; do sleep 1; done
S
cat > "$WORK/bin/cg_replay" <<'S'
#!/bin/sh
echo "$*" >> "$ARGS_LOG"
case " $* " in *" -b 8 "*) exit 1;; esac
exit 0
S
cat > "$WORK/bin/cg_runcheck" <<'S'
#!/bin/sh
exit 0
S
chmod +x "$WORK/bin/"*

cd "$ROOT" || exit 1
env BIN="$WORK/bin" RUNS="$WORK/runs" ARGS_LOG="$WORK/replay_args.txt" START_TIMEOUT_S=3 REPLAY_TIMEOUT_S=5 \
    STOP_TIMEOUT_S=3 SCENARIOS="normal flood" BATCHES="1 8" REPS=2 PLATFORM="stand-in,host" LOAD_LABEL=idle ANALYZE=1 \
    sh scripts/run_qnx_bench.sh tb > "$WORK/bench.log" 2>&1
rc=$?

check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; FAILS=$((FAILS + 1)); fi; }
INDEX=$WORK/runs/tb.index.csv
SUMMARY=$WORK/runs/tb.summary.csv
check "exit 1: not every cell is COMPLETE and analysed" '[ "$rc" = 1 ]'
check "index has every cell (2 scenarios x 2 batch sizes x 2 reps)" '[ "$(($(wc -l < "$INDEX") - 1))" = 8 ]'
check "failed cells are recorded, not dropped" '[ "$(grep -c ",8,[12],INCOMPLETE," "$INDEX")" = 4 ]'
check "COMPLETE stand-in runs are analysed and REJECTED (no real artefacts)" '[ "$(grep -c ",COMPLETE,.*,REJECTED$" "$INDEX")" = 4 ]'
check "free text is CSV-safe" '! grep -q "stand-in,host" "$INDEX" && grep -q "stand-in;host" "$INDEX"'
check "flood runs use -x 0" '[ "$(grep -c -- "-x 0" "$WORK/replay_args.txt")" = 4 ]'
check "batch 8 uses the batching period" '[ "$(grep -c -- "-b 8 -p 20" "$WORK/replay_args.txt")" = 4 ]'
check "summary lists every run" '[ "$(($(wc -l < "$SUMMARY") - 1))" = 8 ]'
check "no metrics from unverified runs" '! grep -q ",1,[^,]*,[0-9]" "$SUMMARY" && [ "$(cut -d, -f9 "$SUMMARY" | grep -c "^1$")" = 0 ]'
check "a second bench with the same id is refused" 'env BIN="$WORK/bin" RUNS="$WORK/runs" sh scripts/run_qnx_bench.sh tb > /dev/null 2>&1; [ $? = 2 ]'
if pgrep -f "$WORK/bin/cg_" > /dev/null; then echo "FAIL leftover child processes"; pkill -KILL -f "$WORK/bin/cg_"; FAILS=$((FAILS + 1)); fi
[ "$FAILS" -eq 0 ] && echo "run_qnx_bench.sh: all cases passed" && exit 0
cat "$WORK/bench.log"
exit 1
