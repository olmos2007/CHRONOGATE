#!/usr/bin/env python3
"""V3.3 schema /3: a sealed V3.2 (/2) host run is read only, with evidence UNKNOWN; cg_runcheck
refuses to verify it under the current schema and says how to regenerate it; rerun_legacy.py
regenerates it faithfully (same frames, acceptance and batch boundaries) as a new sealed /3 run.
Fixture tests/fixtures/legacy_v32_host: demo.conf with duration 1s, produced and sealed by the
V3.3-B1 master binaries (cg_host_sim, cg_runcheck) before B2/B3.
Usage: test_legacy.py CG_HOST_SIM CG_RUNCHECK"""
import os
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FIX = os.path.join(ROOT, "tests", "fixtures", "legacy_v32_host")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import analyze_run as ar  # noqa: E402

sim, check = sys.argv[1], sys.argv[2]
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        print(detail[-2000:])


work = tempfile.mkdtemp(prefix="cg_legacy_")
try:
    old = os.path.join(work, "old")
    shutil.copytree(FIX, old)                       # never touch the fixture itself
    run = ar.load_run(old, "host")
    expect(run["legacy_schema"], "legacy /2 run is recognised")
    expect(all(w["evidence"] == "UNKNOWN" and w["verdict"] == "INDETERMINATE" for w in run["windows"]),
           "legacy windows: evidence UNKNOWN, verdict INDETERMINATE (never PASS/FAIL)")
    r = subprocess.run([check, "--verify", old, "--host"], capture_output=True, text=True)
    expect(r.returncode == 1 and "rerun_legacy.py" in r.stdout, "cg_runcheck refuses /2 and names the remedy", r.stdout)
    out = os.path.join(work, "new")
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "rerun_legacy.py"), old, out,
                        "--sim", sim, "--runcheck", check], capture_output=True, text=True)
    expect(r.returncode == 0 and "faithful" in r.stdout, "rerun_legacy regenerates a faithful run", r.stdout + r.stderr)
    if r.returncode == 0:
        new = ar.load_run(os.path.join(out, "run"), "host")
        expect(not new["legacy_schema"] and new["server"]["schema"] == "chronogate.server_summary/3", "regenerated run has schema /3")
        expect(all(w["evidence"] != "UNKNOWN" for w in new["windows"]), "regenerated windows carry evidence")
        r = subprocess.run([check, "--verify", os.path.join(out, "run"), "--host"], capture_output=True, text=True)
        expect(r.returncode == 0, "regenerated run verifies", r.stdout)
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "rerun_legacy.py"), old, out,
                        "--sim", sim, "--runcheck", check], capture_output=True, text=True)
    expect(r.returncode == 2, "an existing output directory is never overwritten", r.stderr)
    with open(os.path.join(old, "windows.csv"), "a") as fh:
        fh.write("tampered\n")
    r = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "rerun_legacy.py"), old, os.path.join(work, "x"),
                        "--sim", sim, "--runcheck", check], capture_output=True, text=True)
    expect(r.returncode == 2 and "does not verify" in r.stderr, "a tampered legacy run is refused", r.stderr)
finally:
    shutil.rmtree(work, ignore_errors=True)
print(f"legacy tests: {failures} failed")
sys.exit(1 if failures else 0)
