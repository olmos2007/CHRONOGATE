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
import math
import os
import re
import sys
import tempfile
from collections import Counter, defaultdict
from contextlib import ExitStack

EVENTS_HEADER = ("run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,"
                 "capture_raw,capture_ns,arrival_ns,map_valid,uncertainty_ns,age_ns,ref_ns,value,window_id,"
                 "close_reason").split(",")
WINDOWS_HEADER_V2 = ("run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,created_arrival_ns,"
                     "closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,skew_upper_ns,"
                     "pressure").split(",")
WINDOWS_HEADER = WINDOWS_HEADER_V2 + ["evidence", "verdict", "evidence_flags"]   # schema /3 (V3.3)
SERVER_SCHEMA = "chronogate.server_summary/3"
SERVER_SCHEMA_LEGACY = "chronogate.server_summary/2"   # V3.2: read only, evidence UNKNOWN
BATCHES_HEADER = ("run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,arrival_ns,core_ns,"
                  "handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity").split(",")
IPC_HEADER = ("run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,server_core_ns,"
              "server_receive_ns,accepted,rejected,queue_depth").split(",")
SCENARIO_HEADER = ("send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,"
                   "fault,fault_id").split(",")
# Column types, one code per column, identical to tools/cg_runcheck.c (docs/validation_contract.md):
#   r run_id, t text, u canonical unsigned 64-bit, U u or empty, i canonical signed 64-bit, I i or empty,
#   b 0|1, E known event type, C empty or known close reason.
EVENTS_TYPES = "ruuEuuuuuuUubuIUuUC"
WINDOWS_TYPES = "ruuuuuuuuuttuuUUUbttu"
WINDOWS_TYPES_V2 = WINDOWS_TYPES[:18]
BATCHES_TYPES = "r" + "u" * 15
IPC_TYPES = "ruuuiuuuuuuu"
SCENARIO_TYPES = "uuuuiutu"
WINDOW_STATUSES = ("OK", "SKEW_EXCEEDED", "SKEW_UNCERTAIN", "INCOMPLETE", "ABORTED")
CLOSE_REASONS = ("READY", "TIMEOUT", "FLUSH", "OVERFLOW", "RESTART", "DISCONNECT")
EVIDENCE = ("COMPLETE", "PARTIAL", "UNKNOWN")
VERDICTS = ("PASS", "FAIL", "INDETERMINATE")
EVF_LOSS, EVF_CONTRACT, EVF_MERGED, EVF_EARLY_CLOSE = 1, 2, 4, 8
LOSS_REASONS = ("RETENTION", "EVICTED", "OVERFLOW", "CONTRACT")


def window_verdict(status, evidence):
    """Contract max_skew of one window (docs/protocol.md "Window verdict"); independent of the C code."""
    if evidence != "COMPLETE":
        return "INDETERMINATE"
    return {"OK": "PASS", "SKEW_EXCEEDED": "FAIL"}.get(status, "INDETERMINATE")
OUTCOME_STATUS = {"ALIGN_OK": "OK", "SKEW_EXCEEDED": "SKEW_EXCEEDED", "SKEW_UNCERTAIN": "SKEW_UNCERTAIN",
                  "ALIGN_INCOMPLETE": "INCOMPLETE", "WINDOW_ABORTED": "ABORTED"}

EVENT_TYPES = {
    "ACCEPT", "DUPLICATE", "GAP_PENDING", "GAP_CONFIRMED", "REORDERED", "STALE_SEQUENCE", "SEQ_AMBIGUOUS",
    "SOURCE_RESTART", "CLOCK_DOMAIN_UNKNOWN", "CLOCK_MAPPING_UNCERTAIN", "FUTURE_TIMESTAMP", "AGE_EXCEEDED",
    "LATE_SAMPLE", "QUEUE_OVERFLOW", "ALIGN_OK", "SKEW_EXCEEDED", "ALIGN_INCOMPLETE", "MISSING_SAMPLE",
    "NO_MATCH_IN_WINDOW", "WINDOW_TIMEOUT", "SOURCE_SILENT", "UNKNOWN_SOURCE", "INVALID_FRAME",
    "CLIENT_DISCONNECTED", "BACKPRESSURE", "SOURCE_NEVER_SEEN", "SOURCE_RECOVERED", "CLOCK_DOMAIN_MISMATCH",
    "AGE_UNCERTAIN", "SKEW_UNCERTAIN", "STALE_EPOCH", "WINDOW_ABORTED", "MEMBER_NOT_READY", "SAMPLE_EVICTED",
    "WINDOW_MEMBER",
}
NOT_ANOMALY = {"ACCEPT", "ALIGN_OK", "SOURCE_RECOVERED", "WINDOW_MEMBER"}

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

