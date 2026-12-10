#!/usr/bin/env python3
"""analyze_run.py - strict reader and provisional scorer for one CHRONOGATE run directory.

    python3 tools/analyze_run.py RUN_DIR --mode qnx|host [--allow-incomplete] [--json OUT]

Strict by default (audit P1-07, Swiss-clock P0-02): the run must be sealed by cg_runcheck with a
COMPLETE manifest of the current schema, the same run_id and mode, an entry for every expected file
and no other; each expected file is read ONCE, and its size and SHA-256 must equal the manifest
before it is parsed (nothing else in the directory is read). Then every CSV must have the exact
header, numeric fields must parse, every row must carry the run's single run_id, row counts must
match the summaries and the manifest, the window ledger must hold, and the mode must match the
artefacts (qnx needs ipc.csv). Any violation exits with code 2 and no metrics are reported. The
manifest is never rewritten. --allow-incomplete analyses anyway and marks the report UNVERIFIED
(diagnostics only, not for reported metrics). Hashes show consistency with the stored manifest,
not who wrote it.

Metrics keep separate what must not be mixed: core processing (batches.csv core_ns), server handler
(QNX only; N/A on the host), IPC round trip (ipc.csv; successful and BUSY attempts apart), and
event age per source. Percentiles are nearest-rank p50/p95/p99 plus max over the run; they are
samples, not worst-case bounds.

Fault scoring is PROVISIONAL: scenario fault labels are used only here, never by the monitor.
Each fault is matched against the events of the labelled frames (same source, boot, sequence);
other anomaly events are attributed to at most one fault when they fall inside that fault's time
span on a related source; what remains is listed as unattributed candidates, which are not
confirmed false positives.
Exit codes: 0 ok, 1 usage / I/O error, 2 strict validation failed.
"""
import argparse
import configparser
import csv
import hashlib
import io
import json
import tempfile
from contextlib import ExitStack
import os
import re
import sys
from collections import Counter, defaultdict

EVENTS_HEADER = ("run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,"
                 "capture_raw,capture_ns,arrival_ns,map_valid,uncertainty_ns,age_ns,ref_ns,value,window_id,"
                 "close_reason").split(",")
WINDOWS_HEADER = ("run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,created_arrival_ns,"
                  "closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,skew_upper_ns,"
                  "pressure").split(",")
BATCHES_HEADER = ("run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,arrival_ns,core_ns,"
                  "handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity").split(",")
IPC_HEADER = ("run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,server_core_ns,"
              "server_receive_ns,accepted,rejected,queue_depth").split(",")
SCENARIO_HEADER = ("send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,"
                   "fault,fault_id").split(",")
# columns that may be empty
EVENTS_OPTIONAL = {"capture_ns", "age_ns", "ref_ns", "window_id"}
WINDOWS_OPTIONAL = {"skew_ns", "skew_lower_ns", "skew_upper_ns"}
# text columns per file (everything else must be an integer)
EVENTS_TEXT = {"run_id", "event_type", "close_reason"}
WINDOWS_TEXT = {"run_id", "status", "close_reason"}
SCENARIO_TEXT = {"fault"}
PLAIN_TEXT = {"run_id"}
WINDOW_STATUSES = ("OK", "SKEW_EXCEEDED", "SKEW_UNCERTAIN", "INCOMPLETE", "ABORTED")
CLOSE_REASONS = ("READY", "TIMEOUT", "FLUSH", "OVERFLOW", "RESTART", "DISCONNECT")
OUTCOME_STATUS = {"ALIGN_OK": "OK", "SKEW_EXCEEDED": "SKEW_EXCEEDED", "SKEW_UNCERTAIN": "SKEW_UNCERTAIN",
                  "ALIGN_INCOMPLETE": "INCOMPLETE", "WINDOW_ABORTED": "ABORTED"}

EVENT_TYPES = {
    "ACCEPT", "DUPLICATE", "GAP_PENDING", "GAP_CONFIRMED", "REORDERED", "STALE_SEQUENCE", "SEQ_AMBIGUOUS",
    "SOURCE_RESTART", "CLOCK_DOMAIN_UNKNOWN", "CLOCK_MAPPING_UNCERTAIN", "FUTURE_TIMESTAMP", "AGE_EXCEEDED",
    "LATE_SAMPLE", "QUEUE_OVERFLOW", "ALIGN_OK", "SKEW_EXCEEDED", "ALIGN_INCOMPLETE", "MISSING_SAMPLE",
    "NO_MATCH_IN_WINDOW", "WINDOW_TIMEOUT", "SOURCE_SILENT", "UNKNOWN_SOURCE", "INVALID_FRAME",
    "CLIENT_DISCONNECTED", "BACKPRESSURE", "SOURCE_NEVER_SEEN", "SOURCE_RECOVERED", "CLOCK_DOMAIN_MISMATCH",
    "AGE_UNCERTAIN", "SKEW_UNCERTAIN", "STALE_EPOCH", "WINDOW_ABORTED", "MEMBER_NOT_READY", "SAMPLE_EVICTED",
}
NOT_ANOMALY = {"ACCEPT", "ALIGN_OK", "SOURCE_RECOVERED"}

