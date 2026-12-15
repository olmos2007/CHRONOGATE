#!/bin/sh
# jury_demo.sh - one entry point for a reviewer: check the machine, run one scenario, verify it, open the report.
#
#   scripts/jury_demo.sh --doctor [--mode host|qnx]
#   scripts/jury_demo.sh --mode host --scenario clock_offset [--out DIR]
#   scripts/jury_demo.sh --mode qnx  --scenario clock_offset [--out DIR] [--no-build]
#
# It is a thin wrapper over the existing tools; it adds no new checking logic of its own.
#   host  scripts/reproduce.sh (build with CMake, run the monitor core in virtual time, seal with
#         cg_runcheck, receipt, report, expected verdicts), then re-verifies the receipt.
#         A host run says nothing about QNX timing and is labelled "host" everywhere.
#   qnx   build with qcc (QNX SDP, make -C qnx all), copy the binaries, config/ and scripts/ to a QNX
#         target over SSH, run scripts/run_qnx.sh there (cg_monitor + cg_replay over QNX message
#         passing, supervised, sealed on the target by cg_runcheck), copy the run back, then on this
#         machine: receipt (write and verify), expected verdicts, HTML report and JUnit.
#         Nothing in qnx mode is simulated: without a reachable target it stops with an error.
#
# Scenarios: normal, clock_offset, lost_candidate (config/episodes/) and distributed_nodes, vibration,
# microgrid (config/usecases/); expected verdicts in config/episodes/expected.json.
#
# QNX target settings (environment):
#   QNX_SSH=root@127.0.0.1   QNX_PORT=2222   QNX_KEY=<private key file>   QNX_DIR=/data/cg
#   QNX_RUNS=/tmp/cg_jury    QNX_SSH_OPTS="-c aes128-ctr -o MACs=hmac-sha2-256" (needed by the
#   mkqnximage SSH server with Windows/Git OpenSSH; set QNX_SSH_OPTS="" to drop)
#   QNX_SDP=<SDP directory holding qnxsdp-env.sh> if qcc is not already on PATH
#   VARIANT=gcc_ntox86_64    PYTHON=<python 3.8+>
#
# Output: OUT/<scenario>/... and OUT/<scenario>.jury.log (every command and its output). The last line printed
# is the report path. Exit 0 only if every step that ran passed; 1 if a step failed; 2 for usage or
# a missing prerequisite (the doctor says which and how to fix it).
set -u

ROOT=$(cd "$(dirname "$0")/.." && pwd)
MODE=""
SCENARIO=clock_offset
DOCTOR=0
BUILD_QNX=1
OUT=""
while [ $# -gt 0 ]; do
    case "$1" in
        --doctor) DOCTOR=1 ;;
        --mode) MODE=${2:-}; shift ;;
        --mode=*) MODE=${1#--mode=} ;;
        --scenario) SCENARIO=${2:-}; shift ;;
        --scenario=*) SCENARIO=${1#--scenario=} ;;
        --out) OUT=${2:-}; shift ;;
        --out=*) OUT=${1#--out=} ;;
        --no-build) BUILD_QNX=0 ;;
        -h|--help) sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "jury_demo: unknown argument: $1 (see --help)" >&2; exit 2 ;;
    esac
    shift
done
[ -z "$MODE" ] && [ "$DOCTOR" -eq 1 ] && MODE=host
case "$MODE" in
    host|qnx) ;;
    *) echo "jury_demo: --mode must be host or qnx (see --help)" >&2; exit 2 ;;
esac
case "$SCENARIO" in
    *[!A-Za-z0-9_]*|"") echo "jury_demo: bad scenario name: $SCENARIO" >&2; exit 2 ;;
esac
CONF_REL=config/episodes/$SCENARIO.conf
[ -f "$ROOT/$CONF_REL" ] || CONF_REL=config/usecases/$SCENARIO.conf

