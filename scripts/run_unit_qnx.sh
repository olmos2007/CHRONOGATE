#!/bin/sh
# run_unit_qnx.sh - runs every unit test binary on the QNX target and records its output and exit code.
#
#   scripts/run_unit_qnx.sh        (on the target, from the directory that holds config/)
#
# Environment: BIN=dir with test_* (default qnx/build/gcc_ntox86_64), OUT=result dir (default /tmp/chronogate_unit).
# Result: $OUT/<test>.out (stdout+stderr) and $OUT/summary.txt (uname, one line per test, totals).
# Exit code 0 only if every test exits 0.
set -u
BIN=${BIN:-qnx/build/gcc_ntox86_64}
OUT=${OUT:-/tmp/chronogate_unit}
mkdir -p "$OUT" || exit 2
SUM=$OUT/summary.txt
{
    echo "uname: $(uname -a)"
    echo "date_utc: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    [ -f SOURCE_REV ] && echo "source_rev: $(cat SOURCE_REV)"
} > "$SUM"
pass=0
fail=0
for t in "$BIN"/test_*; do
    [ -x "$t" ] || continue
    n=$(basename "$t")
    s=$(date +%s)
    "$t" > "$OUT/$n.out" 2>&1
    rc=$?
    e=$(date +%s)
    echo "$n exit=$rc elapsed_s=$((e - s))" | tee -a "$SUM"
    if [ "$rc" -eq 0 ]; then pass=$((pass + 1)); else fail=$((fail + 1)); fi
done
echo "passed=$pass failed=$fail" | tee -a "$SUM"
[ "$fail" -eq 0 ]