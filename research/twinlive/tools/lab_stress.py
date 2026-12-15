"""Deliberately violate the meter trust assumption in the paired-sensor case."""
import csv
import tempfile
from pathlib import Path
from collections import Counter

from lab_cases import experiment, fixture


def main():
    out = Path(__file__).resolve().parents[1] / "results" / "meter_stress.csv"
    with tempfile.TemporaryDirectory() as tmp, out.open("w", newline="", encoding="utf-8") as log:
        writer = csv.writer(log)
        writer.writerow(["seed", "period", "meter_gain_error_pct", "status", "loss_pct"])
        p = Path(tmp) / "counter.csv"
        for period, error in [("all", x) for x in (0., .005, .015, .025, 1/.96 - 1)] + [
                ("after_12s", 1/.96 - 1)]:
            counts = Counter()
            for seed in range(600, 610):
                fixture(p, "paired_bias", seed, 75)
                with p.open() as stream:
                    records = list(csv.reader(stream))
                anchor = float(records[241][-1]) if period == "after_12s" else 0.
                for row in records[1:]:
                    m = float(row[-1])
                    row[-1] = m + max(0., m-anchor) * error
                with p.open("w", newline="") as stream:
                    csv.writer(stream).writerows(records)
                result = experiment(p)["audit"]
                counts[result["status"]] += 1
                writer.writerow([seed, period, error * 100, result["status"], result.get("loss_pct")])
            print(period, round(error * 100, 3), dict(counts))


if __name__ == "__main__":
    main()

