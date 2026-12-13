#!/bin/sh
# avionics.sh - the avionics demonstrations from a clean checkout to one report (host, Linux/macOS).
#
#   scripts/avionics.sh [OUT_DIR]
#
#   1. build cg_host_sim, cg_runcheck and cg_arbiter_host (Release, CMake) into build-repro/ unless there;
#   2. run config/avionics/autopilot.conf and twin.conf through the monitor core (virtual time), seal each
#      run with cg_runcheck and publish its receipt OUTSIDE the run directory;
#   3. check the arbiter's declared envelope (config/avionics/arbiter.conf);
#   4. fly the autopilot scenario three ways (no arbiter, arbiter without evidence, arbiter with the
#      verdicts) and run the engine twin two ways (latest values, PASS windows only): tools/avionics_sim.py;
#   5. write one self-contained HTML report (tools/avionics_report.py);
#   6. check the results stated in advance (tools/check_avionics.py --strict-counts).
# Output: OUT_DIR/{autopilot,twin}/{run/,receipt.json}, OUT_DIR/*.json, OUT_DIR/report.html; the last line
# printed is the report path. Exit 0 only if every step passed and the results are as expected.
# Synthetic physics, virtual time: nothing here says anything about a real aircraft or a QNX target.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$ROOT/runs/avionics}
BUILD=${BUILD:-$ROOT/build-repro}
PY=${PYTHON:-python3}

for tool in cmake "$PY"; do
    command -v "$tool" >/dev/null 2>&1 || { echo "avionics: $tool not found" >&2; exit 2; }
done
if [ ! -x "$BUILD/cg_host_sim" ] || [ ! -x "$BUILD/cg_runcheck" ] || [ ! -x "$BUILD/cg_arbiter_host" ]; then
    echo "avionics: building into $BUILD" >&2
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DCG_SANITIZE=OFF >/dev/null
    cmake --build "$BUILD" --target cg_host_sim cg_runcheck cg_arbiter_host >/dev/null
fi
if [ -e "$OUT" ]; then
    echo "avionics: $OUT exists; remove it or choose another OUT_DIR (results are never overwritten)" >&2
    exit 2
fi
mkdir -p "$OUT"

for name in autopilot twin; do
    d=$OUT/$name
    mkdir -p "$d"
    echo "avionics: running config/avionics/$name.conf" >&2
    "$BUILD/cg_host_sim" -c "$ROOT/config/avionics/$name.conf" -o "$d/run" -r "avionics_$name" >"$d/host_sim.out" 2>&1
    "$BUILD/cg_runcheck" "$d/run" --host >"$d/runcheck.out" 2>&1 || { cat "$d/runcheck.out" >&2; exit 1; }
    "$PY" "$ROOT/tools/run_receipt.py" "$d/run" --mode host --write "$d/receipt.json" >/dev/null
done

"$BUILD/cg_arbiter_host" -c "$ROOT/config/avionics/arbiter.conf" --check-config >&2
"$PY" "$ROOT/tools/avionics_sim.py" autopilot "$OUT/autopilot/run" --arbiter "$BUILD/cg_arbiter_host" \
    --arbiter-config "$ROOT/config/avionics/arbiter.conf" -o "$OUT/autopilot.json" >/dev/null
"$PY" "$ROOT/tools/avionics_sim.py" twin "$OUT/twin/run" -o "$OUT/twin.json" >/dev/null
"$PY" - "$OUT/autopilot/run/windows.csv" "$OUT/lane_counts.json" <<'PYEOF'
import csv, json, sys
counts = {"lane_A": {}, "lane_B": {}}
for r in csv.DictReader(open(sys.argv[1])):
    lane = counts["lane_A" if r["group_id"] == "1" else "lane_B"]
    lane[r["verdict"]] = lane.get(r["verdict"], 0) + 1
json.dump(counts, open(sys.argv[2], "w"))
PYEOF
"$PY" "$ROOT/tools/avionics_report.py" --autopilot "$OUT/autopilot.json" --twin "$OUT/twin.json" \
    -o "$OUT/report.html" >/dev/null
"$PY" "$ROOT/tools/check_avionics.py" --autopilot "$OUT/autopilot.json" --twin "$OUT/twin.json" \
    --lane-counts "$OUT/lane_counts.json" --strict-counts >&2
echo "$OUT/report.html"
