#!/usr/bin/env python3
"""Checks a verified run against config/episodes/expected.json.

    check_episode.py RUN_DIR --mode host|qnx --episode NAME [--expected FILE]

The run is read through analyze_run.load_run (manifest and validation contract), then every selected
window must have the expected verdict (and flags, where listed), and the required counts must hold.
Host reference counts are printed for comparison. Exit 0 = as expected, 1 = differs, 2 = run rejected."""
import argparse
import csv
import json
import os
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402
import window_card  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def check(run, spec, run_dir=None):
    cards = {f"{c['group_id']}:{c['window_id']}": c for c in window_card.build(run)}
    counts = Counter(c["verdict"] for c in cards.values())
    problems = []
    for key, verdict in spec["windows"].items():
        c = cards.get(key)
        if c is None:
            problems.append(f"window {key}: not in the run")
        elif c["verdict"] != verdict:
            problems.append(f"window {key}: {c['verdict']} ({c['status']}), expected {verdict}")
    for key, flags in spec.get("flags", {}).items():
        c = cards.get(key)
        have = {f["flag"] for f in c["evidence_flags"]} if c else set()
        if not set(flags) <= have:
            problems.append(f"window {key}: flags {sorted(have)}, expected {flags}")
    if spec.get("events") and run_dir:
        with open(os.path.join(run_dir, "events.csv"), newline="") as f:
            ev = Counter(r["event_type"] for r in csv.DictReader(f))
        for name, n in spec["events"].items():
            if ev.get(name, 0) != n:
                problems.append(f"{name} events: {ev.get(name, 0)}, expected {n}")
    for verdict, n in spec.get("require", {}).items():
        if counts.get(verdict, 0) != n:
            problems.append(f"{verdict} windows: {counts.get(verdict, 0)}, expected {n}")
    return problems, counts, cards


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--episode", required=True)
    ap.add_argument("--expected", default=os.path.join(ROOT, "config", "episodes", "expected.json"))
    a = ap.parse_args()
    spec = json.load(open(a.expected))["episodes"][a.episode]
    try:
        run = ar.load_run(a.run_dir, a.mode)
    except ar.StrictError as exc:
        print(f"check_episode: REJECTED: {exc}")
        return 2
    problems, counts, cards = check(run, spec, a.run_dir)
    print(f"episode {a.episode}: receipt {run['receipt']['sha256'][:16]}…  terminal {run['receipt']['terminal_status']}")
    print("  counts " + ", ".join(f"{v} {counts.get(v, 0)} (host {spec['host_counts'][v]})" for v in ("PASS", "FAIL", "INDETERMINATE")))
    for key, verdict in spec["windows"].items():
        c = cards.get(key)
        print(f"  window {key}: {c['verdict'] if c else 'missing'} (expected {verdict})")
    for p in problems:
        print("  DIFFERS: " + p)
    print(f"episode {a.episode}: " + ("AS EXPECTED" if not problems else "DIFFERS"))
    return 0 if not problems else 1


if __name__ == "__main__":
    sys.exit(main())