QNX_SSH=${QNX_SSH:-root@127.0.0.1}
QNX_PORT=${QNX_PORT:-2222}
QNX_KEY=${QNX_KEY:-}
QNX_DIR=${QNX_DIR:-/data/cg}
QNX_RUNS=${QNX_RUNS:-/tmp/cg_jury}
QNX_SSH_OPTS=${QNX_SSH_OPTS--c aes128-ctr -o MACs=hmac-sha2-256}
VARIANT=${VARIANT:-gcc_ntox86_64}
STAMP=$(date -u +%Y%m%dT%H%M%SZ)

# ---------------------------------------------------------------- helpers
pick_python() {
    for p in ${PYTHON:-} python3 python py; do
        if "$p" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 8) else 1)' >/dev/null 2>&1; then
            echo "$p"; return 0
        fi
    done
    return 1
}
PY=$(pick_python) || PY=""
PYTHONIOENCODING=${PYTHONIOENCODING:-utf-8}; export PYTHONIOENCODING   # the tools print Δ, ±; a Windows console is cp125x

LOG=/dev/null
STEP=0
step() {   # step "description" command...  -> runs it, logs everything, stops the demo on failure
    STEP=$((STEP + 1))
    _desc=$1; shift
    printf '[%d] %s ... ' "$STEP" "$_desc" >&2
    { echo; echo "=== [$STEP] $_desc"; echo "\$ $*"; } >>"$LOG"
    if "$@" >>"$LOG" 2>&1; then
        echo "ok" >&2
    else
        _rc=$?
        echo "FAILED (exit $_rc)" >&2
        echo "jury_demo: step $STEP failed; full log: $LOG" >&2
        tail -n 15 "$LOG" | sed 's/^/    | /' >&2
        exit 1
    fi
}

ssh_target() {
    # shellcheck disable=SC2086
    ssh -q -p "$QNX_PORT" ${QNX_KEY:+-i "$QNX_KEY"} $QNX_SSH_OPTS -o BatchMode=yes -o ConnectTimeout=15 \
        -o StrictHostKeyChecking=accept-new -o LogLevel=ERROR "$QNX_SSH" "$@"
}

ensure_sdp() {
    command -v qcc >/dev/null 2>&1 && return 0
    for d in ${QNX_SDP:-} "$HOME/qnx800" "$HOME/qnx710"; do
        if [ -f "$d/qnxsdp-env.sh" ]; then
            # The same variables as qnxsdp-env.sh, but the SDP's tools go to the END of PATH: on Windows
            # the SDP ships its own grep/sed/tar/sh, which do not understand MSYS paths such as /c/...
            case "$(uname -s)" in
                Linux) QNX_HOST=$d/host/linux/x86_64 ;;
                Darwin) QNX_HOST=$d/host/darwin/x86_64 ;;
                *) QNX_HOST=$d/host/win64/x86_64 ;;
            esac
            QNX_TARGET=$d/target/qnx
            MAKEFLAGS=-I$QNX_TARGET/usr/include
            PATH=$PATH:$QNX_HOST/usr/bin:$d/host/common/bin
            export QNX_HOST QNX_TARGET MAKEFLAGS PATH
            [ -f "$d/license-env.sh" ] && [ -n "${BASH_VERSION:-}" ] && . "$d/license-env.sh"
            command -v qcc >/dev/null 2>&1 && return 0
        fi
    done
    return 1
}

# ---------------------------------------------------------------- doctor
DOC_FAIL=0
check() {   # check "what" "fix hint" command...
    _what=$1; _fix=$2; shift 2
    if "$@" >/dev/null 2>&1; then
        printf '  ok       %s\n' "$_what"
    else
        printf '  MISSING  %s\n           fix: %s\n' "$_what" "$_fix"
        DOC_FAIL=1
    fi
}
info() { printf '  info     %s\n' "$1"; }
has() { command -v "$1"; }
has_cc() { command -v cc || command -v gcc || command -v clang; }
py_ok() { [ -n "$PY" ]; }
free_mb() { df -Pk "$1" 2>/dev/null | awk 'NR==2 { print int($4 / 1024) }'; }
disk_ok() { _f=$(free_mb "$ROOT"); [ -n "$_f" ] && [ "$_f" -ge 200 ]; }
key_ok() { [ -z "$QNX_KEY" ] || [ -r "$QNX_KEY" ]; }
target_ok() { ssh_target 'uname -s' | grep -q QNX; }
target_tar() { ssh_target 'command -v tar'; }
target_space() {
    _k=$(ssh_target "mkdir -p '$QNX_DIR' && df -k '$QNX_DIR'" | awk '$4 ~ /^[0-9]+$/ { k = $4 } END { print k }')
    [ -n "$_k" ] && [ "$_k" -ge 20480 ]
}

