import csv
import importlib.util
import io
from pathlib import Path
import json
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
# live, evidence and six_replay import NumPy at module level: skip without it, as test_lab.py does
NUMPY = importlib.util.find_spec("numpy") is not None
if NUMPY:
    from live import Live, run
    from engine_health import Twin
    from engine_stream import analyse_csv
    from evidence import validate_meter
    from six_replay import join
    from avionics_sim import Run

DATA = ROOT / "example/qnx_live"


def inputs(case):
    with (DATA / (case + ".csv")).open() as stream:
        return list(csv.DictReader(stream))


def feed(rows, trust=False):
    live = Live(rows[0], independent=trust)
    frames = [live.push(r) for r in rows]
    return frames, live.finish()


@unittest.skipUnless(NUMPY, "needs NumPy (live, evidence)")
class LiveChecks(unittest.TestCase):
    def test_three_channel_alias(self):
        a, b = inputs("loss"), inputs("coordinated")
        without = lambda r: {k: v for k, v in r.items() if k != "inventory_used_kg"}
        self.assertEqual(list(map(without, a)), list(map(without, b)))
        self.assertNotEqual(a, b)
        for seq in (a, b):
            frames, _ = feed(list(map(without, seq)))
            self.assertFalse(any(x["loss_pct"] is not None for x in frames))
            self.assertEqual(frames[-1]["reason"], "inventory_missing")

    def test_mass_conflict(self):
        frames, _ = feed(inputs("coordinated"), True)
        self.assertFalse(any(f["loss_pct"] is not None for f in frames))
        self.assertEqual(frames[-1]["status"], "counter_conflict")
        self.assertAlmostEqual(frames[-1]["mass_difference_pct"], 4.167, delta=.1)

    def test_loss_is_conditional(self):
        frames, _ = feed(inputs("loss"), True)
        self.assertEqual(frames[-1]["status"], "conditional_loss")
        self.assertAlmostEqual(frames[-1]["loss_pct"], 4., delta=.25)
        self.assertIsNone(frames[-2]["loss_pct"])

    def test_four_channel_alias(self):
        self.assertEqual((DATA/"loss.csv").read_bytes(), (DATA/"all_bias.csv").read_bytes())
        frames, _ = feed(inputs("all_bias"))
        self.assertEqual(frames[-1]["reason"], "inventory_untrusted")
        self.assertTrue(all(x["loss_pct"] is None for x in frames))

    def test_trust_type(self):
        with self.assertRaises(TypeError):
            Live(inputs("loss")[0], independent="false")
        with self.assertRaises(ValueError):
            Live(inputs("no_inventory")[0], independent=True)

    def test_duplicate_witness(self):
        rows = inputs("loss")
        for r in rows:
            r["inventory_used_kg"] = str(float(r["tank_used_kg"])+9)
        frames, _ = feed(rows, True)
        self.assertEqual(frames[-1]["reason"], "duplicate_inventory")
        self.assertTrue(all(r["loss_pct"] is None for r in frames))

    def test_counter_boundary(self):
        rows = [(i/20, 3600, (i%20)/20) for i in range(200)]
        self.assertEqual(validate_meter(rows)["state"], "rejected")
        stream = inputs("loss")
        stream[200]["tank_used_kg"] = "0"
        frames, summary = feed(stream, True)
        self.assertIn("reset", summary["fault"])
        self.assertIsNone(frames[-1]["loss_pct"])

    def test_missing_values(self):
        for name in ("tank_used_kg", "inventory_used_kg", "n1_check_pct", "n1_pct"):
            stream = inputs("loss")
            stream[-2][name] = "nan"
            frames, _ = feed(stream, True)
            self.assertEqual(frames[-2]["history"], 0)
            self.assertIsNone(frames[-1]["loss_pct"])

    def test_lost_and_untrusted(self):
        frames, summary = feed(inputs("omit"))
        self.assertEqual(summary["expected_missing"], 5)
        self.assertEqual(frames[-1]["status"], "insufficient_evidence")
        frames, summary = feed(inputs("dropout"))
        self.assertEqual(summary["skips"]["timing"], 5)
        self.assertEqual(summary["expected_missing"], 0)

    def test_does_not_read_future(self):
        a, _ = feed(inputs("coordinated")[:240])
        b, _ = feed(inputs("loss"))
        for left, right in zip(a, b):
            left.pop("compute_us")
            right.pop("compute_us")
            self.assertEqual(left, right)

    def test_ring_bounded(self):
        t = Twin(alarm_limit=8)
        for i in range(3500):
            x = .04 if i >= 200 and (i//30)%2 else 0
            t.observe(i/20, 75., 2400*.75**3*(1+x), 812.5 + 300*x, True)
        self.assertEqual(len(t.alarms), 8)
        self.assertGreater(t.alarms_evicted, 20)

    def test_fault_before_stream_end(self):
        stream = inputs("loss")
        stream[-1]["verdict"] = "FAIL"
        frames, _ = feed(stream, True)
        self.assertEqual(frames[-1]["history"], 0)
        self.assertIsNone(frames[-1]["loss_pct"])

    def test_stdin_emits_before_eof(self):
        lines = (DATA/"nominal.csv").read_text().splitlines(True)
        dest = io.StringIO()
        def source():
            yield lines[0]
            yield lines[1]
            self.assertEqual(json.loads(dest.getvalue())["frame"], 1)
            yield lines[2]
        self.assertEqual(run(source(), dest)["frames"], 2)

    def test_batch_and_live(self):
        obj = analyse_csv(DATA/"coordinated.csv", evidence=True)
        checked = obj["evidence"]["adjudication"]
        self.assertEqual(checked["latest_frame"]["status"], "counter_conflict")
        self.assertIsNone(checked["latest_frame"]["loss_pct"])

    def test_qnx_schedule(self):
        s = Run(str(ROOT / "example/six"), "qnx")
        rows = list(join(s, DATA/"coordinated.csv"))
        self.assertEqual([i for i, row in enumerate(rows) if row["verdict"] != "PASS"], list(range(300,305)))
        frames, _ = feed(rows, True)
        self.assertTrue(all(x["loss_pct"] is None for x in frames))
        self.assertEqual(frames[300]["history"], 0)
        self.assertEqual(frames[385]["status"], "counter_conflict")
        s.windows[1][0]["selected"].pop(2)
        with self.assertRaises(ValueError):
            list(join(s, DATA/"coordinated.csv"))

    def test_wrong_cadence(self):
        stream = inputs("loss")
        for i, r in enumerate(stream):
            r["time_s"] = str(i)
        frames, _ = feed(stream)
        self.assertFalse(any(f["loss_pct"] is not None for f in frames))

    def test_counter_disagreement_at_midpoint(self):
        stream = inputs("loss")
        for i in range(321, 360):
            stream[i]["inventory_used_kg"] = str(float(stream[i]["inventory_used_kg"]) + .006)
        frames, _ = feed(stream, True)
        self.assertEqual(frames[-1]["status"], "counter_conflict")
        self.assertLess(abs(frames[-1]["mass_difference_pct"]), 1.)

    def test_silence_invalidates_session(self):
        import subprocess
        proc = subprocess.Popen([sys.executable, str(ROOT/"tools/live.py"), "--timeout-s", ".3"],
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            header, row = (DATA/"loss.csv").read_bytes().splitlines()[:2]
            proc.stdin.write(header + b"\n" + row + b"\n")
            proc.stdin.flush()
            self.assertEqual(proc.wait(timeout=12), 2)
            lines = proc.stdout.read().splitlines()
            self.assertEqual(json.loads(lines[0])["frame"], 1)
            self.assertEqual(json.loads(lines[-1])["reason"], "input_timeout")
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.communicate()

    def test_terminal_audit(self):
        model = Live(inputs("loss")[0])
        model.finish()
        with self.assertRaises(RuntimeError):
            model.push(inputs("loss")[0])

