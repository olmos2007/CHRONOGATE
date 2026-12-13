#!/usr/bin/env python3
"""Streaming verifier for long runs (V3.3 stage D3).

    stream_verify.py RUN --mode host|qnx [--quota ROWS] [--max-bytes N] [--json OUT]

The exact reader (analyze_run.load_run) holds every parsed row, within a 128 MiB / 250,000-row
budget. This verifier applies the same strict contract in one pass with bounded memory:

  * every file is hashed while it is copied into a private spooled snapshot (memory up to 1 MiB
    per file, then temporary disk), and only the snapshot is parsed: no second read, no TOCTOU;
  * the summaries, hashes, supervisor record and receipt are checked by the very code the exact
    reader uses (analyze_run.validate_head);
  * the CSV rows are checked one at a time. Joins that the exact reader does with whole-file
    dictionaries are merge joins with a bounded look-ahead: windows <-> outcome events,
    server batches <-> client IPC attempts, and the BUSY/OK history of each request;
  * percentiles are exact up to the quota of kept values, otherwise reported as RESOURCE_LIMIT.

Verdicts: VERIFIED (same receipt as the exact reader, byte for byte), REJECTED (a contract
violation, as the exact reader would report), RESOURCE_LIMIT (the look-ahead or byte quota was
exceeded, or the file order needs a full-file join: nothing is claimed either way; use the exact
reader on a smaller run). A run written by the monitor holds one window in the join at a time
(a window's outcome event is its last event), and one server batch per IPC attempt. Exit codes: 0 VERIFIED, 2 REJECTED, 4 RESOURCE_LIMIT.
"""
import argparse
import io
import json
import os
import sys
from collections import Counter
from contextlib import ExitStack

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402
from analyze_run import StrictError  # noqa: E402

DEFAULT_QUOTA = 65536


class ResourceLimit(Exception):
    pass


def rows(name, blob, header, types):
    if blob is None:
        raise StrictError(f"missing {name}")
    if hasattr(blob, "seek"):
        blob.seek(0)
        stream = blob
    else:
        stream = io.BytesIO(blob)
    lines = io.TextIOWrapper(stream, encoding="utf-8", newline="")
    return ar.iter_csv_rows(name, lines, header, types)


class Kept:
    """Values kept for exact percentiles, up to the quota."""

    def __init__(self, quota):
        self.quota, self.values, self.over = quota, [], False

    def add(self, v):
        if self.over:
            return
        if len(self.values) >= self.quota:
            self.over, self.values = True, []
        else:
            self.values.append(v)

    def result(self):
        return "RESOURCE_LIMIT" if self.over else ar.pct(self.values)


def check_window_row(w, groups, legacy):
    """The per-row part of analyze_run.check_window_ledger: the same rules, for one row."""
    if w["status"] not in ar.WINDOW_STATUSES or w["close_reason"] not in ar.CLOSE_REASONS:
        raise StrictError(f"windows.csv: unknown status/reason {w['status']}/{w['close_reason']}")

    def u64(v):
        return type(v) is int and 0 <= v <= 2**64 - 1
    required = ("session_id", "group_id", "window_id", "ref_source", "ref_ns", "ref_sequence", "ref_boot_id",
                "created_arrival_ns", "closed_arrival_ns", "members", "matched", "pressure")
    if not all(u64(w[k]) for k in required) or min(w[k] for k in ("session_id", "group_id", "window_id")) == 0 or not (
            1 <= w["members"] <= 7 and 0 <= w["matched"] <= w["members"] and w["pressure"] in (0, 1)
            and w["closed_arrival_ns"] >= w["created_arrival_ns"]):
        raise StrictError("windows.csv: inconsistent window fields")
    bounds = (w["skew_lower_ns"], w["skew_ns"], w["skew_upper_ns"])
    if w["status"] == "ABORTED":
        valid = w["close_reason"] == "RESTART" and w["matched"] == 0 and w["pressure"] == 0 and all(v is None for v in bounds)
    elif w["status"] == "INCOMPLETE":
        valid = w["close_reason"] != "RESTART" and w["matched"] < w["members"] and all(v is None for v in bounds)
    else:
        valid = (w["close_reason"] != "RESTART" and w["matched"] == w["members"] and all(u64(v) for v in bounds)
                 and bounds[0] <= bounds[1] <= bounds[2])
    if not valid:
        raise StrictError("windows.csv: inconsistent window outcome fields")
    if not ar.window_matches_config(w, groups):
        raise StrictError("windows.csv: status contradicts the bounds and the group's max_skew, reference or members")
    if not legacy:
        flags = w["evidence_flags"]
        if w["evidence"] not in ar.EVIDENCE or w["verdict"] not in ar.VERDICTS or not u64(flags) or flags > 15:
            raise StrictError("windows.csv: unknown evidence / verdict / flags")
        if w["verdict"] != ar.window_verdict(w["status"], w["evidence"]):
            raise StrictError("windows.csv: verdict contradicts status and evidence")
        if w["pressure"] != int(bool(flags & (ar.EVF_LOSS | ar.EVF_CONTRACT))):
            raise StrictError("windows.csv: pressure contradicts evidence_flags")
        if w["status"] == "ABORTED":
            ok = w["evidence"] == "UNKNOWN" and flags == 0
        else:
            ok = w["evidence"] != "UNKNOWN" and (w["evidence"] == "COMPLETE") == (flags == 0)
        if flags & ar.EVF_EARLY_CLOSE and w["close_reason"] not in ("OVERFLOW", "DISCONNECT"):
            ok = False
        if not ok:
            raise StrictError("windows.csv: evidence contradicts flags or status")


