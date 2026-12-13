#!/bin/sh
# reproduce.sh - one command from a clean checkout to a verified run and its report (host, Linux/macOS).
#
#   scripts/reproduce.sh [EPISODE|CONFIG|all|usecases] [OUT_DIR]
#
# EPISODE is one of config/episodes/expected.json: a demonstration episode (normal, clock_offset,
# lost_candidate; default clock_offset, config in config/episodes/) or a use case (config in
# config/usecases/, docs/usecases.md), or a path to any config file. `all` runs the three demonstration
# episodes, `usecases` the use cases. Steps:
#   1. build cg_host_sim and cg_runcheck (Release, CMake) into build-repro/ unless already there;
#   2. run the scenario through the monitor core (virtual time), seal it with cg_runcheck;
#   3. publish the receipt OUTSIDE the run directory (tools/run_receipt.py, never overwritten);
#   4. record provenance (git revision and state, compiler, build type, command, UTC time);
#   5. write the self-contained HTML report and JUnit XML (tools/run_report.py);
#   6. for an episode, check the expected verdicts of config/episodes/expected.json.
# Output: OUT_DIR/<name>/{run/, receipt.json, provenance.json, report.html, junit.xml}; the last line
# printed is the report path. Exit 0 only if every step passed (and the episode is as expected).
# Needs: cmake, a C11 compiler, python3 (standard library only). Host runs say nothing about QNX timing;
# for the target see scripts/run_episodes_qnx.sh.
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WHAT=${1:-clock_offset}
OUT=${2:-$ROOT/runs/repro}
BUILD=${BUILD:-$ROOT/build-repro}
PY=${PYTHON:-python3}
USECASES="distributed_nodes vibration microgrid"

if [ "$WHAT" = all ] || [ "$WHAT" = usecases ]; then
    rc=0
    LIST="normal clock_offset lost_candidate"
    [ "$WHAT" = usecases ] && LIST="$USECASES"
    for e in $LIST; do
        "$0" "$e" "$OUT" || rc=1
    done
    exit $rc
fi

case "$WHAT" in
    */*|*.conf) CONFIG=$WHAT; NAME=$(basename "$WHAT" .conf); EPISODE="" ;;
    *) CONFIG=$ROOT/config/episodes/$WHAT.conf; NAME=$WHAT; EPISODE=$WHAT
       [ -f "$CONFIG" ] || CONFIG=$ROOT/config/usecases/$WHAT.conf ;;
esac
[ -f "$CONFIG" ] || { echo "reproduce: no such config: $CONFIG" >&2; exit 2; }
for tool in cmake "$PY"; do
    command -v "$tool" >/dev/null 2>&1 || { echo "reproduce: $tool not found" >&2; exit 2; }
done

if [ ! -x "$BUILD/cg_host_sim" ] || [ ! -x "$BUILD/cg_runcheck" ]; then
    echo "reproduce: building into $BUILD" >&2
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DCG_SANITIZE=OFF >/dev/null
    cmake --build "$BUILD" --target cg_host_sim cg_runcheck >/dev/null
fi

DEST=$OUT/$NAME
if [ -e "$DEST" ]; then
    echo "reproduce: $DEST exists; remove it or choose another OUT_DIR (results are never overwritten)" >&2
    exit 2
fi
mkdir -p "$DEST"
RUN=$DEST/run

echo "reproduce: running $CONFIG" >&2
"$BUILD/cg_host_sim" -c "$CONFIG" -o "$RUN" -r "$NAME" >"$DEST/host_sim.out" 2>&1
"$BUILD/cg_runcheck" "$RUN" --host >"$DEST/runcheck.out" 2>&1 || { cat "$DEST/runcheck.out" >&2; exit 1; }
"$PY" "$ROOT/tools/run_receipt.py" "$RUN" --mode host --write "$DEST/receipt.json" >/dev/null

REV=$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)
DIRTY=$(git -C "$ROOT" status --porcelain 2>/dev/null | head -1)
CC_VER=$(grep -m1 '^CMAKE_C_COMPILER:' "$BUILD/CMakeCache.txt" 2>/dev/null | cut -d= -f2)
"$PY" - "$DEST/provenance.json" "$REV" "${DIRTY:+yes}" "$CC_VER" "$CONFIG" "$NAME" <<'PYEOF'
import json, sys, datetime, subprocess
out, rev, dirty, cc, config, name = sys.argv[1:7]
try:
    ver = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.splitlines()[0]
except Exception:
    ver = cc
json.dump({"schema": "chronogate.provenance/1", "git_revision": rev, "git_dirty": bool(dirty),
           "build_type": "Release", "compiler": ver, "config": config, "run_id": name,
           "command": f"scripts/reproduce.sh {name}",
           "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")},
          open(out, "w"), indent=1)
PYEOF

"$PY" "$ROOT/tools/run_report.py" "$RUN" --mode host -o "$DEST/report.html" --receipt "$DEST/receipt.json" \
    --provenance "$DEST/provenance.json" --junit "$DEST/junit.xml" >/dev/null
if [ -n "$EPISODE" ]; then
    "$PY" "$ROOT/tools/check_episode.py" "$RUN" --mode host --episode "$EPISODE" >&2
fi
echo "$DEST/report.html"
