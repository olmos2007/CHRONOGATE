#!/usr/bin/env python3
"""ROS 2 / MCAP import (two topics) and the comparison with header-only pairing, on a SYNTHETIC recording.

    test_mcap_import.py SIM RUNCHECK WORK      (skips with 77 without the mcap package)

/camera (30 Hz) stamps up to 8 ms away from the real exposure; /imu (200 Hz) within 0.1 ms.
  * declared honestly (camera uncertainty 8 ms): every header pair within 3 ms is INDETERMINATE for
    CHRONOGATE (SKEW_UNCERTAIN: the clock data does not allow a decision) -> CLOCK_UNKNOWN;
  * declared optimistically (1 ms): the same pairs become PASS -> AGREE, except camera messages whose
    stamp now lies after their own arrival: the monitor refuses them (FUTURE_TIMESTAMP), header pairing
    does not notice. The verdict follows what is
    known about the clocks, header proximity alone cannot tell the two cases apart;
  * per-message header stamp, log time and publish time are kept; the recorder's total of 3 lost
    camera messages stays an aggregate (not attributed to frames);
  * a payload that does not start with std_msgs/Header is refused."""
import importlib.util
import json
import os
import shutil
import subprocess
import sys

if importlib.util.find_spec("mcap") is None:
    print("SKIP: mcap not installed")
    sys.exit(77)
SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TOOL = [sys.executable, os.path.join(ROOT, "tools", "mcap_import.py")]
sys.path.insert(0, os.path.join(ROOT, "tools"))
import mcap_import  # noqa: E402

failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        print("     " + str(detail)[:2000])


shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
rec = os.path.join(WORK, "rec.mcap")
subprocess.run(TOOL + ["synth", rec], check=True, capture_output=True)
res = {}
for label, unc in (("honest", "8ms"), ("optimistic", "1ms")):
    imp, run = os.path.join(WORK, label), os.path.join(WORK, label + "_run")
    subprocess.run(TOOL + ["import", rec, "-o", imp, "--ref", f"/camera:30:{unc}", "--member", "/imu:200:100us:3ms",
                          "--max-skew", "5ms", "--declared-loss", "/camera:3"], check=True, capture_output=True)
    p = subprocess.run([SIM, "-c", os.path.join(imp, "config.conf"), "-s", os.path.join(imp, "scenario.csv"), "-o", run, "-r", label],
                       capture_output=True, text=True)
    c = subprocess.run([CHECK, run, "--host"], capture_output=True, text=True)
    expect(p.returncode == 0 and c.returncode == 0, f"{label}: imported recording runs and verifies", p.stderr + c.stdout + c.stderr)
    j = os.path.join(WORK, label + ".json")
    subprocess.run(TOOL + ["compare", run, os.path.join(imp, "import.json"), "--max-interval", "3ms", "--json", j],
                   check=True, capture_output=True)
    res[label] = json.load(open(j))
h, o = res["honest"]["classes"], res["optimistic"]["classes"]
pairs = res["honest"]["header_pairs"]
expect(pairs > 250 and h.get("CLOCK_UNKNOWN", 0) == pairs, f"honest declaration: all {pairs} header pairs are CLOCK_UNKNOWN", h)
expect(o.get("AGREE", 0) + o.get("REFERENCE_REJECTED", 0) == pairs and o.get("AGREE", 0) > 250 and not o.get("DISAGREE"),
       "optimistic declaration: the pairs AGREE (PASS), except camera stamps that lie after their own arrival "
       f"(FUTURE_TIMESTAMP once the declared 1 ms no longer covers them): {o}", o)
meta = json.load(open(os.path.join(WORK, "honest", "import.json")))
m0 = meta["messages"]["/camera"][0]
expect({"stamp_ns", "log_ns", "publish_ns"} <= set(m0) and meta["aggregate_losses"]["/camera"]["attributed_to_frames"] is False
       and len(meta["messages"]["/camera"]) == 297, "stamp, log and publish time kept; 3 recorder losses kept as an aggregate")
try:
    mcap_import.cdr_header(b"\x00\x01\x00\x00" + b"\x01" * 12)
    refused = False
except ValueError:
    refused = True
expect(refused, "a payload that does not start with std_msgs/Header is refused")
sys.exit(1 if failures else 0)
