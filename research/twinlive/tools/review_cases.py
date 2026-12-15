"""Deterministic offline review fixtures, including deliberately mismatched plant dynamics."""
import csv
import math
import random

from engine_health import Twin


def exercise(case, speed=85., seed=0, noisy=False, cls=Twin):
    model = cls()
    rng = random.Random(seed)
    labels = {}
    for i in range(600):
        ts = i / 20
        active = ts >= 10
        measured = speed
        excess = .015 if case == "preexisting" else 0.
        if active and case in ("loss", "recovery") and (case == "loss" or ts < 20):
            excess = 1 / .96 - 1
        if active and case == "speed":
            measured -= .8
        fuel = 2400 * (speed / 100) ** 3 * (1 + excess)
        egt = 400 + 5.5 * speed + 300 * excess
        if active and case == "fuel":
            fuel *= 1.05
        if active and case == "heat":
            egt += 15
        if noisy:
            measured += rng.gauss(0, .05)
            fuel *= 1 + rng.gauss(0, .004)
            egt += rng.gauss(0, 1.5)
        row = model.observe(ts, measured, fuel, egt, True)
        if row and "diagnosis" in row:
            label = row["diagnosis"]
            labels[label] = labels.get(label, 0) + 1
    return dict(case=case, n1=speed, calibration=model.quality["state"],
                reason=model.quality.get("reason"), alarm=model.alarm_at, confirmed=model.confirmed_at,
                final=row.get("diagnosis") if row else "unavailable",
                loss=row.get("estimated_loss_pct") if row else None, counts=labels)


def write_plant(path, degraded=True):
    # Finer integration grid, perturbed time constants and instrument noise.
    # Shared static simulator curves mean this is NOT independent validation.
    rng = random.Random(467)
    n1, n2, egt = 70., 76.8, 785.
    with open(path, "w", newline="", encoding="utf-8") as stream:
        w = csv.writer(stream)
        w.writerow(["time_s", "n1_pct", "fuel_kg_h", "egt_c", "verdict", "n1_check_pct",
                    "n2_pct", "inlet_c", "inlet_kpa", "compressor_kpa"])
        for k in range(4000):
            t = k / 100
            delta = max(0, t - 10)
            temp = 15 - 16 * math.sin(delta / 10)
            p = 101.325 - 19 * math.sin(delta / 11)
            theta = (temp + 273.15) / 288.15
            demand = 70 + 10 * math.sin(delta / 3)
            n1 += (demand - n1) * .01 / 1.4
            command = 18 + .84 * n1 / math.sqrt(theta)
            n2 += (command - n2) * .01 / .64
            loss = .04 * min(1., max(0, (t - 24) / 5)) if degraded else 0.
            excess = loss / (1 - loss)
            hot = 400 + 5.5 * n1 + .65 * (temp - 15) + 1.2 * (n2 - command) + 300 * excess
            egt += (hot - egt) * .01 / .89
            if k % 5 == 0:
                ff = 2400 * (n1 / 100) ** 3 * (p / 101.325) / math.sqrt(theta) / (1 - loss)
                p3 = p * (1 + 12 * (n2 / 100) ** 2)
                w.writerow([t, n1 + rng.gauss(0, .03), ff * (1 + rng.gauss(0, .002)),
                            egt + rng.gauss(0, .65), "PASS", n1 + rng.gauss(0, .04),
                            n2, temp, p, p3])

