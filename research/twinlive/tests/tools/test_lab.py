"""Run only with the optional NumPy extension installed."""
from pathlib import Path
import csv
import json
import sys
import tempfile
import unittest
import importlib.util

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from engine_stream import analyse_csv
from lab_cases import fixture, experiment


@unittest.skipUnless(importlib.util.find_spec("numpy"), "optional NumPy audit")
class LabTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.file = Path(temp.name) / "sample.csv"

    def case(self, name, **kw):
        fixture(self.file, name, **kw)
        return experiment(self.file)["audit"]

    def test_indistinguishable_pair(self):
        a = self.case("loss", meter=False)
        previous = self.file.read_bytes()
        b = self.case("paired_bias", meter=False)
        self.assertEqual(previous, self.file.read_bytes())
        self.assertEqual(a, b)
        self.assertEqual(a["status"], "ambiguous")
        self.assertIsNone(a["loss_pct"])

    def test_independent_consumption(self):
        a = self.case("loss")
        b = self.case("paired_bias")
        self.assertEqual(a["status"], "loss")
        self.assertAlmostEqual(a["loss_pct"], 4., delta=.5)
        self.assertEqual(b["status"], "paired_bias")
        self.assertIsNone(b["loss_pct"])
        self.assertGreater(a["consumed_kg"], b["consumed_kg"])
        self.assertEqual(a["without_meter"], b["without_meter"])

    def test_mixed(self):
        result = self.case("loss_and_n1")
        self.assertEqual(result["status"], "loss_and_n1")
        self.assertAlmostEqual(result["fits"][0]["correction_pct"], .8, delta=.16)
        self.assertAlmostEqual(result["loss_pct"], 4., delta=.5)

    def test_single(self):
        for case in ("n1_bias", "fuel_bias", "egt_bias", "nominal"):
            with self.subTest(case=case):
                self.assertEqual(self.case(case)["status"], case)

    def test_transition(self):
        self.assertEqual(self.case("transient")["status"], "outside_model")

    def test_dropout(self):
        self.assertEqual(self.case("dropout")["reason"], "coverage")

    def test_meter_gain_at_calibration(self):
        fixture(self.file, "paired_bias")
        with self.file.open() as f:
            rows = list(csv.reader(f))
        for row in rows[1:]:
            row[-1] = float(row[-1]) / .96
        with self.file.open("w", newline="") as f:
            csv.writer(f).writerows(rows)
        ev = analyse_csv(self.file, evidence=True)["evidence"]
        self.assertEqual(ev["meter_check"]["state"], "rejected")
        self.assertEqual(ev["windows"][-1]["reason"], "meter_calibration")

    def test_reset(self):
        self.assertEqual(self.case("meter_fault")["reason"], "counter_reset")

    def test_sensor_removal(self):
        for case in ("loss", "paired_bias", "loss_and_n1"):
            full = self.case(case)
            self.assertEqual(self.case(case, check=False)["status"], full["without_speed_check"])
            self.assertEqual(self.case(case, meter=False)["status"], full["without_meter"])

    def test_counter_corruption(self):
        fixture(self.file, "nominal")
        with self.file.open() as stream:
            rows = list(csv.reader(stream))
        for value, reason in [("", "partial_reference"), ("nan", "partial_reference"),
                              ("10000", "counter_resolution_or_jump")]:
            rows[-1][-1] = value
            with self.file.open("w", newline="") as stream:
                csv.writer(stream).writerows(rows)
            self.assertEqual(experiment(self.file)["audit"]["reason"], reason)

    def test_optional_layer(self):
        fixture(self.file, "paired_bias")
        before = analyse_csv(self.file)
        both = analyse_csv(self.file, evidence=True)
        audit = both.pop("evidence")
        self.assertEqual(before, both)
        self.assertEqual(audit["windows"][-1]["status"], "paired_bias")
        json.dumps(audit, allow_nan=False)

    def test_out_of_sample(self):
        # An alteration in the test interval cannot affect fitted parameters.
        a = self.case("nominal")
        b = self.case("transient")
        params = lambda x: {f["model"]: (f["correction_pct"], f["gain_pct"],
                                         f["loss_pct"], f["egt_offset_c"]) for f in x["fits"]}
        self.assertEqual(params(a), params(b))
        self.assertNotEqual(a["status"], b["status"])

    def test_causality(self):
        fixture(self.file, "transient")
        x = analyse_csv(self.file, evidence=True)["evidence"]["windows"]
        fixture(self.file, "nominal")
        y = analyse_csv(self.file, evidence=True)["evidence"]["windows"]
        self.assertEqual([r for r in x if r["time_s"] < 18], [r for r in y if r["time_s"] < 18])


if __name__ == "__main__":
    unittest.main()

