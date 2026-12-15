"""Generate adversarial paired CSVs and run the same input through both layers."""
import csv
import math
from pathlib import Path
import random
import tempfile

from engine_stream import analyse_csv

CASES = ("nominal", "n1_bias", "fuel_bias", "egt_bias", "loss", "paired_bias",
         "loss_and_n1", "meter_fault", "transient", "dropout")


def fixture(path, case, seed=170, speed=75, meter=True, check=True, loss=.04):
    """Same seed => identical noise on matched loss/paired-bias counterfactuals."""
    if case not in CASES:
        raise ValueError(case)
    rng = random.Random(seed)
    total = 0.
    previous = None
    with open(path, "w", encoding="utf-8", newline="") as f:
        writer = csv.writer(f)
        fields = ["time_s", "n1_pct", "fuel_kg_h", "egt_c", "verdict"]
        if check:
            fields.append("n1_check_pct")
        if meter:
            fields.append("tank_used_kg")
        writer.writerow(fields)
        for k in range(401):
            t = k / 20
            live = t >= 12
            n = speed + 6 * math.sin(max(t-10, 0) * 1.7)
            bias = -.8 if live and case in ("n1_bias", "loss_and_n1") else 0.
            level = loss if live and case in ("loss", "loss_and_n1", "paired_bias") else 0.
            if case == "transient" and t >= 18:
                level = .065
            true_loss = 0. if case == "paired_bias" else level
            expected_flow = 2400 * (n/100)**3
            physical = expected_flow / (1 - true_loss)
            # Meter integrates actual flow. Random gain error per interval,
            # independent of the primary sensor and the reported N1.
            if previous is not None:
                total += (physical + previous) * .025 / 3600 * (1 + rng.gauss(0, .002))
            previous = physical
            measured = expected_flow / (1 - level)
            heat = 400 + 5.5*n + 300*level/(1-level)
            if live and case == "fuel_bias":
                measured *= 1.05
            if live and case == "egt_bias":
                heat += 15
            ok = not (case == "dropout" and 18.1 <= t <= 18.3)
            # The CSV contains no injected labels or latent state.
            row = [t, n+bias+rng.gauss(0,.05), measured*(1+rng.gauss(0,.004)),
                   heat+rng.gauss(0,1.5), "PASS" if ok else "INDETERMINATE"]
            independent_n = n + rng.gauss(0,.05)
            if check:
                row.append(independent_n)
            if meter:
                row.append(round(total if case != "meter_fault" or t < 18 else total * .5, 7))
            writer.writerow(row)


def experiment(path):
    run = analyse_csv(path, evidence=True)
    last = run["evidence"]["windows"][-1]
    return dict(previous=run["series"][-1].get("diagnosis", run["series"][-1]["phase"]),
                previous_loss=run["series"][-1].get("estimated_loss_pct"),
                audit=last, history=[(w["time_s"], w["status"]) for w in run["evidence"]["windows"]])


def trials(seeds):
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "case.csv"
        for case in CASES:
            for seed in seeds:
                for speed in (48, 70, 95):
                    fixture(path, case, seed, speed, loss=(.025, .04, .06)[seed % 3])
                    run = experiment(path)
                    a = run["audit"]
                    yield dict(case=case, seed=seed, speed=speed, previous=run["previous"],
                               status=a["status"], without_meter=a.get("without_meter"),
                               without_speed=a.get("without_speed_check"), loss_pct=a.get("loss_pct"))

