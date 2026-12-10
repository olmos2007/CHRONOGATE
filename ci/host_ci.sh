#!/bin/sh
# Host CI: what can be proven without a QNX SDP. Exits non-zero on the first failure.
#   1. Debug + AddressSanitizer + UBSan (halt on first diagnostic), all tests incl. the slow script test
#   2. Release without sanitizers (the configuration closest to the target build)
#   3. clang, if installed (different warnings, different optimiser)
# It does NOT build or run anything for QNX: see docs/target_validation.md.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
JOBS=${JOBS:-4}
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
export ASAN_OPTIONS=halt_on_error=1:detect_leaks=1

echo "== host CI ($(uname -sm)), $(cmake --version | head -1)"
echo "== sources: $(git rev-parse --short HEAD 2>/dev/null || echo 'no git')"

echo "== 1/3 Debug + ASan + UBSan"
cmake -S . -B build/ci-asan -DCMAKE_BUILD_TYPE=Debug -DCG_SANITIZE=ON > /dev/null
cmake --build build/ci-asan -j "$JOBS"
ctest --test-dir build/ci-asan --output-on-failure --timeout 150

echo "== 2/3 Release, no sanitizers"
cmake -S . -B build/ci-release -DCMAKE_BUILD_TYPE=Release -DCG_SANITIZE=OFF > /dev/null
cmake --build build/ci-release -j "$JOBS"
ctest --test-dir build/ci-release --output-on-failure --timeout 150 -LE slow

if command -v clang > /dev/null 2>&1; then
    echo "== 3/3 clang"
    # sanitizers off: not every clang install ships its sanitizer runtimes
    CC=clang cmake -S . -B build/ci-clang -DCMAKE_BUILD_TYPE=Debug -DCG_SANITIZE=OFF > /dev/null
    cmake --build build/ci-clang -j "$JOBS"
    ctest --test-dir build/ci-clang --output-on-failure --timeout 150 -LE slow
else
    echo "== 3/3 clang not installed, skipped"
fi
echo "== host CI passed"
