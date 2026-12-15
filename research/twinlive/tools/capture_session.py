"""Capture an actual line-oriented subprocess, e.g. ssh or a local generator.
Use a new folder for each trial. The transport must flush one CSV line at a time.
"""
import argparse
import csv
import json
from pathlib import Path
import subprocess
import time

from live import Live


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--independent-inventory", action="store_true")
    ap.add_argument("directory", type=Path)
    ap.add_argument("producer", nargs=argparse.REMAINDER)
    args = ap.parse_args()
    if not args.producer:
        ap.error("missing producer")
    root = args.directory
    root.mkdir(exist_ok=False, parents=True)
    with (root / "producer.log").open("w") as stderr, (root / "input.csv").open("w", newline="") as raw, (
            root / "events.jsonl").open("w", encoding="utf-8") as dest, subprocess.Popen(
                args.producer, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                stderr=stderr, text=True, encoding="utf-8") as proc:
        def capture():
            for line in proc.stdout:
                raw.write(line)
                yield line

        reader = csv.DictReader(capture(), strict=True)
        monitor = Live(reader.fieldnames or [], independent=args.independent_inventory)
        start = None
        for row in reader:
            now = time.perf_counter_ns()
            if start is None:
                start = now
            decision = monitor.push(row)
            decision["received_ms"] = (now-start)/1e6
            decision["emitted_ms"] = (time.perf_counter_ns()-start)/1e6
            print(json.dumps(decision, allow_nan=False), file=dest, flush=True)
        if proc.wait() or not monitor.frames:
            raise SystemExit("producer failed or empty input, see producer.log")
        summary = monitor.finish()
        summary["capture_duration_ms"] = (time.perf_counter_ns()-start)/1e6
        (root / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf8")
        print(summary["events"])


if __name__ == "__main__":
    main()

