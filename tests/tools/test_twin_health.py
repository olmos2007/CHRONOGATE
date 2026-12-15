"""Deterministic stress cases for the 20 Hz synthetic engine."""
from pathlib import Path
import math
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
from avionics_sim import Twin  # noqa: E402


def feed(twin, i, speed=70., scale=1., bias=0., usable=True):
    ff = 2400 * (speed / 100.) ** 3 * scale
    return twin.observe(i / 20, speed, ff, 400 + 5.5 * speed + bias, usable)


def start(pattern=lambda i: {}):
    t = Twin()
    for i in range(200):
        feed(t, i, **pattern(i))
    feed(t, 200)
    return t


class TestTwin(unittest.TestCase):
    def test_stable(self):
        t = start()
        self.assertEqual(t.quality["state"], "validated")
        self.assertAlmostEqual(t.k, 2400)
        for i in range(201, 2400):
            feed(t, i)
        self.assertIsNone(t.alarm_at)

    def test_rejection(self):
        for pattern, reason in [
            (lambda i: {"usable": i < 50}, "insufficient_observations"),
            (lambda i: {"speed": 70 + i % 2}, "unstable_speed"),
            (lambda i: {"scale": 1 + i / 4000, "bias": i / 12}, "baseline_drift"),
            (lambda i: {"scale": 1.04, "bias": 12}, "outside_healthy_envelope"),
            (lambda i: {"scale": 1 + .3 * (i % 4 == 0)}, "too_many_outliers"),
            (lambda i: {"bias": 3 * ((i % 3) - 1)}, "noisy_baseline"),
            (lambda i: {"usable": i < 120}, "insufficient_coverage"),
        ]:
            with self.subTest(reason=reason):
                t = start(pattern)
                self.assertEqual(t.quality["reason"], reason)
                self.assertIsNone(feed(t, 201, scale=2))
                self.assertIsNone(t.alarm_at)

    def test_outliers(self):
        t = start(lambda i: {"scale": 3 if i % 20 == 0 else 1})
        self.assertAlmostEqual(t.k, 2400)
        self.assertLess(t.quality["inliers"], t.quality["stable"])
        feed(t, 201, scale=3, bias=200)
        self.assertIsNone(t.alarm_at)

    def test_invalid_samples(self):
        t = start()
        for i, speed in enumerate([0., -1., 120., math.nan, math.inf], 201):
            self.assertIsNone(feed(t, i, speed=speed))
        self.assertIsNone(t.observe(11, 70., None, 600., True))
        self.assertIsNone(t.observe(11, 70., 800., 600., True))
        self.assertIsNone(t.observe(math.nan, 70., 800., 600., True))
        self.assertEqual(t.skipped, 8)
        self.assertEqual(t.cus_ff, 0)

    def test_gap(self):
        t = start()
        feed(t, 201, scale=1.1)
        for i in range(202, 241):
            self.assertIsNone(feed(t, i, usable=False))
        feed(t, 241, scale=1.1)
        self.assertEqual(t.resets, 1)
        self.assertIsNone(t.alarm_at)
        self.assertEqual(len(t.residuals), 1)

    def test_single_sensor(self):
        t = start()
        for i in range(201, 251):
            row = feed(t, i, scale=1.06)
        self.assertEqual(row["diagnosis"], "channel_disagreement")
        self.assertIsNotNone(t.alarm_at)
        self.assertIsNone(t.confirmed_at)

    def test_tail(self):
        for pattern, reason in [
            (lambda i: {"scale": 1.04 if i >= 190 else 1}, "terminal_drift"),
            (lambda i: {"bias": 8 if i >= 190 else 0}, "terminal_drift"),
            (lambda i: {"usable": i < 190}, "missing_tail"),
        ]:
            with self.subTest(reason=reason):
                self.assertEqual(start(pattern).quality["reason"], reason)
        t = start(lambda i: {"scale": 3 if i == 199 else 1})
        self.assertEqual(t.quality["validation_blocks"], 10)
        self.assertEqual(t.quality["state"], "validated")

    def test_local_bias(self):
        t = start(lambda i: {"bias": 4.8 if 80 <= i < 100 else 0})
        self.assertEqual(t.quality["reason"], "inconsistent_blocks")

    def test_recovery(self):
        t = start()
        for i in range(201, 2201):
            feed(t, i, scale=1.04, bias=12)
        self.assertIsNotNone(t.confirmed_at)
        for i in range(2201, 2221):
            row = feed(t, i)
        self.assertEqual(row["diagnosis"], "nominal")
        self.assertIsNotNone(t.alarms[-1][1])

    def test_sparse_confirmation(self):
        t = start()
        for i in range(204, 404, 4):
            feed(t, i, scale=1.04, bias=12)
        self.assertIsNotNone(t.alarm_at)
        self.assertIsNone(t.confirmed_at)

    def test_degradation(self):
        t = start()
        for i in range(201, 401):
            excess = 1 / (1 - .04 * min(1, (i - 200) / 100)) - 1
            row = feed(t, i, scale=1 + excess, bias=300 * excess)
        self.assertEqual(row["diagnosis"], "consistent_with_degradation")
        self.assertAlmostEqual(row["estimated_loss_pct"], 4)
        self.assertLessEqual(t.alarm_at, t.confirmed_at)


if __name__ == "__main__":
    unittest.main()