U64_RE = re.compile(r"(?:0|[1-9][0-9]*)\Z")
I64_RE = re.compile(r"(?:0|-?[1-9][0-9]*)\Z")
U64_MAX = 2**64 - 1
# J2: identity fields that must be JSON strings, counters that must be canonical JSON integers
SERVER_IDENTITY = ("schema", "run_id", "mode", "status", "config_sha256", "config_digest", "capacity_envelope")
BUFFER_SLOTS, ENVELOPE_RESERVE = 256, 2     # CG_SOURCE_BUFFER_CAPACITY, CG_ENVELOPE_RESERVE
CLIENT_IDENTITY = ("schema", "run_id", "mode", "status", "config_sha256", "config_digest", "scenario_sha256", "outcome")
SERVER_COUNTERS = ("sessions", "batches", "busy_batches", "frames_received", "frames_accepted", "frames_rejected",
                   "events_total", "anomalies_total", "log_events_written", "log_batches_written", "log_events_dropped",
                   "log_batches_dropped", "log_windows_written", "log_windows_dropped", "windows_closed",
                   "samples_evicted")
SERVER_COUNTERS_V3 = ("ledger_merges", "ref_contract_violations")   # + samples_lost_<reason>
CLIENT_COUNTERS = ("frames_planned", "frames_sent", "frames_accepted", "frames_rejected", "batches", "batch_attempts",
                   "busy_replies", "retry_attempts", "dropped_batches", "skipped_operations", "failed_operations")
CLIENT_COUNTERS_V2 = ("frames_planned", "frames_sent", "frames_accepted", "frames_rejected", "batches", "batch_attempts",
                      "busy_retries", "dropped_batches")   # V3.2: busy_retries counted BUSY replies (R32-02)
CLIENT_SCHEMA, CLIENT_SCHEMA_LEGACY = "chronogate.client_summary/3", "chronogate.client_summary/2"
STATUS_BUSY = 2


def canonical_u64(text):
    """C1: 0 or a digit string without a leading zero, at most 2^64-1; no sign, space or decimal point."""
    if U64_RE.match(text) is None:
        return None
    v = int(text)
    return v if v <= U64_MAX else None


def canonical_i64(text):
    if I64_RE.match(text) is None:
        return None
    v = int(text)
    return v if -2**63 <= v < 2**63 else None
MANIFEST_SCHEMA = "chronogate.run_manifest/2"
RECEIPT_SCHEMA = "chronogate.receipt/1"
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


def parse_field(code, val):
    """Returns the typed value of one CSV cell, or raises ValueError (C1)."""
    if code in "rt":
        return val
    if code in "UI" and val == "":
        return None
    if code in "uU":
        v = canonical_u64(val)
    elif code in "iI":
        v = canonical_i64(val)
    elif code == "b":
        v = {"0": 0, "1": 1}.get(val)
    elif code == "E":
        v = val if val in EVENT_TYPES else None
    elif code == "C":
        v = val if val == "" or val in CLOSE_REASONS else None
    else:
        raise AssertionError(code)
    if v is None:
        raise ValueError(val)
    return v


def read_csv(name, blob, header, types=None, row_budget=None):
    """Parses verified bytes (never re-opens the file); every cell is checked against its column type."""
    types = types or "r" + "u" * (len(header) - 1)
    assert len(types) == len(header)
    if blob is None:
        raise StrictError(f"missing {name}")
    # Verified bytes or a private spooled snapshot of them (bounded memory for long runs)
    if hasattr(blob, "seek"):
        blob.seek(0)
        stream = blob
    else:
        stream = io.BytesIO(blob)
    with io.TextIOWrapper(stream, encoding="utf-8", newline="") as lines:
        return parse_csv_rows(name, lines, header, types, row_budget)