class WindowJoin:
    """windows.csv read alongside events.csv. A window row is kept from the moment it is read
    until its outcome event was seen and the event stream has moved past its close time."""

    def __init__(self, it, run_id, groups, legacy, quota, tally):
        self.it, self.run_id, self.groups, self.legacy, self.quota = it, run_id, groups, legacy, quota
        self.buf, self.last_id, self.read, self.done = {}, {}, 0, False
        self.tally = tally
        self.peak = 0
        self.recent = []
        self.ordered = True              # events in non-decreasing arrival order (eviction allowed)
        self.last_arrival = 0

    def read_one(self):
        try:
            w = next(self.it)
        except StopIteration:
            self.done = True
            return None
        if self.legacy:
            w["evidence"], w["verdict"], w["evidence_flags"] = "UNKNOWN", "INDETERMINATE", None
        if w["run_id"] != self.run_id:
            raise StrictError(f"windows.csv contains rows of other runs: {[w['run_id']]}")
        check_window_row(w, self.groups, self.legacy)
        key = (w["session_id"], w["group_id"], w["window_id"])
        last = self.last_id.get(key[:2])
        if last is not None and key[2] == last:
            raise StrictError("windows.csv: duplicate (session, group, window_id)")
        if last is not None and key[2] < last:
            raise ResourceLimit("windows.csv is not in window order; a full-file join is needed")
        self.last_id[key[:2]] = key[2]
        self.read += 1
        self.tally["status"][w["status"]] += 1
        self.tally["reason"][w["close_reason"]] += 1
        if not self.legacy:
            self.tally["evidence"][w["evidence"]] += 1
            self.tally["verdict"][w["verdict"]] += 1
        self.tally["close_latency"].add(w["closed_arrival_ns"] - w["created_arrival_ns"])
        self.buf[key] = [w, 0, ar.Selection()]
        self.peak = max(self.peak, len(self.buf))
        if len(self.buf) > self.quota:
            raise ResourceLimit(f"more than {self.quota} windows held by the window/event join")
        return key

    def evict(self, arrival):
        """Windows whose outcome was seen before this arrival can no longer be referenced by a
        monitor-written run (the outcome is a window's last event); they leave the join."""
        if arrival < self.last_arrival:
            self.ordered = False
        self.last_arrival = max(self.last_arrival, arrival)
        if not self.ordered:
            return
        for key in [k for k, (w, n, _) in self.buf.items() if n == 1 and w["closed_arrival_ns"] < arrival]:
            del self.buf[key]

    def outcome_seen(self, key):
        """The outcome is a window's last event: release it at once, but remember the last few
        released windows so that a repeated outcome is still rejected, not just unprovable."""
        entry = self.buf.pop(key)
        self.recent.append((key, entry))
        if len(self.recent) > 4:
            self.recent.pop(0)

    def lookup(self, key):
        if key in self.buf:
            return self.buf[key]
        for k, entry in self.recent:
            if k == key:
                return entry
        last = self.last_id.get(key[:2])
        if last is not None and key[2] <= last:
            # read already and released, or never present: only a full-file join can tell
            raise ResourceLimit(f"event for window {key} after the window was released")
        while not self.done:
            k = self.read_one()
            if k == key:
                return self.buf[key]
        raise StrictError(f"events.csv: event for unknown window {key}")

    def finish(self):
        while not self.done:
            self.read_one()
        if any(entry[1] != 1 for entry in self.buf.values()):
            raise StrictError("events.csv: a window has no or several outcome events")


