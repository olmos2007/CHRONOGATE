#!/usr/bin/env python3
"""Use-case scenarios (config/usecases/, docs/usecases.md) end to end through scripts/reproduce.sh.

    test_usecases.py BUILD_DIR WORK

For every use case in config/episodes/expected.json: AS EXPECTED (selected windows, exact event counts,
verdict counts); the published receipt verifies; the HTML report loads nothing external; JUnit
failures / skipped equal the FAIL / INDETERMINATE counts; and the window cards give the reason the
use case is about."""
import csv
import json
import os
import re
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

BUILD, WORK = sys.argv[1:3]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PY = sys.executable
failures = 0

# use case -> [(window, text the card must contain)]
CARDS = {
    "distributed_nodes": [("1:61", "missing NODE_C_ARM"),
                          ("1:97", "restarted (new generation)"),
                          ("1:102", "NODE_C_ARM #2      gen 2")],
    "vibration": [("1:21", "missing ACCEL_BEARING (WINDOW_TIMEOUT)"),
                  ("1:22", "missing ACCEL_BEARING (NO_MATCH_IN_WINDOW)"),
                  ("1:36", "missing ACOUSTIC (NO_MATCH_IN_WINDOW)"),
                  ("1:23", "within the limit whatever the true capture times are")],
    "microgrid": [("1:31", "L = 15.500 ms > 8.000 ms: the limit is exceeded whatever the true capture times are"),
                  ("1:31", "PV_INVERTER#30"),
                  ("2:21", "missing GRID_PMU"),
                  ("1:41", "within the limit")],
}
# use case -> {(event type, source id): value} that must appear (exact loss sizes)
VALUES = {
    "vibration": {("GAP_CONFIRMED", "2"): "640", ("GAP_CONFIRMED", "3"): "128"},
}
# use case -> server summary fields that must hold
SUMMARY = {
    "vibration": {"capacity_envelope": "VERIFIED", "samples_lost_OVERFLOW": 0, "samples_lost_EVICTED": 0},
}


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:3000])


spec = json.load(open(os.path.join(ROOT, "config", "episodes", "expected.json")))["episodes"]
cases = [k for k, v in spec.items() if "use_case" in v]
listed = subprocess.run(["grep", "^USECASES=", "scripts/reproduce.sh"], capture_output=True,
                        text=True, cwd=ROOT).stdout
expect(all(c in listed for c in cases), "reproduce.sh lists every use case of expected.json", listed)

shutil.rmtree(WORK, ignore_errors=True)
env = dict(os.environ, BUILD=BUILD, PYTHON=PY)
r = subprocess.run(["sh", os.path.join(ROOT, "scripts", "reproduce.sh"), "usecases", WORK], capture_output=True,
                   text=True, env=env, cwd=ROOT, timeout=900)
expect(r.returncode == 0, "reproduce.sh usecases: exit 0", r.stdout + r.stderr)
expect(r.stderr.count("AS EXPECTED") == len(cases), "every use case AS EXPECTED (%d)" % len(cases), r.stderr)

for uc in cases:
    d = os.path.join(WORK, uc)
    if not os.path.isdir(d):
        expect(False, f"{uc}: output directory")
        continue
    v = subprocess.run([PY, os.path.join(ROOT, "tools", "run_receipt.py"), os.path.join(d, "run"), "--mode", "host",
                        "--verify", os.path.join(d, "receipt.json")], capture_output=True, text=True)
    expect(v.returncode == 0, f"{uc}: published receipt verifies against the run", v.stdout + v.stderr)
    page = open(os.path.join(d, "report.html"), encoding="utf-8").read()
    external = re.findall(r'(?:src|href)\s*=\s*["\']?(?:https?:)?//', page)
    expect(not external, f"{uc}: report loads nothing external", external)
    hc = spec[uc]["host_counts"]
    suite = ET.parse(os.path.join(d, "junit.xml")).getroot()
    expect((int(suite.get("failures")), int(suite.get("skipped"))) == (hc["FAIL"], hc["INDETERMINATE"]),
           f"{uc}: JUnit failures {suite.get('failures')}, skipped {suite.get('skipped')}")
    if uc in VALUES:

        with open(os.path.join(d, "run", "events.csv"), newline="") as f:
            have = {(e["event_type"], e["source_id"]): e["value"] for e in csv.DictReader(f)
                    if (e["event_type"], e["source_id"]) in VALUES[uc]}
        expect(have == VALUES[uc], f"{uc}: exact loss sizes {VALUES[uc]}", have)
    if uc in SUMMARY:
        ss = json.load(open(os.path.join(d, "run", "server_summary.json")))
        got = {k: ss.get(k) for k in SUMMARY[uc]}
        expect(got == SUMMARY[uc], f"{uc}: server summary {SUMMARY[uc]}", got)
    for win, text in CARDS.get(uc, []):
        c = subprocess.run([PY, os.path.join(ROOT, "tools", "window_card.py"), os.path.join(d, "run"), "--mode", "host",
                            "--window", win], capture_output=True, text=True)
        expect(text in c.stdout, f"{uc}: card {win} says '{text}'", c.stdout + c.stderr)

print("usecases: %s" % ("OK" if not failures else "%d FAILED" % failures))
sys.exit(1 if failures else 0)
