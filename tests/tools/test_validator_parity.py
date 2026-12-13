#!/usr/bin/env python3
"""B4 / S32-03: one validation contract, two independent implementations (docs/validation_contract.md).

    test_validator_parity.py SIM RUNCHECK WORK

An UNSEALED host run is copied and one value is changed per case: a non-canonical integer, a wrong
JSON type, a duplicated correlation key, a window status that contradicts the sealed group contract.
Then, on separate copies:
  * C      - `cg_runcheck DIR --host` must decide whether to seal (exit 0 = COMPLETE, 1 = refused);
  * Python - the harness writes its own COMPLETE manifest (sha256, bytes, rows) for the mutated
             files, so `analyze_run.py --mode host` judges the content without relying on C.
Both verdicts must agree with the expected one. The untouched copy must be accepted by both.
The streaming verifier (tools/stream_verify.py, D3) reads the Python copy and must give the same verdict.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ANALYZE = [sys.executable, os.path.join(ROOT, "tools", "analyze_run.py")]
STREAM = [sys.executable, os.path.join(ROOT, "tools", "stream_verify.py")]
CSV_ROWS = ("events.csv", "batches.csv", "windows.csv")
FILES = ("config.conf", "scenario.csv", "events.csv", "batches.csv", "windows.csv",
         "server_summary.json", "client_summary.json")
failures = 0


def run(args):
    return subprocess.run(args, capture_output=True, text=True, cwd=ROOT)


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + detail.strip().replace("\n", "\n     "))


def read_lines(d, name):
    with open(os.path.join(d, name), encoding="utf-8") as fh:
        return fh.read().split("\n")


def write_lines(d, name, lines):
    with open(os.path.join(d, name), "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines))


def set_cell(d, name, column, value, where=None, nth=0):
    """Sets `column` of the nth data row matching `where(cells, header)` (default: the first row)."""
    lines = read_lines(d, name)
    header = lines[0].split(",")
    col = header.index(column)
    hits = 0
    for i in range(1, len(lines)):
        cells = lines[i].split(",")
        if len(cells) != len(header) or (where is not None and not where(cells, header)):
            continue
        if hits == nth:
            cells[col] = value
            lines[i] = ",".join(cells)
            write_lines(d, name, lines)
            return cells
        hits += 1
    raise AssertionError(f"no row in {name} for {column}")


def col_is(column, value):
    return lambda cells, header: cells[header.index(column)] == value


def rehash_scenario(d):
    """Keeps the client summary's scenario_sha256 in step so a type error, not the hash, is judged."""
    with open(os.path.join(d, "scenario.csv"), "rb") as fh:
        h = hashlib.sha256(fh.read()).hexdigest()
    edit_json_text(d, "client_summary.json", r'"scenario_sha256": "[0-9a-f]+"', f'"scenario_sha256": "{h}"')


def edit_json_text(d, name, pattern, replacement):
    """Text-level edit so that values JSON libraries would normalise (01, 1.0, -0) reach the validators."""
    path = os.path.join(d, name)
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    new, n = re.subn(pattern, replacement, text, count=1)
    assert n == 1, (name, pattern)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(new)


def json_value(name, key, literal):
    return lambda d: edit_json_text(d, name, rf'"{key}": [^,\n]+', f'"{key}": {literal}')


def drop_json_key(name, key):
    return lambda d: edit_json_text(d, name, rf'\n  "{key}": [^,\n]+,', "")


def csv_value(name, column, value, where=None):
    return lambda d: set_cell(d, name, column, value, where)


def scenario_value(column, value):
    def act(d):
        set_cell(d, "scenario.csv", column, value)
        rehash_scenario(d)
    return act


def dup_request_key(d):
    lines = read_lines(d, "batches.csv")
    header = lines[0].split(",")
    a, b = lines[1].split(","), lines[2].split(",")
    for c in ("request_id", "attempt"):
        b[header.index(c)] = a[header.index(c)]
    lines[2] = ",".join(b)
    write_lines(d, "batches.csv", lines)


