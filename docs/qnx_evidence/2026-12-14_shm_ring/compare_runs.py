"""Transport comparison of QNX runs: messages, frames per message, round trip, core time, log drain,
frame age, AGE_EXCEEDED and verdicts. Usage: compare_runs.py LABEL=RUN_DIR [LABEL=RUN_DIR ...]

Reads only files every run directory has (ipc.csv, events.csv, windows.csv, server_summary.json,
client_summary.json, run_status.txt). Prints one Markdown table."""
import csv
import json
import statistics
import sys
from collections import Counter
from pathlib import Path


def pct(values, q):
    v = sorted(values)
    return v[min(len(v) - 1, int(len(v) * q))] if v else 0


def row(label, d):
    d = Path(d)
    ipc = list(csv.DictReader(open(d / "ipc.csv", newline="")))
    rtt = [int(r["round_trip_ns"]) for r in ipc]
    frames = sum(int(r["frames"]) for r in ipc)
    core = sum(int(r["server_core_ns"]) for r in ipc)
    ages = [int(r["value"]) for r in csv.DictReader(open(d / "events.csv", newline=""))
            if r["event_type"] == "AGE_EXCEEDED"]
    verdicts = Counter(r["verdict"] for r in csv.DictReader(open(d / "windows.csv", newline="")))
    ss = json.load(open(d / "server_summary.json"))
    status = dict(line.split("=", 1) for line in (d / "run_status.txt").read_text().splitlines() if "=" in line)
    return (f"| {label} | {status.get('status')} ({status.get('elapsed_s')} s) | {len(ipc):,} | {frames:,} | "
            f"{frames / max(1, len(ipc)):.1f} | {statistics.median(rtt) / 1e6:.2f} / {pct(rtt, 0.99) / 1e6:.2f} ms | "
            f"{core / max(1, frames) / 1e3:.1f} us | {ss.get('drain_ns_total', 0) / 1e9:.2f} s | "
            f"{len(ages):,} | "
            + (f"{statistics.median(ages) / 1e9:.2f} / {max(ages) / 1e9:.2f} s" if ages else "-")
            + f" | {verdicts['PASS']} / {verdicts['FAIL']} / {verdicts['INDETERMINATE']} |")


print("| Run | Status (elapsed) | Messages | Frames | Frames per message | Round trip p50 / p99 | "
      "Core time per frame | Log drain total | `AGE_EXCEEDED` | Frame age p50 / max | PASS / FAIL / INDET |")
print("|---|---|---|---|---|---|---|---|---|---|---|")
for arg in sys.argv[1:]:
    label, path = arg.split("=", 1)
    print(row(label, path))
