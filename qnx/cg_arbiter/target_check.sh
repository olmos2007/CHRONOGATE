#!/bin/sh
# Runs on the QNX target (TARGET-PENDING: not yet run). From a directory that holds cg_arbiter_rm,
# cg_arbiter_client, cg_arbiter_host, arbiter.conf and frames.csv:
#
#   sh target_check.sh
#
# 1. the line process answers frames.csv            -> host.out
# 2. the resource manager answers the same frames   -> rm.out   (frame time from the request)
# 3. both must be identical; copy host.out, rm.out and rm_summary.json back and compare each with the
#    reference answers on the host:  test_arbiter_formal.py check expected.csv rm.out
# The client also prints the slowest frame the resource manager measured with CLOCK_MONOTONIC.
set -u
BIN=${BIN:-.}
DEV=${DEV:-/dev/cg_arbiter_check}

"$BIN/cg_arbiter_host" -c arbiter.conf < frames.csv > host.out
rc=$?
[ "$rc" -le 1 ] || { echo "cg_arbiter_host failed ($rc)"; exit 1; }

"$BIN/cg_arbiter_rm" -c arbiter.conf -n "$DEV" -T request --allow-reset &
RM=$!
n=0
while [ ! -e "$DEV" ] && [ "$n" -lt 50 ]; do sleep 1; n=$((n + 1)); done
[ -e "$DEV" ] || { echo "resource manager did not appear at $DEV"; kill "$RM" 2>/dev/null; exit 1; }

"$BIN/cg_arbiter_client" -d "$DEV" --reset --summary rm_summary.json < frames.csv > rm.out
rc=$?
kill "$RM" 2>/dev/null
[ "$rc" -le 1 ] || { echo "cg_arbiter_client failed ($rc)"; exit 1; }

if command -v cmp >/dev/null 2>&1; then
    cmp -s host.out rm.out
    same=$?
else
    [ "$(cksum < host.out)" = "$(cksum < rm.out)" ]
    same=$?
fi
if [ "$same" -eq 0 ]; then
    echo "ARBITER TARGET CHECK: resource manager and line process agree on $(wc -l < rm.out) frames"
else
    echo "ARBITER TARGET CHECK: DIFFERENT answers (see host.out, rm.out)"
    exit 1
fi
