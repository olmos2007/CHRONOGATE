"""Repeatable static scenario benchmark. No network or training needed."""
from collections import Counter
from pathlib import Path
import csv
import json
import subprocess
import sys

from lab_cases import CASES, experiment, fixture, trials

ROOT = Path(__file__).resolve().parents[1]


def main():
    demo = {}
    for case in CASES:
        p = ROOT / "example" / (case + "_lab.csv")
        fixture(p, case)
        demo[case] = experiment(p)
    out = ROOT / "results"
    rows = list(trials(range(301, 311)))
    with (out / "lab_trials.csv").open("w", encoding="utf-8", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    counts = {}
    for case in CASES:
        subset = [r for r in rows if r["case"] == case]
        counts[case] = {k: dict(Counter(str(r[k]) for r in subset)) for k in
                        ("status", "previous", "without_meter", "without_speed")}
    with open(out / "qnx_summary.json", "w", encoding="utf-8") as f:
        subprocess.run([sys.executable, "tools/avionics_sim.py", "twin", "example/twintarget",
                        "--mode", "qnx", "--evidence", "-o", "results/qnx_evidence.json"],
                       cwd=ROOT, check=True, stdout=f)
    q = json.loads((out / "qnx_evidence.json").read_bytes())
    data = dict(demo=demo, trials=len(rows), counts=counts,
                replay=Counter(r["status"] for r in q["evidence"]["windows"]))
    (out / "lab_summary.json").write_text(json.dumps(data, indent=2, allow_nan=False), encoding="utf-8")
    for k, v in counts.items():
        print(k, v["status"])
    print("Archived replay", data["replay"])


if __name__ == "__main__":
    main()