def window_and_event(status, edits, event_value=None):
    """Changes fields of the first window with `status` and, when given, the value of its outcome event,
    so that only the S32-02 rule (status against the sealed config) is left to object."""
    def act(d):
        lines = read_lines(d, "windows.csv")
        header = lines[0].split(",")
        for i in range(1, len(lines)):
            cells = lines[i].split(",")
            if len(cells) == len(header) and cells[header.index("status")] == status:
                for k, v in edits.items():
                    cells[header.index(k)] = v
                lines[i] = ",".join(cells)
                key = (cells[1], cells[2], cells[3])
                break
        else:
            raise AssertionError("no window with status " + status)
        write_lines(d, "windows.csv", lines)
        if event_value is not None:
            ev = read_lines(d, "events.csv")
            eh = ev[0].split(",")
            for i in range(1, len(ev)):
                c = ev[i].split(",")
                if len(c) == len(eh) and (c[1], c[5], c[17]) == key and c[3] in ("ALIGN_OK", "SKEW_EXCEEDED"):
                    c[16] = event_value
                    ev[i] = ",".join(c)
                    break
            write_lines(d, "events.csv", ev)
    return act


def member_rows(lines, header):
    """Indexes of the WINDOW_MEMBER rows of the first ALIGN_OK window, and of its outcome row."""
    t, wid = header.index("event_type"), header.index("window_id")
    cells = [ln.split(",") if ln.count(",") == len(header) - 1 else [""] * len(header) for ln in lines]
    outcome = next(i for i in range(1, len(lines)) if cells[i][t] == "ALIGN_OK")
    w = cells[outcome][wid]
    rows = [i for i in range(1, len(lines)) if cells[i][t] == "WINDOW_MEMBER" and cells[i][wid] == w]
    return rows, outcome


def member_edit(column, change, nth=1):
    """Edits a WINDOW_MEMBER row of the first ALIGN_OK window (nth 0 = the reference, 1 = first member)."""
    def act(d):
        lines = read_lines(d, "events.csv")
        header = lines[0].split(",")
        rows, _ = member_rows(lines, header)
        cells = lines[rows[nth]].split(",")
        cells[header.index(column)] = change(cells[header.index(column)])
        lines[rows[nth]] = ",".join(cells)
        write_lines(d, "events.csv", lines)
    return act


def member_after_outcome(d):
    lines = read_lines(d, "events.csv")
    rows, outcome = member_rows(lines, lines[0].split(","))
    moved = lines.pop(rows[-1])
    lines.insert(outcome, moved)      # the outcome row moved up by one: the member now follows it
    write_lines(d, "events.csv", lines)


def harness_manifest(d, run_id):
    m = {"schema": "chronogate.run_manifest/2", "run_id": run_id, "mode": "host", "status": "COMPLETE", "reasons": []}
    for name in FILES:
        with open(os.path.join(d, name), "rb") as fh:
            blob = fh.read()
        m[f"file.{name}.bytes"] = len(blob)
        m[f"file.{name}.sha256"] = hashlib.sha256(blob).hexdigest()
        if name in CSV_ROWS:
            m[f"file.{name}.rows"] = max(blob.count(b"\n") - 1, 0)
    with open(os.path.join(d, "manifest.json"), "w", encoding="utf-8") as fh:
        json.dump(m, fh, indent=2)


