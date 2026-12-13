#!/bin/sh
# overhead.sh - observation overhead matrix on this machine (host). QEMU and boards: run the same
# binary there and keep the results apart (the PLATFORM label goes into every line).
#
#   scripts/overhead.sh BUILD_DIR OUT.md [N] [REPEATS]
#
# For each background load (0 and one busy process per CPU) and recording setting (counted only;
# recorded with the ring drained every 1, 256, 2048 and 4096 batches) runs ci/overhead.c REPEATS times
# on N batches and writes one table row per run: measured-path latency (ingest + tick, ring copy
# included), drain time, records written and dropped, peak RSS.
set -eu
BUILD=$1
OUT=$2
N=${3:-200000}
REP=${4:-3}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PLATFORM=${PLATFORM:-$(uname -sm)}
TMP=$(mktemp -d)
trap 'kill $HOGS 2>/dev/null || true; rm -rf "$TMP"' EXIT INT TERM
HOGS=""
cc -O2 -std=c11 -I"$ROOT/include" -I"$ROOT/tests/unit" "$ROOT/ci/overhead.c" "$BUILD/libcg_core.a" -lm -o "$TMP/overhead"
CPUS=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
{
    echo "| platform | load | recording | drain every | p50 ns | p99 ns | p99.9 ns | max ns | drain p50 ns | drain max ns | records | dropped | peak RSS KiB |"
    echo "|---|---|---|---|---|---|---|---|---|---|---|---|---|"
} >"$OUT"
for load in 0 "$CPUS"; do
    HOGS=""
    i=0
    while [ "$i" -lt "$load" ]; do
        sh -c 'while :; do :; done' &
        HOGS="$HOGS $!"
        i=$((i + 1))
    done
    for setting in "0 1" "1 1" "1 256" "1 2048" "1 4096"; do
        set -- $setting
        r=0
        while [ "$r" -lt "$REP" ]; do
            mkdir -p "$TMP/run"
            line=$("$TMP/overhead" "$1" "$N" "$2" "$TMP/run")
            echo "$line" | awk -v p="$PLATFORM" -v l="$load busy" '{
                for (i = 2; i <= NF; i++) { split($i, kv, "="); v[kv[1]] = kv[2] }
                printf "| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n", p, l, v["mode"],
                       (v["mode"] == "counted" ? "-" : v["drain_every"]), v["p50_ns"], v["p99_ns"], v["p999_ns"], v["max_ns"],
                       v["drain_p50_ns"], v["drain_max_ns"], v["records"], v["dropped"], v["peak_rss_kib"] }' >>"$OUT"
            rm -rf "$TMP/run"
            r=$((r + 1))
        done
    done
    [ -n "$HOGS" ] && kill $HOGS 2>/dev/null || true
    HOGS=""
done
echo "$OUT"