# events expected on a labelled frame, per fault kind, most specific first
PRIMARY = {
    "drop": ["GAP_PENDING"],
    "duplicate": ["DUPLICATE"],
    "reorder": ["REORDERED", "STALE_SEQUENCE"],
    "delay": ["LATE_SAMPLE", "AGE_EXCEEDED", "AGE_UNCERTAIN", "REORDERED", "STALE_SEQUENCE"],
    "restart": ["SOURCE_RESTART"],
    "skew": ["SKEW_EXCEEDED", "SKEW_UNCERTAIN"],
}
WINDOW_EVENTS = {"ALIGN_INCOMPLETE", "SKEW_EXCEEDED", "SKEW_UNCERTAIN", "NO_MATCH_IN_WINDOW", "MISSING_SAMPLE",
                 "WINDOW_TIMEOUT", "MEMBER_NOT_READY", "WINDOW_ABORTED"}
# consequences that may be explained by a fault on a related source inside its time span
SECONDARY = {"GAP_CONFIRMED", "SOURCE_SILENT", "NO_MATCH_IN_WINDOW", "MISSING_SAMPLE", "WINDOW_TIMEOUT",
             "MEMBER_NOT_READY", "WINDOW_ABORTED", "ALIGN_INCOMPLETE", "AGE_EXCEEDED", "AGE_UNCERTAIN",
             "LATE_SAMPLE", "REORDERED", "STALE_SEQUENCE", "GAP_PENDING", "SKEW_EXCEEDED", "SKEW_UNCERTAIN"}

INT_RE = re.compile(r"^-?[0-9]+$")
MANIFEST_SCHEMA = "chronogate.run_manifest/2"
# Explicit aggregate limits for the current in-memory exact analyzer.
MAX_TOTAL_BYTES = 128 * 1024 * 1024
MAX_TOTAL_ROWS = 250_000
MAX_MANIFEST_BYTES = 1024 * 1024


def expected_files(mode):
    names = ["config.conf", "scenario.csv", "events.csv", "batches.csv", "windows.csv",
             "server_summary.json", "client_summary.json"]
    return names + (["ipc.csv"] if mode == "qnx" else [])


class StrictError(Exception):
    pass


def read_csv(name, blob, header, optional=(), text=PLAIN_TEXT, row_budget=None):
    """Parses verified bytes (never re-opens the file)."""
    if blob is None:
        raise StrictError(f"missing {name}")
    if hasattr(blob, 'seek'):
        blob.seek(0)
        stream=blob
    else:
        stream=io.BytesIO(blob)
    with io.TextIOWrapper(stream,encoding='utf-8',newline='') as lines:
        return parse_csv_rows(name,lines,header,optional,text,row_budget)


def parse_csv_rows(name,lines,header,optional,text,row_budget):
    rows = []
    reader = csv.reader(lines, strict=True)
    try:
        first = next(reader)
    except StopIteration:
        raise StrictError(f"{name} is empty")
    if first != header:
        raise StrictError(f"{name}: unexpected header")
    for lineno, raw in enumerate(reader, start=2):
        if row_budget is not None:
            if row_budget[0] <= 0:
                raise StrictError("aggregate CSV row budget exceeded; use a smaller run")
            row_budget[0] -= 1
        if len(raw) != len(header):
            raise StrictError(f"{name}:{lineno}: {len(raw)} columns, expected {len(header)}")
        row = {}
        for key, val in zip(header, raw):
            if key in text:
                row[key] = val
            elif val == "" and key in optional:
                row[key] = None
            elif INT_RE.match(val):
                row[key] = int(val)
            else:
                raise StrictError(f"{name}:{lineno}: column {key} is not an integer: {val!r}")
        rows.append(row)
    return rows


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise StrictError(f"duplicate JSON field: {key}")
        result[key] = value
    return result


def load_json_blob(name, blob):
    if blob is None:
        raise StrictError(f"missing {name}")
    try:
        result = json.loads(blob.decode("utf-8"), object_pairs_hook=_unique_object)
        if not isinstance(result, dict):
            raise StrictError(f"{name}: expected a JSON object")
        return result
    except (UnicodeDecodeError, ValueError) as exc:
        raise StrictError(f"{name}: {exc}")