U64_OVER = str(2**64)
S32_02 = "status contradicts"
CASES = [
    # name, action, expected accept, required message (both validators) or None
    ("untouched run", None, True, None),
    # C1: canonical unsigned integers
    ("events.sequence ' 1'", csv_value("events.csv", "sequence", " 1"), False, None),
    ("events.sequence '+1'", csv_value("events.csv", "sequence", "+1"), False, None),
    ("events.sequence '01'", csv_value("events.csv", "sequence", "01"), False, None),
    ("events.sequence '1.0'", csv_value("events.csv", "sequence", "1.0"), False, None),
    ("events.sequence '-1'", csv_value("events.csv", "sequence", "-1"), False, None),
    ("events.sequence ''", csv_value("events.csv", "sequence", ""), False, None),
    ("events.sequence 2^64", csv_value("events.csv", "sequence", U64_OVER), False, None),
    ("events.capture_ns '00'", csv_value("events.csv", "capture_ns", "00"), False, None),
    ("events.map_valid '2'", csv_value("events.csv", "map_valid", "2"), False, None),
    ("events.event_type 'accept'", csv_value("events.csv", "event_type", "accept"), False, None),
    ("events.close_reason 'READY ' on a window event",
     csv_value("events.csv", "close_reason", "READY ", col_is("event_type", "ALIGN_OK")), False, None),
    # C1: canonical signed integers
    ("events.age_ns '+5'", csv_value("events.csv", "age_ns", "+5", lambda c, h: c[h.index("age_ns")] != ""), False, None),
    ("events.age_ns '-0'", csv_value("events.csv", "age_ns", "-0", lambda c, h: c[h.index("age_ns")] != ""), False, None),
    ("events.age_ns 2^63", csv_value("events.csv", "age_ns", str(2**63), lambda c, h: c[h.index("age_ns")] != ""), False, None),
    ("scenario.capture_offset_ns '-01'", scenario_value("capture_offset_ns", "-01"), False, None),
    ("scenario.sequence '1.0'", scenario_value("sequence", "1.0"), False, None),
    ("scenario.fault_id ''", scenario_value("fault_id", ""), False, None),
    ("windows.matched '02'", csv_value("windows.csv", "matched", "02"), False, None),
    ("windows.status 'READY'", csv_value("windows.csv", "status", "READY"), False, None),
    ("windows.evidence_flags '-0'", csv_value("windows.csv", "evidence_flags", "-0"), False, None),
    ("windows.skew_upper_ns 2^64", csv_value("windows.csv", "skew_upper_ns", U64_OVER), False, None),
    ("batches.core_ns ' 7'", csv_value("batches.csv", "core_ns", " 7"), False, None),
    # C2: correlation key
    ("batches.attempt 0", csv_value("batches.csv", "attempt", "0"), False, None),
    ("batches duplicate (request_id, attempt)", dup_request_key, False, None),
    # J1: canonical JSON integers
    ("server frames_accepted 1588.0", json_value("server_summary.json", "frames_accepted", "1588.0"), False, None),
    ("server frames_accepted 1.588e3", json_value("server_summary.json", "frames_accepted", "1.588e3"), False, None),
    ("server ledger_merges -0", json_value("server_summary.json", "ledger_merges", "-0"), False, None),
    ("server log_events_dropped -1", json_value("server_summary.json", "log_events_dropped", "-1"), False, None),
    ("server busy_batches 2^64", json_value("server_summary.json", "busy_batches", U64_OVER), False, None),
    ("client retry_attempts 00", json_value("client_summary.json", "retry_attempts", "00"), False, None),
    # R32-02: retries are sent attempts, BUSY replies received replies
    ("client retry_attempts > busy_replies", json_value("client_summary.json", "retry_attempts", "1"), False, "inconsistent"),
    ("client failed_operations 1 on a COMPLETE client", json_value("client_summary.json", "failed_operations", "1"),
     False, "skipped or failed"),
    ("client outcome INCOMPLETE on a COMPLETE client", json_value("client_summary.json", "outcome", '"INCOMPLETE"'),
     False, "automaton outcome"),
    ("client busy_replies without retry or drop", json_value("client_summary.json", "busy_replies", "1"), False,
     "busy_replies != retry_attempts + dropped_batches"),
    # J2: required counters are integers, identity fields are strings
    ("server frames_accepted \"1588\"", json_value("server_summary.json", "frames_accepted", '"1588"'), False, None),
    ("server samples_evicted null", json_value("server_summary.json", "samples_evicted", "null"), False, None),
    ("server samples_evicted true", json_value("server_summary.json", "samples_evicted", "true"), False, None),
    ("server samples_lost_CONTRACT missing", drop_json_key("server_summary.json", "samples_lost_CONTRACT"), False, None),
    ("client dropped_batches missing", drop_json_key("client_summary.json", "dropped_batches"), False, None),
    ("server mode [\"host\"]", json_value("server_summary.json", "mode", '["host"]'), False, None),
    ("client config_digest 1", json_value("client_summary.json", "config_digest", "1"), False, None),
    # S32-02: the window status follows from its bounds and the SEALED group contract (max_skew 20ms)
    ("OK window with bounds of 400 ms",
     window_and_event("OK", {"skew_lower_ns": "400000000", "skew_ns": "400000000", "skew_upper_ns": "400000000"},
                      "400000000"), False, S32_02),
    ("SKEW_EXCEEDED window whose lower bound is inside max_skew",
     window_and_event("SKEW_EXCEEDED", {"skew_lower_ns": "0"}), False, S32_02),
    ("OK window with another reference source", window_and_event("OK", {"ref_source": "1"}), False, S32_02),
    ("OK window with another member count",
     window_and_event("OK", {"members": "3", "matched": "3"}), False, S32_02),
    ("outcome event value differs from skew_ns",
     window_and_event("OK", {}, "1999999"), False, "outcome event value"),
    # V3.3 window card: the selection is in the run and must reproduce the window's numbers
    ("WINDOW_MEMBER uncertainty widened by 5 ms", member_edit("uncertainty_ns", lambda v: str(int(v) + 5000000)),
     False, "WINDOW_MEMBER"),
    ("WINDOW_MEMBER of a source outside the group", member_edit("source_id", lambda v: "4"), False, "WINDOW_MEMBER"),
    ("WINDOW_MEMBER reference with another sequence", member_edit("sequence", lambda v: str(int(v) + 1), nth=0),
     False, "WINDOW_MEMBER"),
    ("WINDOW_MEMBER after the outcome event", member_after_outcome, False, "WINDOW_MEMBER"),
]


