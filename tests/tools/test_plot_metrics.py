#!/usr/bin/env python3
"""tools/plot_metrics.py: charts only from verified runs, reproducible, honest banner otherwise.

    test_plot_metrics.py SIM RUNCHECK WORK
"""
import os
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PLOT = [sys.executable, os.path.join(ROOT, "tools", "plot_metrics.py")]
CHARTS = ("anomalies.svg", "windows.svg", "latency.svg", "queues.svg", "drain.svg")
failures = 0


def run(args):
    return subprocess.run(args, capture_output=True, text=True, cwd=ROOT)


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + detail.strip())


shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
rundir = os.path.join(WORK, "demo")
r = run([SIM, "-c", "config/demo.conf", "-o", rundir, "-r", "plotdemo"])
expect(r.returncode == 0, "host run completes", r.stderr)
r = run([CHECK, rundir, "--host"])
expect(r.returncode == 0, "run sealed", r.stdout)

out1, out2 = os.path.join(WORK, "plots1"), os.path.join(WORK, "plots2")
r = run(PLOT + [rundir, "--mode", "host", "--out", out1])
expect(r.returncode == 0, "charts from a verified run", r.stderr)
for name in CHARTS:
    path = os.path.join(out1, name)
    try:
        root = ET.parse(path).getroot()
        ok = root.tag.endswith("svg") and "UNVERIFIED" not in open(path).read()
    except (OSError, ET.ParseError):
        ok = False
    expect(ok, f"{name}: well-formed SVG without an UNVERIFIED banner")
expect(os.path.exists(os.path.join(out1, "index.html")), "index.html written")
r = run(PLOT + [rundir, "--mode", "host", "--out", out2])
same = all(open(os.path.join(out1, n), "rb").read() == open(os.path.join(out2, n), "rb").read() for n in CHARTS)
expect(r.returncode == 0 and same, "the same run gives byte-identical charts")
r = run(PLOT + [rundir, "--mode", "host", "--out", out1])
expect(r.returncode != 0, "a non-empty output directory is refused")

# a run edited after sealing: nothing is drawn
bad = os.path.join(WORK, "edited")
shutil.copytree(rundir, bad)
with open(os.path.join(bad, "windows.csv")) as fh:
    lines = fh.read().split("\n")
cells = lines[1].split(",")
cells[8] = cells[8][:-1] + ("1" if cells[8][-1] != "1" else "2")   # created_arrival_ns, same length
lines[1] = ",".join(cells)
with open(os.path.join(bad, "windows.csv"), "w") as fh:
    fh.write("\n".join(lines))
out3 = os.path.join(WORK, "plots3")
r = run(PLOT + [bad, "--mode", "host", "--out", out3])
expect(r.returncode == 2 and not os.path.exists(out3), "an unverified run is refused and nothing is written", r.stderr)
r = run(PLOT + [bad, "--mode", "host", "--out", out3, "--allow-incomplete"])
banner = r.returncode == 0 and all("UNVERIFIED" in open(os.path.join(out3, n)).read() for n in CHARTS)
expect(banner, "--allow-incomplete draws, and marks every chart UNVERIFIED", r.stderr)
r = run(PLOT + [rundir, "--mode", "qnx", "--out", os.path.join(WORK, "plots4")])
expect(r.returncode == 2, "a host run is not drawn as a QNX run")

print(f"plot_metrics tests: {failures} failed")
sys.exit(1 if failures else 0)
