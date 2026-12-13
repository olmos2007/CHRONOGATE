#!/usr/bin/env python3
"""Compares two verified runs window by window, keyed by the stable reference event.

    run_diff.py RUN_A RUN_B --mode host|qnx [--mode-b host|qnx] [--json FILE]

Windows are matched by (group, reference source, reference generation, reference sequence), not by
window_id, which shifts as soon as one window more or less is opened. For each pair: verdict, status,
evidence, the selection (source, generation, sequence of every selected sample, from WINDOW_MEMBER),
skew and the bounds L, U. The comparison is useful precisely when the totals agree: two windows can
swap samples while every counter stays the same.

What changed is classified from the sealed inputs (config.conf and scenario.csv digests):
  CONFIGURATION  the configurations differ;
  INPUT          same configuration, different scenario;
  IMPLEMENTATION same configuration and scenario: the monitor (or its platform timing) decided
                 differently.
Exit 0 = no window differs, 1 = differences, 2 = a run did not verify."""
import argparse
import json
import os
import sys
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402
import window_card  # noqa: E402

FIELDS = ("verdict", "status", "evidence", "selection", "skew_ns", "lower_ns", "upper_ns")


def keyed(run):
    out = {}
    for c in window_card.build(run):
        r = c["reference"]
        key = (c["group_id"], r["source_id"], r["boot_id"], r["sequence"])
        c["selection"] = [f"{s['source']}#{s['sequence']}@{s['boot_id']}" for s in c["samples"][1:]]
        out[key] = c
    return out


def diff(a, b):
    ma, mb = a["manifest"], b["manifest"]
    same_cfg = ma.get("file.config.conf.sha256") == mb.get("file.config.conf.sha256")
    same_scn = ma.get("file.scenario.csv.sha256") == mb.get("file.scenario.csv.sha256")
    cause = "IMPLEMENTATION" if same_cfg and same_scn else ("CONFIGURATION" if not same_cfg else "INPUT")
    ka, kb = keyed(a), keyed(b)
    changed = []
    for key in sorted(set(ka) | set(kb), key=lambda k: (ka.get(k) or kb.get(k))["reference"]["ref_ns"]):
        ca, cb = ka.get(key), kb.get(key)
        name = f"group {key[0]} ref {(ca or cb)['reference']['source']}#{key[3]}@{key[2]}"
        if ca is None or cb is None:
            changed.append({"window": name, "only_in": "A" if cb is None else "B"})
            continue
        fields = {f: [ca[f], cb[f]] for f in FIELDS if ca[f] != cb[f]}
        if fields:
            changed.append({"window": name, "window_id": [ca["window_id"], cb["window_id"]],
                            "ref_ns": ca["reference"]["ref_ns"], "changes": fields})
    totals = {"A": dict(Counter(c["verdict"] for c in ka.values())), "B": dict(Counter(c["verdict"] for c in kb.values()))}
    return {"schema": "chronogate.run_diff/1", "cause": cause if changed else "NONE",
            "same_configuration": same_cfg, "same_scenario": same_scn,
            "receipts": [a["receipt"]["sha256"], b["receipt"]["sha256"]],
            "totals": totals, "totals_equal": totals["A"] == totals["B"],
            "windows_compared": len(set(ka) & set(kb)), "differences": changed,
            "first_difference": changed[0] if changed else None}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_a")
    ap.add_argument("run_b")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--mode-b", choices=("qnx", "host"))
    ap.add_argument("--json")
    x = ap.parse_args()
    try:
        a, b = ar.load_run(x.run_a, x.mode), ar.load_run(x.run_b, x.mode_b or x.mode)
    except ar.StrictError as exc:
        print(f"run_diff: REJECTED: {exc}", file=sys.stderr)
        return 2
    d = diff(a, b)
    if x.json:
        json.dump(d, open(x.json, "w"), indent=1)
    print(f"cause: {d['cause']}  (configuration {'same' if d['same_configuration'] else 'DIFFERENT'}, "
          f"scenario {'same' if d['same_scenario'] else 'DIFFERENT'})")
    print(f"totals A {d['totals']['A']}  B {d['totals']['B']}  {'equal' if d['totals_equal'] else 'DIFFERENT'}; "
          f"{d['windows_compared']} windows compared, {len(d['differences'])} differ")
    for c in d["differences"]:
        if "only_in" in c:
            print(f"  {c['window']}: only in run {c['only_in']}")
        else:
            print(f"  {c['window']} (window {c['window_id'][0]} / {c['window_id'][1]}): " +
                  "; ".join(f"{k} {v[0]} -> {v[1]}" for k, v in c["changes"].items()))
    return 1 if d["differences"] else 0


if __name__ == "__main__":
    sys.exit(main())
