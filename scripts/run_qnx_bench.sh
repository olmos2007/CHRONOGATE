#!/bin/sh
# run_qnx_bench.sh - benchmark matrix on the QNX target (Swiss-clock P1-12; doc section 7, step 4).
# NOT yet executed on a real target (see docs/target_validation.md, section 6).
#
#   scripts/run_qnx_bench.sh BENCH_ID
#
# Matrix (environment, defaults in brackets):
#   SCENARIOS  [normal demo flood]   normal = config/normal.conf, demo = config/demo.conf,
#                                    flood = config/normal.conf with -x 0 (IPC throughput only:
#                                    no real-time pacing, so its ages mean nothing)
#   BATCHES    [1 8 16 32]           -b N (frames per batch)
#   PERIOD_MS  [20]                  -p (batching period) for batch sizes > 1
#   REPS       [3]                   repetitions of every cell, same config seed
#   LOAD_LABEL [idle]                free text recorded with every run: describe the CPU/IO load
#                                    you applied (the script does not generate load itself)
#   PLATFORM   [unknown]             e.g. "qemu-x86_64" or "rpi4-aarch64": QEMU and hardware
#                                    results must never be mixed
#   ANALYZE    [auto]                1 = run analyze_run.py on COMPLETE runs (needs python3 where
#                                    the script runs), 0 = do it later on the host
# Every cell is one supervised run (scripts/run_qnx.sh) with RUN_ID BENCH_ID-<scenario>-b<N>-r<k>.
# Every run is recorded - failed, TIMEOUT and INTERRUPTED ones too, nothing is dropped:
#   $RUNS/BENCH_ID.index.csv
#     bench_id,run_id,platform,load,scenario,batch,rep,status,end_phase,exit,analysis
# Then tools/bench_summary.py builds $RUNS/BENCH_ID.summary.csv from the verified reports only.
# Exit code: 0 if every cell is COMPLETE and analysed (or ANALYZE=0), 1 otherwise, 2 usage.
set -u

BENCH_ID=${1:-}
if [ -z "$BENCH_ID" ]; then
    echo "usage: $0 BENCH_ID" >&2
    exit 2
fi
case "$BENCH_ID" in
    *[!A-Za-z0-9._-]*) echo "run_qnx_bench: BENCH_ID must use [A-Za-z0-9._-]" >&2; exit 2;;
esac
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
RUNS=${RUNS:-/tmp/chronogate_runs}
SCENARIOS=${SCENARIOS:-normal demo flood}
BATCHES=${BATCHES:-1 8 16 32}
PERIOD_MS=${PERIOD_MS:-20}
REPS=${REPS:-3}
LOAD_LABEL=${LOAD_LABEL:-idle}
PLATFORM=${PLATFORM:-unknown}
ANALYZE=${ANALYZE:-auto}
ANALYSIS_TIMEOUT_S=${ANALYSIS_TIMEOUT_S:-120}
if [ "$ANALYZE" = auto ]; then
    if command -v python3 > /dev/null 2>&1; then ANALYZE=1; else ANALYZE=0; fi
fi
export RUNS

INDEX=$RUNS/$BENCH_ID.index.csv
REPORTS=$RUNS/$BENCH_ID
if [ -e "$INDEX" ] || [ -e "$REPORTS" ]; then
    echo "run_qnx_bench: $BENCH_ID already exists; choose a new BENCH_ID" >&2
    exit 2
fi
mkdir -p "$REPORTS" || exit 2
echo "bench_id,run_id,platform,load,scenario,batch,rep,status,end_phase,exit,analysis" > "$INDEX" || exit 2
# free text must not break the CSV
LOAD_CSV=$(printf '%s' "$LOAD_LABEL" | tr ',\n' ';;')
PLATFORM_CSV=$(printf '%s' "$PLATFORM" | tr ',\n' ';;')

STOP=0
trap 'STOP=1' INT TERM
ALL_OK=1

for scenario in $SCENARIOS; do
    case "$scenario" in
        normal) cfg=config/normal.conf; extra="";;
        demo)   cfg=config/demo.conf;   extra="";;
        flood)  cfg=config/normal.conf; extra="-x 0";;
        *) echo "run_qnx_bench: unknown scenario $scenario" >&2; exit 2;;
    esac
    for batch in $BATCHES; do
        rep=1
        while [ "$rep" -le "$REPS" ]; do
            [ "$STOP" -eq 1 ] && break
            run_id=$BENCH_ID-$scenario-b$batch-r$rep
            if [ "$batch" -gt 1 ]; then period="-p $PERIOD_MS"; else period="-p 0"; fi
            # shellcheck disable=SC2086 # word splitting of the option strings is intended
            sh "$HERE/run_qnx.sh" "$run_id" "$cfg" -b "$batch" $period $extra > "$REPORTS/$run_id.supervisor.out" 2>&1
            rc=$?
            status=$(sed -n 's/^status=//p' "$RUNS/$run_id/run_status.txt" 2>/dev/null)
            phase=$(sed -n 's/^end_phase=//p' "$RUNS/$run_id/run_status.txt" 2>/dev/null)
            [ -z "$status" ] && status=NO_STATUS
            analysis=skipped
            if [ "$status" = COMPLETE ] && [ "$ANALYZE" = 1 ]; then
                if python3 "$ROOT/tools/run_bounded.py" "$ANALYSIS_TIMEOUT_S" python3 "$ROOT/tools/analyze_run.py" "$RUNS/$run_id" --mode qnx --json "$REPORTS/$run_id.json" \
                        > "$REPORTS/$run_id.analysis.out" 2>&1; then
                    analysis=ok
                else
                    case "$?" in 124) analysis=TIMEOUT;; *) analysis=REJECTED;; esac
                fi
            fi
            [ "$status" = COMPLETE ] && [ "$rc" -eq 0 ] || ALL_OK=0
            case "$analysis" in REJECTED|TIMEOUT) ALL_OK=0;; esac
            echo "$BENCH_ID,$run_id,$PLATFORM_CSV,$LOAD_CSV,$scenario,$batch,$rep,$status,${phase:-none},$rc,$analysis" >> "$INDEX"
            echo "run_qnx_bench: $run_id $status ($analysis)"
            rep=$((rep + 1))
        done
    done
done
if [ "$STOP" -eq 1 ]; then
    echo "run_qnx_bench: interrupted; the index lists the runs done so far" >&2
    ALL_OK=0
fi

if [ "$ANALYZE" = 1 ]; then
    python3 "$ROOT/tools/run_bounded.py" "$ANALYSIS_TIMEOUT_S" python3 "$ROOT/tools/bench_summary.py" "$INDEX" "$REPORTS" "$RUNS/$BENCH_ID.summary.csv" || ALL_OK=0
fi
echo "run_qnx_bench: index $INDEX"
[ "$ALL_OK" -eq 1 ] && exit 0
exit 1
