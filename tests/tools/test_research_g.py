#!/usr/bin/env python3
"""Smoke test of the stage G experiments (research/): reduced sizes, fixed seeds.
Checks that every experiment runs end to end through cg_host_sim and that the monitor's age equals the
injected latency. Skips (77) without ripser. The published numbers come from the full run."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile

if importlib.util.find_spec("ripser") is None:
    print("SKIP: ripser not installed")
    sys.exit(77)
sim = sys.argv[1]
root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
with tempfile.TemporaryDirectory() as d:
    out = os.path.join(d, "g.json")
    subprocess.run([sys.executable, os.path.join(root, "research", "g_run.py"), sim, "--quick",
                    "--out", out], check=True)
    r = json.load(open(out))
for key in ("g1", "g2", "g3", "g4", "g5"):
    assert key in r, key
assert r["monitor_age_check"]["accepted"] == r["monitor_age_check"]["frames"]
assert r["monitor_age_check"]["max_abs_diff_ns"] == 0.0
for nz, g1 in r["g1"].items():
    # the hard rule cannot see these small degradations at all: that is the gap the detectors address
    assert g1["false_alarm_rate"]["hard_rule"] == 0.0
    for ch in g1["changes"].values():
        assert ch["methods"]["hard_rule"]["detected"] == 0.0
print("ok   research_g quick run:", r["seconds"], "s")