def parse_csv_rows(name, lines, header, types, row_budget):
    return list(iter_csv_rows(name, lines, header, types, row_budget))


def iter_csv_rows(name, lines, header, types, row_budget=None):
    """One typed row at a time (the streaming verifier keeps none of them)."""
    types = types or "r" + "u" * (len(header) - 1)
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
        for key, code, val in zip(header, types, raw):
            try:
                row[key] = parse_field(code, val)
            except ValueError:
                raise StrictError(f"{name}:{lineno}: invalid value {val!r} in column {key}") from None
        yield row


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise StrictError(f"duplicate JSON field: {key}")
        result[key] = value
    return result


def _json_int(text):
    """J1: a JSON number must be a canonical unsigned 64-bit integer (no sign, fraction or exponent)."""
    v = canonical_u64(text)
    if v is None:
        raise StrictError(f"non-canonical JSON integer {text!r}")
    return v


def _json_reject(text):
    raise StrictError(f"non-integer JSON number {text!r}")


def load_json_blob(name, blob):
    if blob is None:
        raise StrictError(f"missing {name}")
    try:
        result = json.loads(blob.decode("utf-8"), object_pairs_hook=_unique_object, parse_int=_json_int,
                            parse_float=_json_reject, parse_constant=_json_reject)
        if not isinstance(result, dict):
            raise StrictError(f"{name}: expected a JSON object")
        return result
    except (UnicodeDecodeError, ValueError) as exc:
        raise StrictError(f"{name}: {exc}")


def load_verified(run_dir, mode, allow_incomplete, spools=None, hashes=None, byte_budget=None):
    """Reads the manifest and every expected file once, hashing while reading; returns
    (manifest, {name: bytes or spooled snapshot}, problems, manifest_sha256). With an ExitStack,
    CSV files are copied into private spooled temporary files (in memory up to 1 MiB, then on disk),
    so the parsed data is exactly the hashed data and memory stays bounded.
    Integrity problems raise StrictError unless allow_incomplete."""
    problems = []
    manifest = None
    manifest_sha = None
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
                manifest = load_json_blob("manifest.json", blob)
                manifest_sha = hashlib.sha256(blob).hexdigest()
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
    remaining = MAX_TOTAL_BYTES if byte_budget is None else byte_budget
    for name in expected:
        path = os.path.join(run_dir, name)
        if os.path.islink(path) or not os.path.isfile(path):
            problems.append(f"missing or not a regular file: {name}")
            continue
        if os.path.getsize(path) > remaining:
            raise StrictError("aggregate input byte budget exceeded; use a smaller run")
        digest = hashlib.sha256()
        size = 0
        spool = spools is not None and name.endswith(".csv")
        target = spools.enter_context(tempfile.SpooledTemporaryFile(max_size=1048576)) if spool else io.BytesIO()
        with open(path, "rb") as fh:
            while True:
                part = fh.read(min(65536, remaining + 1))
                if not part:
                    break
                remaining -= len(part)
                if remaining < 0:
                    raise StrictError("aggregate input byte budget exceeded; use a smaller run")
                size += len(part)
                digest.update(part)
                target.write(part)
        data[name] = target if spool else target.getvalue()
        if hashes is not None:
            hashes[name] = digest.hexdigest()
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
    return manifest, data, problems, manifest_sha