def load_verified(run_dir, mode, allow_incomplete, spools=None, hashes=None):
    """Read each input once. CSV values are private snapshots when an ExitStack is supplied.
    Integrity problems raise StrictError unless allow_incomplete."""
    problems = []
    manifest = None
    expected = expected_files(mode)
    mpath = os.path.join(run_dir, "manifest.json")
    if os.path.islink(mpath) or (os.path.exists(mpath) and not os.path.isfile(mpath)):
        problems.append("manifest.json is not a regular file")
    elif not os.path.exists(mpath):
        problems.append("no manifest.json: run cg_runcheck first")
    else:
        try:
            with open(mpath, "rb") as fh:
                blob = fh.read(MAX_MANIFEST_BYTES + 1)
                if len(blob) > MAX_MANIFEST_BYTES:
                    raise StrictError("manifest exceeds byte budget")
                if hashes is not None: hashes["manifest.json"]=hashlib.sha256(blob).hexdigest()
                manifest = load_json_blob("manifest.json", blob)
        except (OSError, UnicodeDecodeError, ValueError) as exc:
            problems.append(f"manifest.json: {exc}")
    if manifest is not None:
        if manifest.get("schema") != MANIFEST_SCHEMA:
            problems.append(f"manifest schema is {manifest.get('schema')!r}, not {MANIFEST_SCHEMA}")
        if manifest.get("mode") != mode:
            problems.append(f"manifest mode is {manifest.get('mode')!r}, not {mode!r}")
        if manifest.get("status") != "COMPLETE":
            problems.append(f"manifest status is {manifest.get('status')}: {manifest.get('reasons')}")
        for key in manifest:
            if key.startswith("file."):
                name = key[5:key.rindex(".")] if key.count(".") >= 2 else ""
                if name not in expected:
                    problems.append(f"manifest lists an unexpected entry {key}")
    if mode == "host" and os.path.lexists(os.path.join(run_dir, "ipc.csv")):
        problems.append("host run with an ipc.csv: mixed artefacts")
    data = {}
    remaining = MAX_TOTAL_BYTES
    for name in expected:
        path = os.path.join(run_dir, name)
        if os.path.islink(path) or not os.path.isfile(path):
            problems.append(f"missing or not a regular file: {name}")
            continue
        if os.path.getsize(path) > remaining:
            raise StrictError("aggregate input byte budget exceeded; use a smaller run")
        digest = hashlib.sha256()
        size = 0
        spool = spools is not None and name.endswith('.csv')
        target = (spools.enter_context(tempfile.SpooledTemporaryFile(max_size=1048576))
                  if spool else io.BytesIO())
        with open(path, "rb") as fh:
            while True:
                part=fh.read(min(65536,remaining+1))
                if not part: break
                remaining-=len(part)
                if remaining<0:
                    raise StrictError("aggregate input byte budget exceeded; use a smaller run")
                size+=len(part)
                digest.update(part)
                target.write(part)
        if hashes is not None: hashes[name]=digest.hexdigest()
        data[name] = target if spool else target.getvalue()
        if manifest is not None:
            want_sha = manifest.get(f"file.{name}.sha256")
            want_bytes = manifest.get(f"file.{name}.bytes")
            if want_sha is None or want_bytes is None:
                problems.append(f"manifest has no entry for {name}")
            elif type(want_bytes) is not int or size != want_bytes:
                problems.append(f"{name}: size differs from the manifest")
            elif digest.hexdigest() != want_sha:
                problems.append(f"{name}: SHA-256 differs from the manifest")
    if problems and not allow_incomplete:
        raise StrictError("; ".join(problems[:4]) + (" ..." if len(problems) > 4 else ""))
    return manifest, data, problems


