#!/bin/sh
# run_episodes_qnx.sh - the three demonstration episodes and the use cases on the QNX target (QEMU or board).
# First executed on a QNX 8.0 x86_64 QEMU target on 2026-12-13 (docs/qnx_qemu_run.md).
#
#   scripts/run_episodes_qnx.sh            (on the target, from the directory holding config/ and scripts/)
#
# Runs normal, clock_offset, lost_candidate and the use cases (config/usecases/) through scripts/run_qnx.sh (cg_monitor + cg_replay over
# native message passing, supervised, sealed by cg_runcheck). Results: $RUNS/<episode>/ with
# run_status.txt, plus $RUNS/episodes_target.txt (uname, binaries' sha256, exit codes).
# Then, on the host, after copying $RUNS back:
#   for e in normal clock_offset lost_candidate distributed_nodes vibration microgrid; do
#     python3 tools/run_receipt.py RUNS/$e --mode qnx --write RUNS/$e.receipt.json
#     python3 tools/check_episode.py RUNS/$e --mode qnx --episode $e
#     python3 tools/run_report.py RUNS/$e --mode qnx -o RUNS/$e.report.html --receipt RUNS/$e.receipt.json
#   done
# Environment as for run_qnx.sh (BIN, RUNS).
set -u
BIN=${BIN:-qnx/build/gcc_ntox86_64}
RUNS=${RUNS:-/tmp/chronogate_runs}
export BIN RUNS
mkdir -p "$RUNS"
INFO=$RUNS/episodes_target.txt
{
    echo "uname: $(uname -a)"
    for b in cg_monitor cg_replay cg_runcheck; do
        if command -v sha256sum >/dev/null 2>&1; then echo "sha256 $b: $(sha256sum "$BIN/$b" | cut -d' ' -f1)"; fi
    done
} >"$INFO"
rc=0
USECASES="distributed_nodes vibration microgrid"
for e in normal clock_offset lost_candidate $USECASES; do
    conf=config/episodes/$e.conf
    [ -f "$conf" ] || conf=config/usecases/$e.conf
    scripts/run_qnx.sh "$e" "$conf"
    r=$?
    echo "episode $e: run_qnx.sh exit $r ($(cat "$RUNS/$e/run_status.txt" 2>/dev/null | head -1))" | tee -a "$INFO"
    [ $r -eq 0 ] || rc=1
done
exit $rc