doctor() {
    echo "jury_demo doctor (mode $MODE), checkout $(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo '?')"
    check "scenario config $CONF_REL" "use one of: normal clock_offset lost_candidate distributed_nodes vibration microgrid" test -f "$ROOT/$CONF_REL"
    check "python 3.8+ (standard library only)" "install Python 3 and/or set PYTHON=/path/to/python3" py_ok
    check "git" "install git (used for provenance)" has git
    check "200 MB free next to the checkout" "free some disk space" disk_ok
    if [ "$MODE" = host ]; then
        check "cmake" "install CMake 3.16+ (Linux: apt install cmake; macOS: brew install cmake)" has cmake
        check "C11 compiler (cc, gcc or clang)" "install gcc or clang (Linux: apt install build-essential)" has_cc
    else
        check "ssh client" "install OpenSSH client" has ssh
        check "tar" "install tar" has tar
        if [ "$BUILD_QNX" -eq 1 ]; then
            check "QNX SDP (qcc on PATH or QNX_SDP=<dir with qnxsdp-env.sh>)" "install QNX SDP 8.0 and set QNX_SDP" ensure_sdp
            check "make" "QNX SDP ships make; set QNX_SDP so it is on PATH" has make
        else
            check "prebuilt binaries in qnx/build/$VARIANT" "build them: make -C qnx all" test -x "$ROOT/qnx/build/$VARIANT/cg_monitor"
        fi
        check "SSH key ${QNX_KEY:-(ssh default)} readable" "set QNX_KEY to the key given to mkqnximage --ssh-ident" key_ok
        check "QNX target reachable: $QNX_SSH port $QNX_PORT" "start the QEMU target (docs/BUILD_AND_RUN.md section 3) or set QNX_SSH/QNX_PORT" target_ok
        if target_ok >/dev/null 2>&1; then
            check "tar on the target" "add tar to the target image" target_tar
            check "20 MB free in $QNX_DIR on the target" "free space on the target or set QNX_DIR" target_space
            info "target: $(ssh_target 'uname -a' 2>/dev/null)"
        fi
    fi
    if [ "$DOC_FAIL" -eq 0 ]; then
        echo "doctor: ready for --mode $MODE"
        return 0
    fi
    echo "doctor: not ready for --mode $MODE (fix the MISSING items above)"
    return 2
}

if [ "$DOCTOR" -eq 1 ]; then
    doctor
    exit $?
fi

# ---------------------------------------------------------------- run
[ -f "$ROOT/$CONF_REL" ] || { echo "jury_demo: no config for scenario '$SCENARIO'" >&2; exit 2; }
[ -n "$PY" ] || { echo "jury_demo: python 3.8+ not found (run --doctor)" >&2; exit 2; }
OUT=${OUT:-$ROOT/runs/jury/$STAMP-$MODE}
DEST=$OUT/$SCENARIO
if [ -e "$DEST" ]; then
    echo "jury_demo: $DEST exists; results are never overwritten (choose --out)" >&2
    exit 2
fi
mkdir -p "$OUT" || exit 2
OUT=$(cd "$OUT" && pwd)
DEST=$OUT/$SCENARIO
LOG=$OUT/$SCENARIO.jury.log
REV=$(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)
DIRTY=$(git -C "$ROOT" status --porcelain 2>/dev/null | head -1)
{
    echo "jury_demo $MODE $SCENARIO, $STAMP"
    echo "git revision: $REV${DIRTY:+ (working tree has uncommitted changes)}"
} >"$LOG"
echo "jury_demo: mode $MODE, scenario $SCENARIO, revision $(echo "$REV" | cut -c1-12)${DIRTY:+ +local changes}" >&2
START_S=$(date +%s)

