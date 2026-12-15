import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from engine_health import Reference, Twin
from engine_stream import Observer, analyse_csv
from review_cases import exercise, write_plant


def inject(twin, i, scale=1, check=None, valid=True):
    return twin.observe(i / 20, 85., 2400 * .85**3 * scale,
                        867.5 + 300 * (scale - 1), valid, n1_check=check)


class DiagnosticReview(unittest.TestCase):
    def test_regression_n1(self):
        for speed in [30, 55, 70, 85, 100, 110]:
            r = exercise("speed", speed)
            self.assertIsNone(r["confirmed"])
            self.assertIsNone(r["loss"])
            self.assertIn(r["final"], ("sensor_fault_suspected", "insufficient_evidence"))
        self.assertEqual(exercise("speed")["final"], "sensor_fault_suspected")

    def test_regression_initial_fault(self):
        r = exercise("preexisting", 70)
        self.assertEqual(r["reason"], "reference_conflict")
        self.assertIsNone(r["loss"])

    def test_confirmation_is_not_instant(self):
        r = exercise("loss")
        self.assertGreaterEqual(r["confirmed"], 11.20)
        self.assertAlmostEqual(r["loss"], 4)

    def test_streak_broken_by_invalid_sample(self):
        t = Twin()
        for i in range(360):
            inject(t, i, 1.04 if i >= 200 else 1, valid=i < 200 or i % 6 != 0)
        self.assertIsNone(t.confirmed_at)
        self.assertIsNotNone(t.alarm_at)

    def test_cross_check(self):
        t = Twin()
        for i in range(400):
            r = inject(t, i, 1.04 if i >= 200 else 1, 84 if i >= 200 else 85)
        self.assertEqual(r["evidence"], "speed_reference_disagrees")
        self.assertIsNone(t.confirmed_at)

    def test_reference_conflict(self):
        t = Twin()
        for i in range(201):
            inject(t, i, check=86)
        self.assertEqual(t.quality["reason"], "speed_reference_conflict")

    def test_sensor_faults(self):
        for case in ["fuel", "heat"]:
            r = exercise(case)
            self.assertEqual(r["final"], "channel_disagreement")
            self.assertIsNone(r["confirmed"])
            self.assertIsNone(r["loss"])

    def test_recovery(self):
        r = exercise("recovery")
        self.assertIsNotNone(r["confirmed"])
        self.assertEqual(r["final"], "nominal")
        self.assertIsNone(r["loss"])

    def test_truncated(self):
        t = Twin()
        for i in range(190):
            inject(t, i)
        self.assertEqual(t.finish()["calibration"]["reason"], "incomplete_calibration")

    def test_trailing_gap(self):
        t = Twin()
        for i in range(280):
            inject(t, i, 1.04 if i >= 200 else 1, valid=i < 250)
        self.assertEqual(t.resets, 1)
        self.assertEqual(t.alarms[-1][1], 249/20)
        self.assertEqual(t.cus_ff, 0.)
        self.assertEqual(len(t.residuals), 0)

    def test_invalid_profile(self):
        for k in [float("nan"), 0, 2450, True]:
            with self.assertRaises(ValueError):
                Reference(k)

    def test_profile_is_used(self):
        t = Twin(Reference(2380, 0, "earlier"))
        for i in range(201):
            inject(t, i, 1.005)
        self.assertEqual(t.quality["reason"], "reference_conflict")

    def test_first_noise_seeds(self):
        for seed in range(5):
            for speed in [45, 70, 85, 100]:
                self.assertIsNone(exercise("speed", speed, seed, True)["confirmed"])

    def test_invalid_numeric(self):
        t = Twin()
        for i, n in enumerate([False, "85", None, float("nan"), float("inf"), 0]):
            self.assertIsNone(t.observe(i, n, 1000, 850, True))
        self.assertEqual(t.used, 0)

    def test_plant(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.csv"
            for loss in [False, True]:
                write_plant(path, loss)
                run = analyse_csv(path)
                self.assertEqual(run["summary"]["calibration"]["state"], "validated")
                first = run["summary"]["first_paired_s"]
                if loss:
                    self.assertTrue(24 < first < 31)
                    self.assertAlmostEqual(run["series"][-1]["estimated_loss_pct"], 4, delta=.5)
                else:
                    self.assertIsNone(run["summary"]["first_warning_s"])
                json.dumps(run, allow_nan=False)

    def test_pressure_mismatch(self):
        o = Observer()
        for i in range(250):
            o.step(i / 20, 70, 823.2, 785, True, 70, 76.8, 15, 101.325, 200)
        self.assertEqual(o.twin.last_reason, "spool_or_pressure_mismatch")
        self.assertEqual(o.twin.used, 0)

    def test_csv_rejects_partial_extension(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.csv"
            path.write_text("time_s,n1_pct,fuel_kg_h,egt_c,verdict,n2_pct\n")
            with self.assertRaises(ValueError):
                analyse_csv(path)

    def test_csv_missing_or_invalid(self):
        with TemporaryDirectory() as directory:
            path = Path(directory) / "fixture.csv"
            path.write_text("time_s,n1_pct,fuel_kg_h,egt_c,verdict\n"
                            "0,85,1000,870,FAIL\n0.05,NaN,1000,870,PASS\n")
            result = analyse_csv(path)
            self.assertEqual(result["summary"]["reasons"], {"timing": 1, "invalid_input": 1})


if __name__ == "__main__":
    unittest.main()

