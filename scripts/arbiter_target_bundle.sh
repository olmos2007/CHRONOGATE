#!/bin/sh
# Prepares the files for the arbiter check on a QNX target (TARGET-PENDING, docs/avionics.md):
#   scripts/arbiter_target_bundle.sh [OUT_DIR] [SEQUENCES]
# OUT_DIR (default runs/arbiter_target) receives arbiter.conf, target_check.sh, frames.csv and the
# reference answers expected.csv. Copy it next to the binaries of `make -C qnx/cg_arbiter`, run
# `sh target_check.sh` on the target, copy rm.out and host.out back and run
#   python3 tests/tools/test_arbiter_formal.py check OUT_DIR/expected.csv OUT_DIR/rm.out
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-runs/arbiter_target}
SEQ=${2:-100}
mkdir -p "$OUT"
cp "$ROOT/config/avionics/arbiter.conf" "$ROOT/qnx/cg_arbiter/target_check.sh" "$OUT/"
python3 "$ROOT/tests/tools/test_arbiter_formal.py" frames "$ROOT/config/avionics/arbiter.conf" "$OUT" "$SEQ"
echo "bundle ready: $OUT"