verify_and_summarise() {   # verify_and_summarise MODE RUN RECEIPT
    step "re-verify the run against its receipt (tools/run_receipt.py --verify)" \
        "$PY" "$ROOT/tools/run_receipt.py" "$2" --mode "$1" --verify "$3"
    "$PY" - "$2" "$1" <<'PYEOF' >&2
import collections, json, os, sys
sys.path.insert(0, os.path.join(os.environ.get("CG_ROOT", "."), "tools"))
run, mode = sys.argv[1:3]
try:
    import analyze_run, window_card
    cards = window_card.build(analyze_run.load_run(run, mode))
    counts = collections.Counter(c["verdict"] for c in cards)
    print("    verdicts: " + ", ".join(f"{k} {counts.get(k, 0)}" for k in ("PASS", "FAIL", "INDETERMINATE")))
except Exception as e:  # the summary line is a convenience; the checks above are authoritative
    print(f"    verdicts: see the report ({type(e).__name__})")
PYEOF
}

if [ "$MODE" = host ]; then
    for t in cmake "$PY"; do
        command -v "$t" >/dev/null 2>&1 || { echo "jury_demo: $t not found (run --doctor)" >&2; exit 2; }
    done
    step "build, run, seal, receipt, report, expected verdicts (scripts/reproduce.sh $SCENARIO)" \
        env PYTHON="$PY" sh "$ROOT/scripts/reproduce.sh" "$SCENARIO" "$OUT"
    CG_ROOT=$ROOT; export CG_ROOT
    verify_and_summarise host "$DEST/run" "$DEST/receipt.json"
    REPORT=$DEST/report.html
