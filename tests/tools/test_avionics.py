#!/usr/bin/env python3
"""The avionics demonstrations end to end through scripts/avionics.sh.

    test_avionics.py BUILD_DIR WORK

Checks: the script exits 0 and the results are AS EXPECTED (tools/check_avionics.py --strict-counts);
both receipts verify against their runs; the report loads nothing external and shows both receipt
digests; the simulation is deterministic (a second pass over the same runs gives identical results); a run
edited after sealing is refused (exit 2) before any simulation; a broken envelope is refused by the
arbiter process (exit 2)."""
import json
import os
import re
import shutil
import subprocess
import sys

BUILD, WORK = sys.argv[1:3]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PY = sys.executable
failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:4000])


shutil.rmtree(WORK, ignore_errors=True)
env = dict(os.environ, BUILD=BUILD, PYTHON=PY)
r = subprocess.run(["sh", os.path.join(ROOT, "scripts", "avionics.sh"), WORK], capture_output=True, text=True,
                   env=env, cwd=ROOT, timeout=900)
expect(r.returncode == 0, "avionics.sh: exit 0", r.stdout + r.stderr)
expect("avionics: AS EXPECTED" in r.stderr, "results AS EXPECTED, host counts included", r.stderr)
report = os.path.join(WORK, "report.html")
expect(r.stdout.strip().splitlines()[-1:] == [report] and os.path.isfile(report), "report path printed last", r.stdout)

page = open(report, encoding="utf-8").read() if os.path.isfile(report) else ""
for name in ("autopilot", "twin"):
    d = os.path.join(WORK, name)
    v = subprocess.run([PY, os.path.join(ROOT, "tools", "run_receipt.py"), os.path.join(d, "run"), "--mode", "host",
                        "--verify", os.path.join(d, "receipt.json")], capture_output=True, text=True)
    expect(v.returncode == 0, f"{name}: published receipt verifies against the run", v.stdout + v.stderr)
    digest = json.load(open(os.path.join(d, "receipt.json")))["sha256"]
    expect(digest[:16] in page, f"{name}: report shows the receipt digest")
external = re.findall(r'(?:src|href)\s*=\s*["\']?(?:https?:)?//', page)
expect(page and not external, "report loads nothing external", external)

arb = os.path.join(BUILD, "cg_arbiter_host")
conf = os.path.join(ROOT, "config", "avionics", "arbiter.conf")
again = os.path.join(WORK, "autopilot_again.json")
s = subprocess.run([PY, os.path.join(ROOT, "tools", "avionics_sim.py"), "autopilot", os.path.join(WORK, "autopilot", "run"),
                    "--arbiter", arb, "--arbiter-config", conf, "-o", again], capture_output=True, text=True)
expect(s.returncode == 0 and open(again).read() == open(os.path.join(WORK, "autopilot.json")).read(),
       "autopilot: a second pass over the same run gives identical results", s.stderr)
t2 = os.path.join(WORK, "twin_again.json")
s = subprocess.run([PY, os.path.join(ROOT, "tools", "avionics_sim.py"), "twin", os.path.join(WORK, "twin", "run"),
                    "-o", t2], capture_output=True, text=True)
expect(s.returncode == 0 and open(t2).read() == open(os.path.join(WORK, "twin.json")).read(),
       "twin: a second pass over the same run gives identical results", s.stderr)

# a sealed run edited afterwards: one verdict changed -> refused before any simulation
bad = os.path.join(WORK, "tampered")
shutil.copytree(os.path.join(WORK, "twin", "run"), bad)
wpath = os.path.join(bad, "windows.csv")
text = open(wpath).read()
open(wpath, "w").write(text.replace(",INDETERMINATE,", ",PASS,", 1))
s = subprocess.run([PY, os.path.join(ROOT, "tools", "avionics_sim.py"), "twin", bad, "-o", os.path.join(WORK, "t.json")],
                   capture_output=True, text=True)
expect(s.returncode == 2 and "REJECTED" in s.stderr and not os.path.exists(os.path.join(WORK, "t.json")),
       "an edited run is refused (exit 2) and gives no result", s.stdout + s.stderr)

# a broken envelope: the fallback outside the reduced box
broken = os.path.join(WORK, "broken.conf")
open(broken, "w").write(open(conf).read().replace("fb_nz_mg = 1000", "fb_nz_mg = 2400"))
s = subprocess.run([arb, "-c", broken, "--check-config"], capture_output=True, text=True)
expect(s.returncode == 2 and "fb_nz" in s.stderr, "an inconsistent envelope is refused (exit 2)", s.stdout + s.stderr)

print(f"avionics: {'PASS' if failures == 0 else f'{failures} FAILED'}")
sys.exit(0 if failures == 0 else 1)
