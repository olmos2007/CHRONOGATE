"""Audit the standard vibration fixture without changing the monitor verdicts."""
import argparse
from collections import Counter
import json
from statistics import median, quantiles

from analyze_run import load_run


def key(row):
    return row["source_id"], row["boot_id"], row["sequence"]


def audit(run):
    if run["receipt"]["terminal_status"] != "COMPLETE":
        raise ValueError("supervised COMPLETE run required")
    scenario = {key(r): r for r in run["scenario"]}
    injected = {k for k, r in scenario.items() if r["fault"] == "delay"}
    if (len(scenario) != 37810 or len(run["scenario"]) != len(scenario)
            or injected != {(3, 1, n) for n in range(8960, 9088)}):
        raise ValueError("expected the supplied vibration scenario")
    ages = {}
    late = set()
    for row in run["events"]:
        k = key(row)
        if row["event_type"] == "ACCEPT":
            if k in ages or row["age_ns"] is None:
                raise ValueError("duplicate or unmapped ACCEPT")
            ages[k] = row["age_ns"]
        elif row["event_type"] == "AGE_EXCEEDED":
            if k in late:
                raise ValueError("duplicate AGE_EXCEEDED")
            late.add(k)
    if ages.keys() != scenario.keys() or not late <= ages.keys():
        raise ValueError("frame identities differ")
    other = late - injected
    normal_ms = [age / 1e6 for k, age in ages.items() if k not in injected]
    return dict(run=run["receipt"]["run_id"], receipt=run["receipt"]["sha256"],
                accepted=len(ages), late=len(late), delayed_late=len(late & injected),
                other_late=len(other), other_by_source=dict(Counter(k[0] for k in other)),
                other_first_50ms=sum(scenario[k]["capture_offset_ns"] < 50_000_000 for k in other),
                normal_p99_ms=round(quantiles(normal_ms, n=100)[98], 3),
                drain_ms=round(run["server"]["drain_ns_total"] / 1e6, 3),
                median_core_us=round(median(b["core_ns"] for b in run["batches"]) / 1000, 3),
                verdicts=dict(Counter(w["verdict"] for w in run["windows"])))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("runs", nargs="+")
    args = parser.parse_args()
    print(json.dumps([audit(load_run(path, "qnx")) for path in args.runs], indent=2))