else
    command -v ssh >/dev/null 2>&1 || { echo "jury_demo: ssh not found (run --doctor)" >&2; exit 2; }
    BIN_REL=qnx/build/$VARIANT
    RUN_ID=jury_${SCENARIO}_$STAMP
    if [ "$BUILD_QNX" -eq 1 ]; then
        ensure_sdp || { echo "jury_demo: QNX SDP not found: set QNX_SDP (run --doctor --mode qnx)" >&2; exit 2; }
        step "build for QNX with qcc ($(command -v qcc), make -C qnx all VARIANT=$VARIANT)" \
            make -C "$ROOT/qnx" all VARIANT="$VARIANT"
    fi
    for b in cg_monitor cg_replay cg_runcheck cg_monotime; do
        [ -f "$ROOT/$BIN_REL/$b" ] || { echo "jury_demo: $BIN_REL/$b missing (build first)" >&2; exit 2; }
    done
    reach() { ssh_target 'uname -a' >"$OUT/.uname" && grep -q '^QNX' "$OUT/.uname"; }
    step "reach the QNX target ($QNX_SSH port $QNX_PORT)" reach
    TARGET_UNAME=$(cat "$OUT/.uname"); rm -f "$OUT/.uname"
    case "$TARGET_UNAME" in
        QNX*) echo "    target: $TARGET_UNAME" >&2; echo "target: $TARGET_UNAME" >>"$LOG" ;;
        *) echo "jury_demo: $QNX_SSH:$QNX_PORT is not a reachable QNX target (run --doctor --mode qnx)" >&2; exit 1 ;;
    esac

    # stage the files with LF line endings (a Windows checkout may have CRLF), then one tar over SSH
    STAGE=$OUT/.stage
    mkdir -p "$STAGE/$BIN_REL"
    cp "$ROOT/$BIN_REL/cg_monitor" "$ROOT/$BIN_REL/cg_replay" "$ROOT/$BIN_REL/cg_runcheck" \
        "$ROOT/$BIN_REL/cg_monotime" "$STAGE/$BIN_REL/"
    cp -R "$ROOT/config" "$ROOT/scripts" "$STAGE/"
    find "$STAGE/config" "$STAGE/scripts" -type f -exec sed -i 's/\r$//' {} +
    echo "$REV" >"$STAGE/SOURCE_REV"
    BIN_HASHES=$(cd "$STAGE/$BIN_REL" && "$PY" -c 'import hashlib,sys
for f in sys.argv[1:]: print(f + "=" + hashlib.sha256(open(f, "rb").read()).hexdigest())' cg_monitor cg_replay cg_runcheck)
    echo "$BIN_HASHES" >>"$LOG"
    deploy() { (cd "$STAGE" && tar cf - .) | ssh_target "mkdir -p '$QNX_DIR' && cd '$QNX_DIR' && tar xf - && chmod +x $BIN_REL/* scripts/*.sh"; }
    step "copy binaries, config/ and scripts/ to $QNX_DIR on the target" deploy
    rm -rf "$STAGE"

    run_on_target() {
        ssh_target "cd '$QNX_DIR' && mkdir -p '$QNX_RUNS' && BIN=./$BIN_REL RUNS='$QNX_RUNS' sh scripts/run_qnx.sh '$RUN_ID' '$CONF_REL'"
    }
    step "run on QNX: cg_monitor + cg_replay via MsgSend, supervised and sealed (scripts/run_qnx.sh)" run_on_target
    mkdir -p "$DEST"
    fetch() { ssh_target "cd '$QNX_RUNS' && tar cf - '$RUN_ID'" | (cd "$DEST" && tar xf -) && mv "$DEST/$RUN_ID" "$DEST/run"; }
    step "copy the sealed run back from the target" fetch
    sed 's/^/    /' "$DEST/run/run_status.txt" | head -3 >&2
    step "write the receipt outside the run directory (tools/run_receipt.py)" \
        "$PY" "$ROOT/tools/run_receipt.py" "$DEST/run" --mode qnx --write "$DEST/receipt.json"
    if [ "$BUILD_QNX" -eq 1 ]; then
        CC_DESC="qcc -V$VARIANT ($(qcc -V"$VARIANT" --version 2>&1 | head -1 | tr -s ' \t' ' '))"
    else
        CC_DESC="not rebuilt by this run (--no-build): binaries already in $BIN_REL"
    fi
    "$PY" - "$DEST/provenance.json" "$REV" "${DIRTY:+yes}" "$CONF_REL" "$SCENARIO" "$TARGET_UNAME" \
        "$CC_DESC" "$BIN_HASHES" <<'PYEOF'
import json, sys, datetime
out, rev, dirty, config, name, uname, cc, hashes = sys.argv[1:9]
json.dump({"schema": "chronogate.provenance/1", "git_revision": rev, "git_dirty": bool(dirty),
           "platform": "qnx", "target": uname, "compiler": cc,
           "binaries_sha256": dict(l.split("=", 1) for l in hashes.splitlines() if "=" in l),
           "config": config, "run_id": name, "command": f"scripts/jury_demo.sh --mode qnx --scenario {name}",
           "created_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")},
          open(out, "w"), indent=1)
PYEOF
    step "write the HTML report and JUnit (tools/run_report.py)" \
        "$PY" "$ROOT/tools/run_report.py" "$DEST/run" --mode qnx -o "$DEST/report.html" \
        --receipt "$DEST/receipt.json" --provenance "$DEST/provenance.json" --junit "$DEST/junit.xml"
    if "$PY" -c "import json,sys; sys.exit(0 if sys.argv[1] in json.load(open(sys.argv[2]))['episodes'] else 1)" \
        "$SCENARIO" "$ROOT/config/episodes/expected.json"; then
        step "check the expected verdicts (tools/check_episode.py --mode qnx)" \
            "$PY" "$ROOT/tools/check_episode.py" "$DEST/run" --mode qnx --episode "$SCENARIO"
    fi
    CG_ROOT=$ROOT; export CG_ROOT
    verify_and_summarise qnx "$DEST/run" "$DEST/receipt.json"
    REPORT=$DEST/report.html
fi

echo "jury_demo: all $STEP steps passed in $(( $(date +%s) - START_S )) s; log: $LOG" >&2
echo "$REPORT"