def pct(values):
    """nearest-rank percentiles; None if no samples"""
    if not values:
        return None
    s = sorted(values)

    def rank(p):
        k = max(1, -(-len(s) * p // 100))  # ceil(n*p/100)
        return s[int(k) - 1]
    return {"n": len(s), "p50": rank(50), "p95": rank(95), "p99": rank(99), "p99_9": s[(999*len(s)-1)//1000], "max": s[-1]}


def load_config(blob):
    """Parses the VERIFIED bytes of config.conf (never re-reads the file)."""
    cp = configparser.ConfigParser(inline_comment_prefixes=("#", ";"), comment_prefixes=("#", ";"))
    cp.optionxform = str
    try:
        cp.read_string(blob.decode("utf-8"))
    except (UnicodeDecodeError, configparser.Error) as exc:
        raise StrictError(f"config.conf: {exc}")
    sources, domains, faults, groups = {}, {}, {}, {}
    for sec in cp.sections():
        parts = sec.split()
        if len(parts) != 2:
            continue
        kind, num = parts[0], int(parts[1])
        body = dict(cp.items(sec))
        if kind == "source":
            sources[num] = body
        elif kind == "domain":
            domains[num] = body
        elif kind == "fault":
            faults[num] = body
        elif kind == "group":
            groups[num] = body
    return sources, domains, faults, groups


def execution_status(run_dir, run_id, receipt=None):
    """Supervisor outcome is separate from the sealed evidence (manual runs may omit it)."""
    path = os.path.join(run_dir, "run_status.txt")
    if not os.path.lexists(path):
        return "NOT_RECORDED"
    if os.path.islink(path) or not os.path.isfile(path):
        raise StrictError("invalid supervisor status file")
    with open(path, "rb") as fh:
        raw = fh.read(16385)
    if len(raw) > 16384:
        raise StrictError("supervisor status exceeds byte budget")
    if receipt is not None:
        receipt['supervisor_sha256']=hashlib.sha256(raw).hexdigest()
    fields = {}
    for line in raw.decode("utf-8").splitlines():
        key, sep, value = line.partition("=")
        if not sep or key in fields:
            raise StrictError("invalid supervisor status fields")
        fields[key] = value
    if fields.get("run_id") != run_id:
        raise StrictError("supervisor run_id differs from summaries")
    status = fields.get("status")
    if status not in ("COMPLETE", "INCOMPLETE", "TIMEOUT", "INTERRUPTED", "ERROR"):
        raise StrictError("unknown supervisor status")
    if status == "COMPLETE" and (fields.get("end_phase") != "FINALIZE" or
            any(fields.get(k) != "0" for k in ("replay_exit", "monitor_exit", "runcheck_exit", "signals"))):
        raise StrictError("supervisor COMPLETE contradicts phase or exit codes")
    if receipt is not None:
        receipt["supervisor_fields"]=fields
    return status


def check_attempts(batches,client):
    """A complete logical request has contiguous BUSY replies then exactly one OK."""
    pending={}
    done=set()
    accepted=rejected=0
    for row in batches:
        req=row['request_id']
        size=row['frames']
        a,b=row['accepted'],row['rejected']
        expected,original=pending.get(req,(1,size))
        if req in done or row['attempt']!=expected or size!=original or size<=0:
            raise StrictError('invalid retry sequence or changed batch size')
        if row['status']==2 and a==b==0:
            pending[req]=(expected+1,size)
        elif row['status']==0 and min(a,b)>=0 and a+b==size:
            pending.pop(req,None)
            done.add(req)
            accepted+=a
            rejected+=b
        else:
            raise StrictError('inconsistent batch acknowledgement')
    if pending:
        raise StrictError('unresolved BUSY in complete run')
    if (len(batches),accepted,rejected)!=(client['batch_attempts'],client['frames_accepted'],client['frames_rejected']):
        raise StrictError('batch ledger differs from client summary')


def check_ipc_pairs(batches, ipc):
    pending={(b['request_id'],b['attempt']):b for b in batches}
    if len(pending)!=len(batches):
        raise StrictError('duplicate server attempt')
    for r in ipc:
        b=pending.pop((r['request_id'],r['attempt']),None)
        if b is None or r['status']<0:
            raise StrictError('unconfirmed IPC attempt in complete run')
        for client,server in [('frames','frames'),('status','status'),('accepted','accepted'),
                              ('rejected','rejected'),('server_receive_ns','arrival_ns'),
                              ('server_core_ns','core_ns')]:
            if r[client]!=b[server]:
                raise StrictError(f'IPC and server disagree on {client}')
    if pending:
        raise StrictError('missing IPC acknowledgement')


def validate(run_dir, mode, allow_incomplete):
    with ExitStack() as spools:
        return validate_snapshot(run_dir,mode,allow_incomplete,spools)


def validate_snapshot(run_dir,mode,allow_incomplete,spools):
    hashes={}
    manifest, data, problems = load_verified(run_dir, mode, allow_incomplete,spools,hashes)
    server = load_json_blob("server_summary.json", data.get("server_summary.json"))
    client = load_json_blob("client_summary.json", data.get("client_summary.json"))
    for name, summ in (("server", server), ("client", client)):
        if summ.get("schema") != f"chronogate.{name}_summary/2":
            raise StrictError(f"{name} summary schema mismatch")
        if summ.get("mode") != mode:
            raise StrictError(f"{name} summary mode is {summ.get('mode')!r}, not {mode!r}")
    run_id = server.get("run_id")
    if not run_id or client.get("run_id") != run_id:
        raise StrictError("summaries disagree on run_id")
    if manifest is not None and manifest.get("run_id") != run_id:
        problems.append("manifest run_id differs from the summaries")

    for name, summ in (("server", server), ("client", client)):
        if summ.get("status") != "COMPLETE":
            problems.append(f"{name} summary status is not COMPLETE")
    for name, summ, keys in (("server", server, ("sessions", "frames_received", "frames_accepted", "frames_rejected", "log_events_written", "log_batches_written", "log_windows_written", "windows_closed")),
                             ("client", client, ("frames_sent", "frames_accepted", "frames_rejected", "batch_attempts"))):
        for key in keys:
            if type(summ.get(key)) is not int or not 0 <= summ[key] <= 2**64-1:
                raise StrictError(f"{name}: invalid counter {key}")
    if server["sessions"] != 1:
        raise StrictError("expected exactly one session")
    for key in ("frames_accepted", "frames_rejected"):
        if server[key] != client[key]:
            raise StrictError(f"{key} differs between summaries")
    if not allow_incomplete:
        config_hash = hashlib.sha256(data["config.conf"]).hexdigest()
        if any(s.get("config_sha256") != config_hash for s in (server, client)):
            raise StrictError("config.conf hash differs from summaries")
        if client.get("scenario_sha256") != hashes["scenario.csv"]:
            raise StrictError("scenario.csv hash differs from client summary")
    # Canonical parsed manifest plus exact supervisor bytes read in this validation.
    # A consistency receipt, not a signature or proof of origin.
    canonical=lambda obj: json.dumps(obj,sort_keys=True,separators=(',',':')).encode()
    receipt={'schema':'chronogate.receipt/1','run_id':run_id,'mode':mode,
             'manifest_sha256':hashes.get('manifest.json'),
             'canonical_manifest_sha256':hashlib.sha256(canonical(manifest)).hexdigest(),
             'supervisor_sha256':None}
    execution = execution_status(run_dir, run_id, receipt)
    receipt['execution']=execution
    if execution not in ("COMPLETE", "NOT_RECORDED"):
        problems.append(f"supervisor status is {execution}")
    if problems and not allow_incomplete:
        raise StrictError("; ".join(problems[:4]))
    row_budget = [MAX_TOTAL_ROWS]
    events = read_csv("events.csv", data.pop("events.csv", None), EVENTS_HEADER, EVENTS_OPTIONAL, EVENTS_TEXT, row_budget=row_budget)
    windows = read_csv("windows.csv", data.pop("windows.csv", None), WINDOWS_HEADER, WINDOWS_OPTIONAL, WINDOWS_TEXT, row_budget=row_budget)
    batches = read_csv("batches.csv", data.pop("batches.csv", None), BATCHES_HEADER, row_budget=row_budget)
    ipc = read_csv("ipc.csv", data.pop("ipc.csv", None), IPC_HEADER, row_budget=row_budget) if mode == "qnx" else None
    scenario = read_csv("scenario.csv", data.pop("scenario.csv", None), SCENARIO_HEADER, text=SCENARIO_TEXT, row_budget=row_budget)
    if manifest is not None and not problems:
        for name, rows in (("events.csv", events), ("windows.csv", windows), ("batches.csv", batches),
                           ("ipc.csv", ipc)):
            if rows is not None and manifest.get(f"file.{name}.rows") != len(rows):
                raise StrictError(f"{name}: row count differs from the manifest")

    for name, rows in (("events", events), ("windows", windows), ("batches", batches), ("ipc", ipc or [])):
        bad = {r["run_id"] for r in rows if r["run_id"] != run_id}
        if bad:
            raise StrictError(f"{name}.csv contains rows of other runs: {sorted(bad)[:3]}")
    for e in events:
        if e["event_type"] not in EVENT_TYPES:
            raise StrictError(f"unknown event type {e['event_type']!r}")
    if sum(e["event_type"] == "ACCEPT" for e in events) != server["frames_accepted"]:
        raise StrictError("ACCEPT rows != frames_accepted")
    if len(events) != server.get("log_events_written"):
        raise StrictError("events.csv rows != log_events_written")
    check_window_ledger(server, events, windows)
    if len(batches) != server.get("log_batches_written"):
        raise StrictError("batches.csv rows != log_batches_written")
    if ipc is not None and len(ipc) != client.get("batch_attempts"):
        raise StrictError("ipc.csv rows != batch_attempts")
    if server.get("frames_received") != client.get("frames_sent"):
        raise StrictError("server frames_received != client frames_sent")
    if mode == "host" and any(b["handler_ns"] != 0 for b in batches):
        raise StrictError("host run with non-zero handler_ns")
    # P1-04: correlation key is (request_id, attempt); timestamps are measurements, never keys
    keys = Counter((b["request_id"], b["attempt"]) for b in batches)
    if any(n > 1 for n in keys.values()) or any(b["request_id"] < 1 or b["attempt"] < 1 for b in batches):
        raise StrictError("batches.csv (request_id, attempt) is not unique and positive: correlation impossible")
    if ipc is not None:
        ikeys = Counter((r["request_id"], r["attempt"]) for r in ipc)
        if any(n > 1 for n in ikeys.values()):
            raise StrictError("ipc.csv (request_id, attempt) is not unique: correlation impossible")
    if not allow_incomplete:
        check_attempts(batches,client)
    if ipc is not None and not allow_incomplete:
        check_ipc_pairs(batches, ipc)
    config = load_config(data.get("config.conf") or b"")
    if allow_incomplete:
        problems.append("diagnostic mode skips strict cross-checks")
    receipt["validation"]="UNVERIFIED" if problems else "VERIFIED"
    receipt["sha256"]=hashlib.sha256(canonical(receipt)).hexdigest()
    return {"receipt":receipt,"manifest": manifest, "problems": problems, "execution_status": execution, "server": server, "client": client, "events": events,
            "windows": windows, "batches": batches, "ipc": ipc, "scenario": scenario, "config": config}


def load_run(run_dir, mode, allow_incomplete=False):
    """The single entry point for tools that read a run (analyze_run, plot_metrics): everything it
    returns comes from files whose size and SHA-256 matched the manifest (unless allow_incomplete,
    in which case run["problems"] lists what was not verified)."""
    try:
        return validate(run_dir, mode, allow_incomplete)
    except (UnicodeError, csv.Error, ValueError, TypeError, KeyError, MemoryError, RecursionError, OverflowError) as exc:
        raise StrictError(f"invalid or oversized run: {type(exc).__name__}") from exc


def check_window_ledger(server, events, windows):
    """Swiss-clock P0-04: one row and one outcome event per window; counters agree with the summary."""
    if len(windows) != server.get("log_windows_written") or len(windows) != server.get("windows_closed"):
        raise StrictError("windows.csv rows != windows_closed / log_windows_written")
    keys = Counter((w["session_id"], w["group_id"], w["window_id"]) for w in windows)
    if any(n > 1 for n in keys.values()):
        raise StrictError("windows.csv: duplicate (session, group, window_id)")
    for w in windows:
        if w["status"] not in WINDOW_STATUSES or w["close_reason"] not in CLOSE_REASONS:
            raise StrictError(f"windows.csv: unknown status/reason {w['status']}/{w['close_reason']}")
        def u64(v): return type(v) is int and 0 <= v <= 2**64-1
        required = ("session_id", "group_id", "window_id", "ref_source", "ref_ns", "ref_sequence", "ref_boot_id", "created_arrival_ns", "closed_arrival_ns", "members", "matched", "pressure")
        if not all(u64(w[k]) for k in required) or min(w[k] for k in ("session_id", "group_id", "window_id")) == 0 or not (1 <= w["members"] <= 7 and 0 <= w["matched"] <= w["members"] and w["pressure"] in (0,1) and w["closed_arrival_ns"] >= w["created_arrival_ns"]):
            raise StrictError("windows.csv: inconsistent window fields")
        bounds = (w["skew_lower_ns"], w["skew_ns"], w["skew_upper_ns"])
        if w["status"] == "ABORTED":
            valid = w["close_reason"] == "RESTART" and w["matched"] == 0 and w["pressure"] == 0 and all(v is None for v in bounds)
        elif w["status"] == "INCOMPLETE":
            valid = w["close_reason"] != "RESTART" and w["matched"] < w["members"] and all(v is None for v in bounds)
        else:
            valid = w["close_reason"] != "RESTART" and w["matched"] == w["members"] and all(u64(v) for v in bounds) and bounds[0] <= bounds[1] <= bounds[2]
        if not valid:
            raise StrictError("windows.csv: inconsistent window outcome fields")
    for name in WINDOW_STATUSES:
        if sum(1 for w in windows if w["status"] == name) != server.get(f"windows_status_{name}"):
            raise StrictError(f"windows.csv: windows_status_{name} differs from the server summary")
    for name in CLOSE_REASONS:
        if sum(1 for w in windows if w["close_reason"] == name) != server.get(f"windows_reason_{name}"):
            raise StrictError(f"windows.csv: windows_reason_{name} differs from the server summary")
    by_key = {(w["session_id"], w["group_id"], w["window_id"]): w for w in windows}
    seen = Counter()
    for e in events:
        if e["window_id"] is None:
            if e["close_reason"] or e["event_type"] in OUTCOME_STATUS:
                raise StrictError("events.csv: close_reason or outcome without window_id")
            continue
        key = (e["session_id"], e["group_id"], e["window_id"])
        w = by_key.get(key)
        if w is None:
            raise StrictError(f"events.csv: event for unknown window {key}")
        if e["close_reason"] != w["close_reason"]:
            raise StrictError(f"events.csv: close reason of window {key} disagrees with windows.csv")
        if e["event_type"] in OUTCOME_STATUS:
            if OUTCOME_STATUS[e["event_type"]] != w["status"]:
                raise StrictError(f"events.csv: outcome of window {key} disagrees with windows.csv")
            seen[key] += 1
    if any(seen[k] != 1 for k in by_key):
        raise StrictError("events.csv: a window has no or several outcome events")


def skew_assessment(w):
    """Local assessment only. Artifact integrity and run completion remain separate."""
    if w["pressure"]:
        return "INDETERMINATE_PRESSURE"
    return {"OK": "WITHIN_LIMIT", "SKEW_EXCEEDED": "OUTSIDE_LIMIT"}.get(
        w["status"], "INDETERMINATE")


def metrics(mode, server, events, windows, batches, ipc, sources):
    out = {}
    ok = [b for b in batches if b["status"] == 0]
    busy = [b for b in batches if b["status"] == 2]
    out["busy_replies"]=len(busy)
    out["retry_attempts_seen_by_monitor"]=sum(b.get("attempt",1)>1 for b in batches)
    out["core_ns_ok_batches"] = pct([b["core_ns"] for b in ok])
    out["core_ns_busy_batches"] = pct([b["core_ns"] for b in busy])
    out["handler_ns"] = pct([b["handler_ns"] for b in ok]) if mode == "qnx" else "N/A (host: no transport)"
    out["frames_per_batch"] = dict(sorted(Counter(b["frames"] for b in ok).items()))
    if ipc is not None:
        out["rtt_ns_ok"] = pct([r["round_trip_ns"] for r in ipc if r["status"] == 0])
        out["rtt_ns_busy"] = pct([r["round_trip_ns"] for r in ipc if r["status"] == 2])
        out["ipc_attempts_without_reply"] = sum(1 for r in ipc if r["status"] == -1)
        by_key = {(b["request_id"], b["attempt"]): b for b in batches}
        joined = [r for r in ipc if r["status"] >= 0 and (r["request_id"], r["attempt"]) in by_key]
        out["ipc_rows_correlated"] = f"{len(joined)}/{sum(1 for r in ipc if r['status'] >= 0)}"
        mismatched = sum(1 for r in joined if by_key[(r["request_id"], r["attempt"])]["arrival_ns"] != r["server_receive_ns"])
        out["ipc_rows_receive_stamp_mismatch"] = mismatched
    else:
        out["rtt_ns_ok"] = "N/A (host)"
    ages = defaultdict(list)
    for e in events:
        if e["event_type"] == "ACCEPT" and e["age_ns"] is not None:
            ages[e["source_id"]].append(e["age_ns"])
    out["age_ns_by_source"] = {f"{sid}:{sources.get(sid, {}).get('name', '?')}": pct(v) for sid, v in sorted(ages.items())}
    out["server"] = {k: server.get(k) for k in ("ticks", "late_ticks", "tick_interval_max_ns", "drain_count",
                                                "drain_ns_max", "drain_ns_total", "pending_windows_max",
                                                "busy_batches", "ticks_compressed", "clock_errors")}
    # P0-08: the synchronous log drain delays the next request and tick by its duration
    out["log_drain"] = {
        "budget_ns": server.get("drain_budget_ns"),
        "over_budget": server.get("drain_over_budget"),
        "histogram": {k[len("drain_"):]: server.get(k) for k in ("drain_le_10us", "drain_le_100us", "drain_le_1ms",
                                                                "drain_le_10ms", "drain_le_100ms", "drain_gt_100ms")},
        "note": ("host wall clock, indicative only" if mode == "host" else
                 "QNX: delay added before the next MsgReceive; compare with tick lag and RTT"),
    }
    out["anomalies_by_type"] = dict(sorted(Counter(e["event_type"] for e in events
                                                   if e["event_type"] not in NOT_ANOMALY).items()))
    out["windows"] = {
        "closed": len(windows),
        "by_status": dict(sorted(Counter(w["status"] for w in windows).items())),
        "by_reason": dict(sorted(Counter(w["close_reason"] for w in windows).items())),
        "status_by_reason": dict(sorted(Counter(f"{w['status']}/{w['close_reason']}" for w in windows).items())),
        "local_skew_assessment": dict(sorted(Counter(map(skew_assessment, windows)).items())),
        "pressure_flagged": sum(1 for w in windows if w["pressure"]),
        "close_latency_ns": pct([w["closed_arrival_ns"] - w["created_arrival_ns"] for w in windows
                                 if w["closed_arrival_ns"] >= w["created_arrival_ns"]]),
    }
    out["samples_evicted"] = server.get("samples_evicted")
    return out


def score_faults(events, scenario, sources, domains, faults, groups, tolerance_ns):
    """Provisional causal attribution; every event is attributed at most once."""
    key_index = defaultdict(list)  # (source, boot, sequence) -> event indexes
    capture_of = {}
    for i, e in enumerate(events):
        key = (e["source_id"], e["boot_id"], e["sequence"])
        key_index[key].append(i)
        if e["event_type"] == "ACCEPT" and e["capture_ns"] is not None:
            capture_of.setdefault(key, e["capture_ns"])
    group_of = {}
    members_of = {}
    for gid, g in groups.items():
        ref = int(g["reference"])
        mem = [int(x.split("@")[0]) for x in g["members"].split(",")]
        members_of[gid] = {ref, *mem}
        for sid in members_of[gid]:
            group_of[sid] = gid
    labelled = defaultdict(list)
    for r in scenario:
        if r["fault"]:
            labelled[r["fault_id"]].append(r)
    used = set()
    report = {}
    spans = {}
    # pass 1: the expected event on a labelled frame (same source, boot, sequence)
    for fid in sorted(labelled):
        rows = labelled[fid]
        kind = rows[0]["fault"]
        src = rows[0]["source_id"]
        primary = None
        for wanted in PRIMARY.get(kind, []):
            for r in rows:
                for i in key_index.get((r["source_id"], r["boot_id"], r["sequence"]), []):
                    if i not in used and events[i]["event_type"] == wanted:
                        primary = i
                        break
                if primary is not None:
                    break
            if primary is not None:
                used.add(primary)
                break
        report[fid] = {"fault_id": fid, "kind": kind, "source_id": src, "matched": primary is not None,
                       "primary_event": events[primary]["event_type"] if primary is not None else None,
                       "secondary_events": Counter()}
        caps = [capture_of[(r["source_id"], r["boot_id"], r["sequence"])] for r in rows
                if (r["source_id"], r["boot_id"], r["sequence"]) in capture_of]
        if caps:
            start, end = min(caps), max(caps)
            rate = float(sources.get(src, {}).get("rate_hz", "10"))
            gap_end = end
            if kind == "drop":  # the labelled frame follows the hole; confirmation lags by the window
                start -= int((int(faults.get(fid, {}).get("count", "1")) + 1) * 1e9 / rate)
                window = int(sources.get(src, {}).get("reorder_window", "16"))
                gap_end = end + int((window + 1) * 1e9 / rate)
            spans[fid] = (start - tolerance_ns, end + tolerance_ns, gap_end + tolerance_ns, (start + end) // 2, src)
    # pass 2: each remaining consequence goes to the closest fault whose span contains it,
    # preferring a fault on the same source over one on another source of the same group
    for i, e in enumerate(events):
        if i in used or e["event_type"] not in SECONDARY:
            continue
        if e["event_type"] in WINDOW_EVENTS and e["ref_ns"] is not None:
            t = e["ref_ns"]
        else:
            t = e["capture_ns"] if e["capture_ns"] is not None else e["arrival_ns"]
        best = None
        for fid, (lo, hi, gap_hi, mid, src) in spans.items():
            related = members_of.get(group_of.get(src), {src})
            if e["source_id"] not in related:
                continue
            top = gap_hi if e["event_type"] == "GAP_CONFIRMED" and e["source_id"] == src else hi
            if not (lo <= t <= top):
                continue
            rank = (0 if e["source_id"] == src else 1, abs(t - mid))
            if best is None or rank < best[0]:
                best = (rank, fid)
        if best is not None:
            used.add(i)
            report[best[1]]["secondary_events"][e["event_type"]] += 1
    report = [dict(r, secondary_events=dict(r["secondary_events"])) for _, r in sorted(report.items())]
    unknown_domains = {int(k) for k, d in domains.items() if d.get("kind") == "unknown"}
    config_explained = Counter()
    candidates = Counter()
    for i, e in enumerate(events):
        if i in used or e["event_type"] in NOT_ANOMALY:
            continue
        src_domain = int(sources.get(e["source_id"], {}).get("domain", "0") or 0)
        if e["event_type"] == "CLOCK_DOMAIN_UNKNOWN" and src_domain in unknown_domains:
            config_explained[e["event_type"]] += 1
        else:
            candidates[e["event_type"]] += 1
    return report, dict(config_explained), dict(candidates)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--allow-incomplete", action="store_true",
                    help="analyse a run cg_runcheck did not accept (the report says so)")
    ap.add_argument("--json", help="write the full report here")
    ap.add_argument("--tolerance-ms", type=float, default=400.0, help="fault time-span margin (default 400)")
    args = ap.parse_args()
    try:
        run = load_run(args.run_dir, args.mode, args.allow_incomplete)
    except StrictError as exc:
        print(f"analyze_run: REJECTED ({exc})", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"analyze_run: {exc}", file=sys.stderr)
        return 1
    manifest, problems, server = run["manifest"], run["problems"], run["server"]
    events, windows, batches, ipc, scenario = run["events"], run["windows"], run["batches"], run["ipc"], run["scenario"]
    sources, domains, faults, groups = run["config"]
    m = metrics(args.mode, server, events, windows, batches, ipc, sources)
    faults_report, explained, candidates = score_faults(events, scenario, sources, domains, faults, groups,
                                                        int(args.tolerance_ms * 1e6))
    matched = sum(1 for f in faults_report if f["matched"])
    report = {
        "run_id": server.get("run_id"),
        "mode": args.mode,
        "manifest_status": manifest.get("status") if manifest else "MISSING",
        "execution_status": run["execution_status"], "receipt":run["receipt"],
        "temporal_quality": "ANOMALIES_PRESENT" if any(e["event_type"] not in NOT_ANOMALY for e in events) else "NO_REPORTED_ANOMALIES",
        "integrity": run["receipt"]["validation"],
        "integrity_problems": problems,
        "metrics": m,
        "faults": faults_report,
        "faults_matched": f"{matched}/{len(faults_report)}",
        "anomalies_explained_by_config": explained,
        "unattributed_candidates": candidates,
        "note": "provisional attribution: candidates are not confirmed false positives; "
                "percentiles are samples, not worst-case bounds",
    }
    if args.json:
        with open(args.json, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
    print(f"run {report['run_id']} ({args.mode}), manifest {report['manifest_status']}, {report['integrity']}")
    if problems:
        print("  WARNING: integrity not verified - diagnostics only, not for reported metrics:")
        for p in problems:
            print(f"    - {p}")
    print(f"  frames per OK batch: {m['frames_per_batch']}")
    print(f"  core_ns (OK batches): {m['core_ns_ok_batches']}")
    print(f"  handler_ns: {m['handler_ns']}")
    print(f"  rtt_ns (OK attempts): {m['rtt_ns_ok']}")
    print(f"  windows: {m['windows']['closed']} closed, {m['windows']['status_by_reason']}, "
          f"pressure-flagged {m['windows']['pressure_flagged']}")
    print("  local skew (independent of run verification):", m["windows"]["local_skew_assessment"])
    ld = m["log_drain"]
    print(f"  log drain: max {m['server']['drain_ns_max']} ns, over the {ld['budget_ns']} ns budget "
          f"{ld['over_budget']} times, histogram {ld['histogram']}")
    print(f"  faults matched: {report['faults_matched']}")
    for f in faults_report:
        print(f"    fault {f['fault_id']} {f['kind']:<9} source {f['source_id']}: "
              f"{'matched by ' + f['primary_event'] if f['matched'] else 'NOT matched'}"
              f"{', also ' + str(f['secondary_events']) if f['secondary_events'] else ''}")
    print(f"  explained by configuration: {explained}")
    print(f"  unattributed candidates (not confirmed false positives): {candidates}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