def verify(run_dir, mode, quota=DEFAULT_QUOTA, max_bytes=1 << 40):
    with ExitStack() as spools:
        hashes = {}
        manifest, data, problems, manifest_sha = ar.load_verified(run_dir, mode, False, spools, hashes, byte_budget=max_bytes)
        for name, blob in data.items():
            if not hasattr(blob, "seek") and len(blob) > ar.MAX_MANIFEST_BYTES:
                raise ResourceLimit(f"{name} exceeds {ar.MAX_MANIFEST_BYTES} bytes")
        head = ar.validate_head(run_dir, mode, False, manifest, data, problems, manifest_sha, hashes)
        server, client, legacy, run_id, receipt, execution, config = head
        groups = config[3]
        tally = {"status": Counter(), "reason": Counter(), "evidence": Counter(), "verdict": Counter(),
                 "events": Counter(), "close_latency": Kept(quota), "core_ok": Kept(quota)}
        wtypes = ar.WINDOWS_TYPES_V2 if legacy else ar.WINDOWS_TYPES
        whead = ar.WINDOWS_HEADER_V2 if legacy else ar.WINDOWS_HEADER
        join = WindowJoin(rows("windows.csv", data.pop("windows.csv", None), whead, wtypes),
                          run_id, groups, legacy, quota, tally)
        n_events = 0
        for e in rows("events.csv", data.pop("events.csv", None), ar.EVENTS_HEADER, ar.EVENTS_TYPES):
            n_events += 1
            if e["run_id"] != run_id:
                raise StrictError(f"events.csv contains rows of other runs: {[e['run_id']]}")
            if e["event_type"] not in ar.EVENT_TYPES:
                raise StrictError(f"unknown event type {e['event_type']!r}")
            tally["events"][e["event_type"]] += 1
            join.evict(e["arrival_ns"])
            if e["window_id"] is None:
                if e["close_reason"] or e["event_type"] in ar.OUTCOME_STATUS:
                    raise StrictError("events.csv: close_reason or outcome without window_id")
                continue
            key = (e["session_id"], e["group_id"], e["window_id"])
            entry = join.lookup(key)
            w = entry[0]
            if e["close_reason"] != w["close_reason"]:
                raise StrictError(f"events.csv: close reason of window {key} disagrees with windows.csv")
            if e["event_type"] == "WINDOW_MEMBER":
                entry[2].add(e, w, groups, entry[1] > 0)
            if e["event_type"] in ar.OUTCOME_STATUS:
                if ar.OUTCOME_STATUS[e["event_type"]] != w["status"]:
                    raise StrictError(f"events.csv: outcome of window {key} disagrees with windows.csv")
                if w["status"] != "ABORTED" and e["value"] != ar.outcome_value(w):
                    raise StrictError(f"events.csv: outcome event value of window {key} differs from the window's skew / missing members")
                entry[1] += 1
                if entry[1] > 1:
                    raise StrictError("events.csv: a window has no or several outcome events")
                if not legacy:
                    entry[2].check(w)
                if key in join.buf:
                    join.outcome_seen(key)
        join.finish()
        n_windows = join.read
        if manifest.get("file.events.csv.rows") != n_events or manifest.get("file.windows.csv.rows") != n_windows:
            raise StrictError("events.csv / windows.csv: row count differs from the manifest")
        if tally["events"]["ACCEPT"] != server["frames_accepted"]:
            raise StrictError("ACCEPT rows != frames_accepted")
        if n_events != server.get("log_events_written"):
            raise StrictError("events.csv rows != log_events_written")
        if n_windows != server.get("log_windows_written") or n_windows != server.get("windows_closed"):
            raise StrictError("windows.csv rows != windows_closed / log_windows_written")
        for name in ar.WINDOW_STATUSES:
            if tally["status"][name] != server.get(f"windows_status_{name}"):
                raise StrictError(f"windows.csv: windows_status_{name} differs from the server summary")
        for name in ar.CLOSE_REASONS:
            if tally["reason"][name] != server.get(f"windows_reason_{name}"):
                raise StrictError(f"windows.csv: windows_reason_{name} differs from the server summary")
        if not legacy:
            for field, names in (("evidence", ar.EVIDENCE), ("verdict", ar.VERDICTS)):
                for name in names:
                    if tally[field][name] != server.get(f"windows_{field}_{name}"):
                        raise StrictError(f"windows.csv: windows_{field}_{name} differs from the server summary")

        # batches (server) <-> ipc (client), and each request's BUSY/OK history
        bstate = {"n": 0, "busy": 0, "last_req": 0, "pending": {}, "accepted": 0, "rejected": 0}
        biter = rows("batches.csv", data.pop("batches.csv", None), ar.BATCHES_HEADER, ar.BATCHES_TYPES)

        def take_batch(b):
            bstate["n"] += 1
            if b["run_id"] != run_id:
                raise StrictError(f"batches.csv contains rows of other runs: {[b['run_id']]}")
            if mode == "host" and b["handler_ns"] != 0:
                raise StrictError("host run with non-zero handler_ns")
            if b["request_id"] < 1 or b["attempt"] < 1:
                raise StrictError("batches.csv (request_id, attempt) is not unique and positive: correlation impossible")
            if b["status"] == 0:
                tally["core_ok"].add(b["core_ns"])
            bstate["busy"] += b["status"] == ar.STATUS_BUSY
            req = b["request_id"]
            if req < bstate["last_req"]:
                raise ResourceLimit("batches.csv is not in request order; a full-file join is needed")
            if legacy:
                prev = bstate["pending"].get(req)
                if prev is not None and b["attempt"] <= prev:
                    raise ResourceLimit("batches.csv attempts out of order")
                bstate["pending"] = {req: b["attempt"]}
                bstate["last_req"] = req
                return
            # analyze_run.check_attempts, one row at a time
            pend = bstate["pending"]
            if req == bstate["last_req"] and req not in pend and bstate.get("done_last"):
                raise StrictError("batches.csv: invalid retry sequence or changed batch size")
            if req != bstate["last_req"]:
                bstate["done_last"] = False
            expected, original = pend.get(req, (1, b["frames"]))
            if b["attempt"] != expected or b["frames"] != original or b["frames"] <= 0:
                raise StrictError("batches.csv: invalid retry sequence or changed batch size")
            if b["status"] == ar.STATUS_BUSY and b["accepted"] == b["rejected"] == 0:
                pend[req] = (expected + 1, b["frames"])
            elif b["status"] == 0 and b["accepted"] + b["rejected"] == b["frames"]:
                pend.pop(req, None)
                bstate["done_last"] = True
                bstate["accepted"] += b["accepted"]
                bstate["rejected"] += b["rejected"]
            else:
                raise StrictError("batches.csv: inconsistent batch acknowledgement")
            # a request left BUSY (dropped) is final once a later request starts
            bstate["dropped"] = bstate.get("dropped", 0) + sum(1 for r in pend if r < req)
            for r in [r for r in pend if r < req]:
                del pend[r]
            bstate["last_req"] = req

        n_ipc = ipc_busy = 0
        if mode == "qnx":
            waiting = {}
            for r in rows("ipc.csv", data.pop("ipc.csv", None), ar.IPC_HEADER, ar.IPC_TYPES):
                n_ipc += 1
                if r["run_id"] != run_id:
                    raise StrictError(f"ipc.csv contains rows of other runs: {[r['run_id']]}")
                if r["request_id"] < 1 or r["attempt"] < 1:
                    raise StrictError("ipc.csv (request_id, attempt) is not unique and positive: correlation impossible")
                ipc_busy += r["status"] == ar.STATUS_BUSY
                key = (r["request_id"], r["attempt"])
                while key not in waiting:
                    b = next(biter, None)
                    if b is None:
                        raise StrictError("ipc.csv: unconfirmed IPC attempt in a complete run")
                    take_batch(b)
                    bkey = (b["request_id"], b["attempt"])
                    if bkey in waiting:
                        raise StrictError("batches.csv (request_id, attempt) is not unique and positive: correlation impossible")
                    waiting[bkey] = b
                    if len(waiting) > quota:
                        raise ResourceLimit(f"more than {quota} server batches waiting for their IPC attempt")
                b = waiting.pop(key)
                if r["status"] < 0:
                    raise StrictError("ipc.csv: unconfirmed IPC attempt in a complete run")
                for cli, srv in (("frames", "frames"), ("status", "status"), ("accepted", "accepted"),
                                 ("rejected", "rejected"), ("server_receive_ns", "arrival_ns"), ("server_core_ns", "core_ns")):
                    if r[cli] != b[srv]:
                        raise StrictError(f"ipc.csv: client and server disagree on {cli}")
            for b in biter:
                take_batch(b)
                waiting[(b["request_id"], b["attempt"])] = b
            if waiting:
                raise StrictError("ipc.csv: missing IPC acknowledgement")
        else:
            for b in biter:
                take_batch(b)
        if not legacy:
            dropped = bstate.get("dropped", 0) + len(bstate["pending"])
            if dropped != client["dropped_batches"]:
                raise StrictError("batches.csv: unresolved BUSY requests != dropped_batches")
            if (bstate["n"], bstate["accepted"], bstate["rejected"]) != (client["batch_attempts"], client["frames_accepted"], client["frames_rejected"]):
                raise StrictError("batches.csv: attempt ledger differs from the client summary")
        n_scen = sum(1 for _ in rows("scenario.csv", data.pop("scenario.csv", None), ar.SCENARIO_HEADER, ar.SCENARIO_TYPES))
        if manifest.get("file.batches.csv.rows") != bstate["n"] or (mode == "qnx" and manifest.get("file.ipc.csv.rows") != n_ipc):
            raise StrictError("batches.csv / ipc.csv: row count differs from the manifest")
        if bstate["n"] != server.get("log_batches_written"):
            raise StrictError("batches.csv rows != log_batches_written")
        if mode == "qnx" and n_ipc != client.get("batch_attempts"):
            raise StrictError("ipc.csv rows != batch_attempts")
        if mode == "qnx" and not legacy and ipc_busy != client["busy_replies"]:
            raise StrictError("ipc.csv BUSY rows != busy_replies")
        if server.get("frames_received") != client.get("frames_sent"):
            raise StrictError("server frames_received != client frames_sent")
        ar.seal_receipt(receipt, problems)
        summary = {"events": n_events, "events_by_type": dict(sorted(tally["events"].items())),
                   "windows": n_windows, "windows_by_status": dict(sorted(tally["status"].items())),
                   "windows_by_evidence": dict(sorted(tally["evidence"].items())),
                   "windows_by_verdict": dict(sorted(tally["verdict"].items())),
                   "batches": bstate["n"], "busy_replies_seen_by_monitor": bstate["busy"], "scenario_rows": n_scen,
                   "join_peak_windows": join.peak,
                   "close_latency_ns": tally["close_latency"].result(), "core_ns_ok_batches": tally["core_ok"].result()}
        return receipt, summary


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run")
    ap.add_argument("--mode", choices=("host", "qnx"), required=True)
    ap.add_argument("--quota", type=int, default=DEFAULT_QUOTA, help="rows held by any join, and values kept for percentiles")
    ap.add_argument("--max-bytes", type=int, default=1 << 40, help="total input bytes")
    ap.add_argument("--json")
    a = ap.parse_args()
    out = {"schema": "chronogate.stream_verify/1", "run_dir": os.path.basename(os.path.abspath(a.run)), "quota": a.quota}
    try:
        receipt, summary = verify(a.run, a.mode, a.quota, a.max_bytes)
        out.update(verdict="VERIFIED", receipt=receipt, summary=summary)
        code = 0
    except ResourceLimit as exc:
        out.update(verdict="RESOURCE_LIMIT", reason=str(exc))
        code = 4
    except StrictError as exc:
        out.update(verdict="REJECTED" if "byte budget" not in str(exc) else "RESOURCE_LIMIT", reason=str(exc))
        code = 2 if out["verdict"] == "REJECTED" else 4
    except (UnicodeError, ValueError, TypeError, KeyError, OverflowError, OSError) as exc:
        out.update(verdict="REJECTED", reason=f"invalid run: {type(exc).__name__}: {exc}")
        code = 2
    print(out["verdict"], out.get("reason", out.get("receipt", {}).get("sha256", "")))
    if a.json:
        with open(a.json, "w", encoding="utf-8") as fh:
            json.dump(out, fh, indent=2, sort_keys=True)
            fh.write("\n")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
