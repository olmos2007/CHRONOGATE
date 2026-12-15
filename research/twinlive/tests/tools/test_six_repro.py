"""The six-source run repeated on QNX with this repository's monitor gives the twin the same input.

docs/qnx_evidence/2026-12-15_twinlive/six_repro was recorded on our QNX VM by the monitor of main 120a47d.
Joined with the package's synthetic values by tools/six_replay.join, it must give exactly the rows that the
delivered run gave (results/six_<case>.csv). That means the same 396 PASS windows, each member checked by
source, boot, sequence and time, and the same 5 withheld windows: 300-304, where the scenario drops source 6.
Added on integration (INTEGRATION.md), not part of the delivery.
"""
import csv
import importlib.util
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REPRO = ROOT.parents[1] / "docs" / "qnx_evidence" / "2026-12-15_twinlive" / "six_repro"
sys.path.insert(0, str(ROOT / "tools"))
NUMPY = importlib.util.find_spec("numpy") is not None
if NUMPY:  # six_replay imports live, which imports NumPy
    from avionics_sim import Run
    from six_replay import join


@unittest.skipUnless(NUMPY, "needs NumPy (six_replay imports live)")
class SixRepro(unittest.TestCase):
    def test_same_twin_input_as_the_delivered_run(self):
        run = Run(str(REPRO), "qnx")
        for case in ("coordinated", "loss", "nominal"):
            with self.subTest(case=case):
                ours = list(join(run, ROOT / "example" / "qnx_live" / (case + ".csv")))
                with (ROOT / "results" / ("six_" + case + ".csv")).open(newline="") as f:
                    delivered = list(csv.DictReader(f))
                self.assertEqual(ours, delivered)
                self.assertEqual(sum(r["verdict"] == "PASS" for r in ours), 396)
                self.assertEqual([i for i, r in enumerate(ours) if r["verdict"] != "PASS"], list(range(300, 305)))


if __name__ == "__main__":
    unittest.main()
