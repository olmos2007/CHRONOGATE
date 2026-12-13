#!/usr/bin/env python3
"""bench_summary.py - one row per benchmark run, from the index and the verified analysis reports.

    python3 tools/bench_summary.py BENCH.index.csv REPORT_DIR OUT.summary.csv

Every run of the index appears in the output, including failed, TIMEOUT and unanalysed ones (their
metric cells are empty and `included` is 0), so nothing is dropped silently. Metrics come only from
reports written by analyze_run.py in strict mode (integrity VERIFIED). Percentiles are samples of
one run, not worst-case bounds; QEMU and hardware platforms are kept apart by the `platform` column
and must not be pooled.
"""
import csv
import json
import os
import sys

COLUMNS = ["run_id", "platform", "load", "scenario", "batch", "rep", "status", "analysis", "included",
           "frames_per_batch", "rtt_ok_n", "rtt_ok_p50_ns", "rtt_ok_p99_ns", "rtt_ok_max_ns", "rtt_busy_n",
           "core_ok_p99_ns", "handler_p99_ns", "busy_batches", "tick_interval_max_ns", "late_ticks",
           "drain_ns_max", "drain_over_budget", "windows_closed", "windows_pressure", "windows_partial", "windows_fail",
           "samples_evicted", "anomalies"]


def get(d, *path):
    for k in path:
        if not isinstance(d, dict) or k not in d:
            return ""
        d = d[k]
    return "" if d is None else d


def main(argv):
    if len(argv) != 4:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    index_path, report_dir, out_path = argv[1:4]
    with open(index_path, newline="", encoding="utf-8") as fh:
        index = list(csv.DictReader(fh))
    rows, bad = [], 0
    for r in index:
        row = {k: r.get(k, "") for k in ("run_id", "platform", "load", "scenario", "batch", "rep", "status", "analysis")}
        row["included"] = 0
        rep_path = os.path.join(report_dir, r["run_id"] + ".json")
        if (r.get("status") == "COMPLETE" and r.get("exit") == "0"
                and r.get("analysis") == "ok" and os.path.exists(rep_path)):
            with open(rep_path, encoding="utf-8") as fh:
                rep = json.load(fh)
            if (rep.get("integrity") == "VERIFIED" and rep.get("mode") == "qnx"
                    and rep.get("run_id") == r["run_id"]):
                m = rep["metrics"]
                row.update({
                    "included": 1,
                    "frames_per_batch": json.dumps(m.get("frames_per_batch"), sort_keys=True).replace(",", ";"),
                    "rtt_ok_n": get(m, "rtt_ns_ok", "n"), "rtt_ok_p50_ns": get(m, "rtt_ns_ok", "p50"),
                    "rtt_ok_p99_ns": get(m, "rtt_ns_ok", "p99"), "rtt_ok_max_ns": get(m, "rtt_ns_ok", "max"),
                    "rtt_busy_n": get(m, "rtt_ns_busy", "n"),
                    "core_ok_p99_ns": get(m, "core_ns_ok_batches", "p99"), "handler_p99_ns": get(m, "handler_ns", "p99"),
                    "busy_batches": get(m, "server", "busy_batches"),
                    "tick_interval_max_ns": get(m, "server", "tick_interval_max_ns"),
                    "late_ticks": get(m, "server", "late_ticks"), "drain_ns_max": get(m, "server", "drain_ns_max"),
                    "drain_over_budget": get(m, "log_drain", "over_budget"),
                    "windows_closed": get(m, "windows", "closed"), "windows_pressure": get(m, "windows", "pressure_flagged"),
                    "windows_partial": get(m, "windows", "by_evidence", "PARTIAL") or 0,
                    "windows_fail": get(m, "windows", "by_verdict", "FAIL") or 0,
                    "samples_evicted": get(m, "samples_evicted"),
                    "anomalies": sum((m.get("anomalies_by_type") or {}).values()),
                })
            else:
                bad += 1
        rows.append(row)
    with open(out_path, "w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=COLUMNS, lineterminator="\n")
        w.writeheader()
        for row in rows:
            w.writerow({k: row.get(k, "") for k in COLUMNS})
    included = sum(1 for r in rows if r["included"])
    print(f"bench_summary: {len(rows)} runs, {included} with verified metrics -> {out_path}")
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
