"""Rebuild review evidence offline. CLI tests fail the run on any regression."""
import csv
import difflib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import unittest
from collections import Counter

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT / "tools"))
from engine_stream import analyse_csv
from review_cases import exercise, write_plant


def save(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2, allow_nan=False), encoding="utf-8")


def review():
    os.chdir(ROOT)
    out = Path("results")
    out.mkdir(exist_ok=True)
    for label in ("healthy", "loss"):
        p = Path("example") / (label + ".csv")
        write_plant(p, label == "loss")
        save(out / (label + ".json"), analyse_csv(p))
    suite = unittest.defaultTestLoader.discover("tests/tools")
    stream = io.StringIO()
    result = unittest.TextTestRunner(stream=stream, verbosity=2).run(suite)
    (out / "tests.txt").write_text(stream.getvalue(), encoding="utf-8")
    print(stream.getvalue().strip().splitlines()[-3:])
    if not result.wasSuccessful():
        raise SystemExit(stream.getvalue())
    spec = importlib.util.spec_from_file_location("old", "original/avionics_sim.py")
    old = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(old)
    cases = ["healthy", "speed", "preexisting", "fuel", "heat", "loss", "recovery"]
    save(out / "comparison.json", [{"before": exercise(c, cls=old.Twin), "after": exercise(c)} for c in cases])
    for program, name in [("original", "baseline"), ("tools", "twin")]:
        with open(out / (name + "_summary.json"), "w", encoding="utf-8") as f:
            subprocess.run([sys.executable, program + "/avionics_sim.py", "twin",
                            "example/twintarget", "--mode", "qnx", "-o", str(out / (name + ".json"))],
                           stdout=f, check=True, env=dict(os.environ, PYTHONPATH=str(ROOT / "tools")))
    rows = []
    for case in cases:
        for speed in (45., 70., 85., 100.):
            for seed in range(100, 110):
                row = exercise(case, speed, seed, noisy=True)
                row.pop("counts")
                rows.append(dict(seed=seed, **row))
    with open(out / "noise.csv", "w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    summary = {}
    for case in cases:
        group = [r for r in rows if r["case"] == case]
        summary[case] = dict(trials=len(group), warnings=sum(r["alarm"] is not None for r in group),
                             paired=sum(r["confirmed"] is not None for r in group),
                             final=dict(Counter(r["final"] for r in group)))
    save(out / "noise_summary.json", summary)
    print(json.dumps(summary, indent=1))
    if (any(summary[c]["paired"] for c in ("healthy", "speed", "preexisting", "fuel", "heat"))
            or summary["healthy"]["warnings"] or summary["loss"]["paired"] != 40
            or summary["recovery"]["final"].get("nominal") != 40
            or summary["preexisting"]["final"].get("unavailable") != 40):
        raise SystemExit("Noise suite failed. Inspect results/noise.csv")
    replay = json.loads((out / "twin_summary.json").read_text())["twins"]["gated"]
    if (replay["calibration"]["state"] != "validated" or replay["false_alarm"]
            or replay["windows_used"] != 1040 or replay["both_channels_s"] is None
            or not 40 <= replay["first_alarm_s"] <= replay["both_channels_s"] <= 50):
        raise SystemExit("Archived timing fixture regression")
    from review_report import render
    render()
    differences = []
    for file in ["avionics_sim.py", "engine_health.py", "engine_stream.py", "review_cases.py",
                 "test_twin_review.py"]:
        dest = ("tests/tools/" if file.startswith("test") else "tools/") + file
        base = Path("original") / file
        before = base.read_text(encoding="utf-8").splitlines(True) if base.exists() else []
        differences.extend(difflib.unified_diff(before, Path(dest).read_text(encoding="utf-8").splitlines(True),
                                                "a/" + dest if before else "/dev/null", "b/" + dest))
    (out / "review.diff").write_bytes("".join(differences).encode("utf-8"))


if __name__ == "__main__":
    review()