os.makedirs(WORK, exist_ok=True)
base = os.path.join(WORK, "unsealed")
shutil.rmtree(base, ignore_errors=True)
r = run([SIM, "-c", "config/demo.conf", "-o", base, "-r", "parity"])
expect(r.returncode == 0 and not os.path.exists(os.path.join(base, "manifest.json")), "host run completes unsealed", r.stderr)

for i, (name, act, accept, message) in enumerate(CASES):
    dc, dp = os.path.join(WORK, f"c{i:02d}"), os.path.join(WORK, f"p{i:02d}")
    for d in (dc, dp):
        shutil.rmtree(d, ignore_errors=True)
    shutil.copytree(base, dc)
    if act is not None:
        act(dc)
    shutil.copytree(dc, dp)
    rc = run([CHECK, dc, "--host"])
    c_out = rc.stdout + rc.stderr
    harness_manifest(dp, "parity")
    rp = run(ANALYZE + [dp, "--mode", "host"])
    p_out = rp.stdout + rp.stderr
    c_ok, p_ok = rc.returncode == 0, rp.returncode == 0
    expect(rc.returncode in (0, 1) and rp.returncode in (0, 2), f"{name}: both validators decide (C {rc.returncode}, Python {rp.returncode})",
           c_out + p_out)
    expect(c_ok == p_ok == accept, f"{name}: C and Python both {'accept' if accept else 'reject'}",
           f"C: {c_out}\nPython: {p_out}")
    if message is not None:
        expect(message in c_out and message in p_out, f"{name}: both name the rule ({message})", f"C: {c_out}\nPython: {p_out}")
    # D3: the streaming verifier reads the same copy and must reach the exact reader's verdict
    rs = run(STREAM + [dp, "--mode", "host"])
    s_verdict = (rs.stdout.split() or ["?"])[0]
    expect(s_verdict == ("VERIFIED" if p_ok else "REJECTED"),
           f"{name}: streaming verifier agrees with the exact reader ({s_verdict})", rs.stdout + rs.stderr)

print(f"validator parity: {len(CASES)} cases, {failures} failed")
sys.exit(1 if failures else 0)
