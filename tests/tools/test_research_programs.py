#!/usr/bin/env python3
"""Research programs 1-3, host scaffolds on SYNTHETIC data (docs/research_programs.md).

    test_research_programs.py SIM CALIB_DRIVER WORK

1: every later decision is localised to an injected link (single link, two links with one masked), and a
   delay off the critical path changes no decision time.
2: with the 30 s F1 window the truth stays inside the interval on every trace; usefulness falls to 0 once
   the half-width passes the threshold (so coverage alone is not reported as success).
3: rich motion is decided within 1 ms with no false alarm; a still or constant-rate episode is never decided."""
import os
import shutil
import json
import subprocess
import sys


SIM, DRIVER, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        print("     " + str(detail)[:2000])


def run(script, *args):
    r = subprocess.run([sys.executable, os.path.join(ROOT, "research", "programs", script)] + list(args)
                       + ["--json", os.path.join(WORK, script + ".json")],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    print(r.stdout, end="")
    if r.returncode != 0:
        raise SystemExit(script + " failed: " + r.stderr[-1000:])

    return json.load(open(os.path.join(WORK, script + ".json")))


shutil.rmtree(WORK, ignore_errors=True)   # cg_host_sim never overwrites a run
os.makedirs(WORK)

p1 = run("p1_latency_split.py", SIM, os.path.join(WORK, "p1"))["trials"]
for name, link in (("reference_link", "GPS"), ("member_link", "RADAR"), ("two_links", "RADAR (masked: GPS)")):
    t = p1[name]
    expect(t["windows_with_later_decision"] == 20 and t["scores"] == {"CORRECT": 20} and t["answers"] == {link: 20},
           "program 1, %s: 20 later decisions, all localised to %s" % (name, link), t)
expect(p1["off_path"]["windows_with_later_decision"] == 0, "program 1: a delay off the critical path delays no decision",
       p1["off_path"])
expect(all(set(t["verdicts"]) == {"PASS"} for t in p1.values()), "program 1: every verdict stays PASS")

p2 = run("p2_holdover_metrics.py", DRIVER, os.path.join(WORK, "p2"), "--seeds", "30", "--window-s", "30")
expect(all(c["coverage"] == 1.0 for c in p2["checkpoints"]) and not p2["truth_outside"],
       "program 2: truth inside the interval at every checkpoint", p2["truth_outside"])
by = {c["holdover_s"]: c for c in p2["checkpoints"]}
expect(by[60]["usefulness"] == 1.0 and by[120]["usefulness"] == 0.0,
       "program 2: useful at 60 s, not at 120 s (half-width beyond 10 ms)", by)

p3 = run("p3_motion_offset.py", "--episodes", "12", "--seed", "7")["profiles"]
r = p3["rich"]
expect(r["decided"] == 12 and r["max_abs_error_ms"] < 1.0 and r["false_alarms"] == 0,
       "program 3: rich motion decided within 1 ms, no false alarm", r)
expect(p3["still"]["decided"] == 0 and p3["constant"]["decided"] == 0,
       "program 3: still and constant-rate episodes are never decided", p3)

print("research_programs: %s" % ("OK" if not failures else "%d FAILED" % failures))
sys.exit(1 if failures else 0)