def pct(values):
    """nearest-rank percentiles; None if no samples"""
    if not values:
        return None
    s = sorted(values)

    def rank(p):
        k = max(1, -(-len(s) * p // 100))  # ceil(n*p/100)
        return s[int(k) - 1]
    return {"n": len(s), "p50": rank(50), "p95": rank(95), "p99": rank(99),
            "p99_9": s[(999 * len(s) - 1) // 1000], "max": s[-1]}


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
            groups[num] = parse_group(num, body)
    return sources, domains, faults, groups


def parse_duration(text):
    """Same grammar as cg_parse_duration_ns: digits, then nothing, ns, us, ms or s."""
    m = re.fullmatch(r"([0-9]{1,31})(ns|us|ms|s)?", text)
    if m is None:
        raise StrictError(f"config.conf: invalid duration {text!r}")
    v = int(m[1]) * {None: 1, "ns": 1, "us": 1000, "ms": 1000000, "s": 1000000000}[m[2]]
    if v > U64_MAX:
        raise StrictError(f"config.conf: duration out of range {text!r}")
    return v


def capacity_envelope(sources, groups):
    """S32-01, independent of cg_config_envelope(): need = ceil(rate_hz x (retention + tolerance)) + 2
    slots per group member; EXCEEDED beats UNDECLARED beats VERIFIED (docs/validation_contract.md)."""
    status = "VERIFIED"
    for g in groups.values():
        for member in g["members"].split(","):
            sid, _, tol = member.strip().partition("@")
            src = sources.get(int(sid), {})
            rate = float(src["rate_hz"].strip()) if "rate_hz" in src else 0.0
            if not rate > 0.0:
                status = "UNDECLARED" if status == "VERIFIED" else status
                continue
            horizon = float(parse_duration(src.get("retention", "2s").strip())) + float(parse_duration(tol.strip() or "0"))
            n = rate * horizon / 1e9
            need = (math.ceil(n) if n < 1e15 else 2**64) + ENVELOPE_RESERVE
            if need > BUFFER_SLOTS:
                status = "EXCEEDED"
    return status


def parse_group(num, body):
    """S32-06: a group without reference or members is a configuration error, never a KeyError later.
    The parsed contract is kept under '_reference', '_members' and '_max_skew_ns' next to the raw keys."""
    try:
        ref = int(body["reference"].strip())
        members = [int(x.split("@")[0]) for x in body["members"].split(",") if x.strip()]
    except (KeyError, ValueError):
        raise StrictError(f"config.conf: [group {num}] needs a numeric reference and members") from None
    if not members:
        raise StrictError(f"config.conf: [group {num}] needs members")
    body["_reference"], body["_members"] = ref, members
    try:
        body["_tolerances"] = [parse_duration(x.split("@")[1].strip()) if "@" in x else None
                               for x in body["members"].split(",") if x.strip()]
    except (ValueError, StrictError):
        body["_tolerances"] = [None] * len(members)
    body["_max_skew_ns"] = parse_duration(body["max_skew"].strip()) if "max_skew" in body else 0
    return body


def execution_status(run_dir, run_id, receipt=None):
    """Supervisor outcome is separate from the sealed evidence (manual runs may omit it).
    With receipt, records the digest of the exact bytes parsed here and the parsed fields."""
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
        receipt["supervisor_sha256"] = hashlib.sha256(raw).hexdigest()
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
        receipt["supervisor_fields"] = fields
    return status


def check_attempts(batches, client):
    """Server-side history of every logical request: contiguous BUSY replies (nothing accepted), then
    exactly one OK whose accepted + rejected is the batch size, or BUSY to the end when the client
    dropped the batch (one per dropped_batches). Totals must equal the client summary."""
    pending, done = {}, set()
    accepted = rejected = 0
    for row in batches:
        req, size = row["request_id"], row["frames"]
        a, b = row["accepted"], row["rejected"]
        expected, original = pending.get(req, (1, size))
        if req in done or row["attempt"] != expected or size != original or size <= 0:
            raise StrictError("batches.csv: invalid retry sequence or changed batch size")
        if row["status"] == STATUS_BUSY and a == b == 0:
            pending[req] = (expected + 1, size)
        elif row["status"] == 0 and a + b == size:
            pending.pop(req, None)
            done.add(req)
            accepted += a
            rejected += b
        else:
            raise StrictError("batches.csv: inconsistent batch acknowledgement")
    if len(pending) != client["dropped_batches"]:
        raise StrictError("batches.csv: unresolved BUSY requests != dropped_batches")
    if (len(batches), accepted, rejected) != (client["batch_attempts"], client["frames_accepted"], client["frames_rejected"]):
        raise StrictError("batches.csv: attempt ledger differs from the client summary")


def check_ipc_pairs(batches, ipc):
    """QNX: every client attempt pairs with the server row of the same (request_id, attempt)."""
    pending = {(b["request_id"], b["attempt"]): b for b in batches}
    for r in ipc:
        b = pending.pop((r["request_id"], r["attempt"]), None)
        if b is None or r["status"] < 0:
            raise StrictError("ipc.csv: unconfirmed IPC attempt in a complete run")
        for cli, srv in (("frames", "frames"), ("status", "status"), ("accepted", "accepted"),
                         ("rejected", "rejected"), ("server_receive_ns", "arrival_ns"), ("server_core_ns", "core_ns")):
            if r[cli] != b[srv]:
                raise StrictError(f"ipc.csv: client and server disagree on {cli}")
    if pending:
        raise StrictError("ipc.csv: missing IPC acknowledgement")


def validate(run_dir, mode, allow_incomplete):
    with ExitStack() as spools:
        return validate_snapshot(run_dir, mode, allow_incomplete, spools)


def validate_snapshot(run_dir, mode, allow_incomplete, spools):
    hashes = {}
    manifest, data, problems, manifest_sha = load_verified(run_dir, mode, allow_incomplete, spools, hashes)
    head = validate_head(run_dir, mode, allow_incomplete, manifest, data, problems, manifest_sha, hashes)
    server, client, legacy, run_id, receipt, execution, config = head
    return validate_rows(run_dir, mode, allow_incomplete, manifest, data, problems, head)


def validate_head(run_dir, mode, allow_incomplete, manifest, data, problems, manifest_sha, hashes):
    """Summaries, cross-file hashes, supervisor record and receipt: everything but the CSV rows.
    Shared by the exact reader and the streaming verifier (tools/stream_verify.py)."""
    server = load_json_blob("server_summary.json", data.get("server_summary.json"))
    client = load_json_blob("client_summary.json", data.get("client_summary.json"))
    legacy = server.get("schema") == SERVER_SCHEMA_LEGACY
    for name, summ, keys in (("server", server, SERVER_IDENTITY), ("client", client, CLIENT_IDENTITY)):
        for key in keys:
            if key in summ and type(summ[key]) is not str:
                raise StrictError(f"{name}: identity field {key} is not a JSON string")
    if server.get("schema") not in (SERVER_SCHEMA, SERVER_SCHEMA_LEGACY):
        raise StrictError("server summary schema mismatch")
    if client.get("schema") != (CLIENT_SCHEMA_LEGACY if legacy else CLIENT_SCHEMA):
        raise StrictError("client summary schema mismatch")
    for name, summ in (("server", server), ("client", client)):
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
    server_keys = SERVER_COUNTERS + (() if legacy else SERVER_COUNTERS_V3 + tuple(f"samples_lost_{r}" for r in LOSS_REASONS))
    for name, summ, keys in (("server", server, server_keys), ("client", client, CLIENT_COUNTERS_V2 if legacy else CLIENT_COUNTERS)):
        for key in keys:
            if type(summ.get(key)) is not int or not 0 <= summ[key] <= U64_MAX:
                raise StrictError(f"{name}: missing or invalid counter {key}")
    if not legacy:
        # R32-02: retries are sent attempts, BUSY replies are received replies
        b, a, busy, r, dr = (client[k] for k in ("batches", "batch_attempts", "busy_replies", "retry_attempts", "dropped_batches"))
        if r > busy or r > a or a - r > b:
            raise StrictError("client: batch_attempts, retry_attempts and busy_replies are inconsistent")
        if client.get("status") == "COMPLETE" and busy != r + dr:
            raise StrictError("client: busy_replies != retry_attempts + dropped_batches")
        if client.get("status") == "COMPLETE" and (client["skipped_operations"] or client["failed_operations"]
                                                   or client.get("outcome") != "COMPLETE"):
            raise StrictError("client: COMPLETE with a skipped or failed operation, or another automaton outcome")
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
    # S-08: a consistency receipt over the exact manifest bytes and supervisor record read in
    # this validation. It lives outside the run directory, so the manifest never covers it.
    receipt = {"schema": RECEIPT_SCHEMA, "run_id": run_id, "mode": mode, "manifest_sha256": manifest_sha,
               "canonical_manifest_sha256": hashlib.sha256(canonical_json(manifest)).hexdigest() if manifest is not None else None,
               "manifest_status": manifest.get("status") if manifest is not None else "MISSING",
               "server_schema": server.get("schema"), "client_schema": client.get("schema"),
               "server_status": server.get("status"), "client_status": client.get("status"),
               "client_outcome": client.get("outcome"), "supervisor_sha256": None, "supervisor_fields": None}
    execution = execution_status(run_dir, run_id, receipt)
    receipt["execution"] = execution
    if execution not in ("COMPLETE", "NOT_RECORDED"):
        problems.append(f"supervisor status is {execution}")
    if problems and not allow_incomplete:
        raise StrictError("; ".join(problems[:4]))
    config = load_config(data.get("config.conf") or b"")
    if not legacy and server.get("capacity_envelope") != capacity_envelope(config[0], config[3]):
        raise StrictError("server: capacity_envelope differs from the config.conf snapshot")
    return server, client, legacy, run_id, receipt, execution, config


def validate_rows(run_dir, mode, allow_incomplete, manifest, data, problems, head):
    server, client, legacy, run_id, receipt, execution, config = head
    row_budget = [MAX_TOTAL_ROWS]
    events = read_csv("events.csv", data.pop("events.csv", None), EVENTS_HEADER, EVENTS_TYPES, row_budget=row_budget)
    windows = read_csv("windows.csv", data.pop("windows.csv", None), WINDOWS_HEADER_V2 if legacy else WINDOWS_HEADER,
                       WINDOWS_TYPES_V2 if legacy else WINDOWS_TYPES, row_budget=row_budget)
    if legacy:
        # V3.2 recorded no loss ledger: completeness of the selection cannot be decided afterwards.
        # Read only; tools/rerun_legacy.py regenerates a host run under the current schema.
        for w in windows:
            w["evidence"], w["verdict"], w["evidence_flags"] = "UNKNOWN", "INDETERMINATE", None
    batches = read_csv("batches.csv", data.pop("batches.csv", None), BATCHES_HEADER, BATCHES_TYPES, row_budget=row_budget)
    ipc = read_csv("ipc.csv", data.pop("ipc.csv", None), IPC_HEADER, IPC_TYPES, row_budget=row_budget) if mode == "qnx" else None
    scenario = read_csv("scenario.csv", data.pop("scenario.csv", None), SCENARIO_HEADER, SCENARIO_TYPES, row_budget=row_budget)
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
    check_window_ledger(server, events, windows, legacy, config[3])
    if len(batches) != server.get("log_batches_written"):
        raise StrictError("batches.csv rows != log_batches_written")
    if ipc is not None and len(ipc) != client.get("batch_attempts"):
        raise StrictError("ipc.csv rows != batch_attempts")
    if ipc is not None and not legacy and sum(r["status"] == STATUS_BUSY for r in ipc) != client["busy_replies"]:
        raise StrictError("ipc.csv BUSY rows != busy_replies")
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
        if any(n > 1 for n in ikeys.values()) or any(r["request_id"] < 1 or r["attempt"] < 1 for r in ipc):
            raise StrictError("ipc.csv (request_id, attempt) is not unique and positive: correlation impossible")
    if not allow_incomplete and not legacy:
        check_attempts(batches, client)
        if ipc is not None:
            check_ipc_pairs(batches, ipc)
    if allow_incomplete:
        problems.append("diagnostic mode skips strict cross-checks")
    seal_receipt(receipt, problems)
    return {"receipt": receipt, "manifest": manifest, "problems": problems, "execution_status": execution, "legacy_schema": legacy, "server": server, "client": client, "events": events,
            "windows": windows, "batches": batches, "ipc": ipc, "scenario": scenario, "config": config}


def canonical_json(obj):
    return json.dumps(obj, sort_keys=True, separators=(",", ":")).encode()


def terminal_status(validation, execution):
    """One word for the whole run: the evidence verdict and the supervisor verdict combined."""
    if validation != "VERIFIED":
        return "UNVERIFIED"
    return {"COMPLETE": "COMPLETE", "NOT_RECORDED": "COMPLETE_UNSUPERVISED"}.get(execution, "INCOMPLETE")


def seal_receipt(receipt, problems):
    receipt["validation"] = "UNVERIFIED" if problems else "VERIFIED"
    receipt["terminal_status"] = terminal_status(receipt["validation"], receipt["execution"])
    receipt.pop("sha256", None)
    receipt["sha256"] = hashlib.sha256(canonical_json(receipt)).hexdigest()


def load_run(run_dir, mode, allow_incomplete=False):
    """The single entry point for tools that read a run (analyze_run, plot_metrics): everything it
    returns comes from files whose size and SHA-256 matched the manifest (unless allow_incomplete,
    in which case run["problems"] lists what was not verified)."""
    try:
        return validate(run_dir, mode, allow_incomplete)
    except (UnicodeError, csv.Error, ValueError, TypeError, KeyError, MemoryError, RecursionError, OverflowError) as exc:
        raise StrictError(f"invalid or oversized run: {type(exc).__name__}") from exc


def window_matches_config(w, groups):
    """S32-02: the status follows from the bounds and the sealed group contract, not from the row alone."""
    g = groups.get(w["group_id"])
    if g is None or g["_reference"] != w["ref_source"] or len(g["_members"]) != w["members"]:
        return False
    limit = g["_max_skew_ns"]
    if w["status"] in ("ABORTED", "INCOMPLETE"):
        return True
    lower, upper = w["skew_lower_ns"], w["skew_upper_ns"]
    if w["status"] == "OK":
        return upper <= limit
    if w["status"] == "SKEW_EXCEEDED":
        return lower > limit
    return lower <= limit < upper


def outcome_value(w):
    """Value of the window's outcome event: the skew, or the number of missing members."""
    return w["members"] - w["matched"] if w["status"] == "INCOMPLETE" else w["skew_ns"]


class Selection:
    """WINDOW_MEMBER events of one window (V3.3): the reference first, then distinct group members
    within tolerance, all before the outcome event; value = |capture - reference|. check() re-measures
    the skew and its exact bounds from these samples by brute force over all pairs."""

    def __init__(self):
        self.samples = []

    def add(self, e, w, groups, outcome_seen):
        g = groups.get(w["group_id"]) if groups is not None else None
        t, unc, ref = e["capture_ns"], e["uncertainty_ns"], e["ref_ns"]
        ok = (not outcome_seen and g is not None and e["map_valid"] == 1 and t is not None and unc is not None
              and ref == w["ref_ns"] and e["value"] == abs(t - ref))
        if ok and not self.samples:
            ok = (e["source_id"] == w["ref_source"] and t == w["ref_ns"] and e["sequence"] == w["ref_sequence"]
                  and e["boot_id"] == w["ref_boot_id"])
        elif ok:
            src = e["source_id"]
            ok = src in g["_members"] and src not in [s[0] for s in self.samples[1:]]
            if ok:
                tol = g.get("_tolerances", [None] * len(g["_members"]))[g["_members"].index(src)]
                ok = tol is None or e["value"] <= tol
        if not ok:
            raise StrictError(f"events.csv: WINDOW_MEMBER of window {w['window_id']} inconsistent with its window "
                              "(order, source, reference or distance)")
        self.samples.append((e["source_id"], t, max(t - unc, 0), min(t + unc, 2**64 - 1)))

    def check(self, w):
        n = len(self.samples)
        if w["status"] == "ABORTED":
            ok = n == 0
        elif n != w["matched"] + 1:
            ok = False
        elif w["status"] == "INCOMPLETE":
            ok = True
        else:
            ts = [s[1] for s in self.samples]
            lo = [s[2] for s in self.samples]
            hi = [s[3] for s in self.samples]
            upper = max((hi[i] - lo[j] for i in range(n) for j in range(n) if i != j), default=0)
            lower = max(0, max(lo) - min(hi))
            ok = (w["skew_ns"], w["skew_lower_ns"], w["skew_upper_ns"]) == (max(ts) - min(ts), lower, upper)
        if not ok:
            raise StrictError(f"events.csv: the WINDOW_MEMBER selection of window {w['window_id']} does not "
                              "reproduce its count, skew or bounds")


def check_window_ledger(server, events, windows, legacy=False, groups=None):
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
        if groups is not None and not window_matches_config(w, groups):
            raise StrictError("windows.csv: status contradicts the bounds and the group's max_skew, reference or members")
        if not legacy:
            flags = w["evidence_flags"]
            if w["evidence"] not in EVIDENCE or w["verdict"] not in VERDICTS or not u64(flags) or flags > 15:
                raise StrictError("windows.csv: unknown evidence / verdict / flags")
            if w["verdict"] != window_verdict(w["status"], w["evidence"]):
                raise StrictError("windows.csv: verdict contradicts status and evidence")
            if w["pressure"] != int(bool(flags & (EVF_LOSS | EVF_CONTRACT))):
                raise StrictError("windows.csv: pressure contradicts evidence_flags")
            if w["status"] == "ABORTED":
                ok = w["evidence"] == "UNKNOWN" and flags == 0
            else:
                ok = w["evidence"] != "UNKNOWN" and (w["evidence"] == "COMPLETE") == (flags == 0)
            if flags & EVF_EARLY_CLOSE and w["close_reason"] not in ("OVERFLOW", "DISCONNECT"):
                ok = False
            if not ok:
                raise StrictError("windows.csv: evidence contradicts flags or status")
    for name in WINDOW_STATUSES:
        if sum(1 for w in windows if w["status"] == name) != server.get(f"windows_status_{name}"):
            raise StrictError(f"windows.csv: windows_status_{name} differs from the server summary")
    for name in CLOSE_REASONS:
        if sum(1 for w in windows if w["close_reason"] == name) != server.get(f"windows_reason_{name}"):
            raise StrictError(f"windows.csv: windows_reason_{name} differs from the server summary")
    if not legacy:
        for field, names in (("evidence", EVIDENCE), ("verdict", VERDICTS)):
            for name in names:
                if sum(1 for w in windows if w[field] == name) != server.get(f"windows_{field}_{name}"):
                    raise StrictError(f"windows.csv: windows_{field}_{name} differs from the server summary")
    by_key = {(w["session_id"], w["group_id"], w["window_id"]): w for w in windows}
    seen = Counter()
    selection = defaultdict(Selection)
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
        if e["event_type"] == "WINDOW_MEMBER":
            selection[key].add(e, w, groups, seen[key] > 0)
        if e["event_type"] in OUTCOME_STATUS:
            if OUTCOME_STATUS[e["event_type"]] != w["status"]:
                raise StrictError(f"events.csv: outcome of window {key} disagrees with windows.csv")
            if w["status"] != "ABORTED" and e["value"] != outcome_value(w):
                raise StrictError(f"events.csv: outcome event value of window {key} differs from the window's skew / missing members")
            seen[key] += 1
    if any(seen[k] != 1 for k in by_key):
        raise StrictError("events.csv: a window has no or several outcome events")
    if not legacy:
        for k, w in by_key.items():
            selection[k].check(w)


def metrics(mode, server, events, windows, batches, ipc, sources):
    out = {}
    ok = [b for b in batches if b["status"] == 0]
    busy = [b for b in batches if b["status"] == 2]
    out["busy_replies"] = len(busy)
    out["retry_attempts_seen_by_monitor"] = sum(b["attempt"] > 1 for b in batches)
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
        "pressure_flagged": sum(1 for w in windows if w["pressure"]),
        "by_evidence": dict(sorted(Counter(w["evidence"] for w in windows).items())),
        "by_verdict": dict(sorted(Counter(w["verdict"] for w in windows).items())),
        "close_latency_ns": pct([w["closed_arrival_ns"] - w["created_arrival_ns"] for w in windows
                                 if w["closed_arrival_ns"] >= w["created_arrival_ns"]]),
    }
    out["samples_evicted"] = server.get("samples_evicted")
    out["samples_lost"] = {r: server.get(f"samples_lost_{r}") for r in LOSS_REASONS}   # None on /2
    out["ledger_merges"] = server.get("ledger_merges")
    out["ref_contract_violations"] = server.get("ref_contract_violations")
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
        ref, mem = g["_reference"], g["_members"]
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
        # an input budget is not a verdict on the run: say so, and name the streaming verifier
        if "budget exceeded" in str(exc):
            print(f"analyze_run: RESOURCE_LIMIT ({exc}); tools/stream_verify.py verifies long runs", file=sys.stderr)
        else:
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
        "execution_status": run["execution_status"], "receipt": run["receipt"],
        "temporal_quality": "ANOMALIES_PRESENT" if any(e["event_type"] not in NOT_ANOMALY for e in events) else "NO_REPORTED_ANOMALIES",
        "integrity": run["receipt"]["validation"],
        "window_schema": "legacy /2: evidence UNKNOWN, regenerate with tools/rerun_legacy.py" if run["legacy_schema"] else "/3",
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
    print(f"  evidence: {m['windows']['by_evidence']}, verdict (max_skew): {m['windows']['by_verdict']}"
          f"{'  [legacy /2: evidence not recorded; regenerate with tools/rerun_legacy.py]' if run['legacy_schema'] else ''}")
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
