#!/usr/bin/env python3
"""Early warning (G1 integrated): calibration on a normal run, false alarms, detection before the hard rule.

    test_early_warning.py SIM RUNCHECK WORK

Calibration: normal.conf for 30 s (seed 42). Then:
  * 8 further normal runs (seeds 1..8): no alarm (budget 1 false alarm per hour, i.e. 0.0083 per run);
  * IMU step +300 us (1.5 sigma of its jitter) from frame 1500: 'mean up' on IMU within 0.5 s, while
    the hard rule max_age = 20 ms never fires and every window verdict stays as in the normal run;
  * IMU ramp (+50 us every 100 frames from frame 1000): alarm on IMU while the ramp is still below
    2 ms, i.e. a tenth of max_age;
  * the Intelligence report gains the section, the run report shows it, a calibration run with other
    sources is refused."""
import json
import os
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import analyze_run as ar  # noqa: E402
import early_warning as ew  # noqa: E402

failures = 0


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print("     " + str(detail).strip().replace("\n", "\n     ")[:3000])


BASE = open(os.path.join(ROOT, "config", "normal.conf")).read().replace("duration = 10s", "duration = 30s")


def make(name, text):
    d = os.path.join(WORK, name)
    shutil.rmtree(d, ignore_errors=True)
    conf = d + ".conf"
    open(conf, "w").write(text)
    p = subprocess.run([SIM, "-c", conf, "-o", d, "-r", name], capture_output=True, text=True)
    c = subprocess.run([CHECK, d, "--host"], capture_output=True, text=True)
    assert p.returncode == 0 and c.returncode == 0, p.stderr + c.stderr
    return ar.load_run(d, "host")


os.makedirs(WORK, exist_ok=True)
cal = make("cal", BASE)
alarms = []
for seed in range(1, 9):
    r = ew.analyse(make(f"normal{seed}", BASE.replace("seed = 42", f"seed = {seed}")), cal)
    alarms += [(seed, a["source"], a["kind"]) for a in r["alarms"]]
expect(not alarms, "8 normal runs: no alarm", alarms)

step_text = BASE.replace("seed = 42", "seed = 7") + "\n[fault 1]\ntype = delay\nsource = 1\nat = 1500\ncount = 1500\nvalue = 300us\n"
step = make("step", step_text)
r = ew.analyse(step, cal)
imu = [a for a in r["alarms"] if a["source"] == "IMU" and a["kind"] == "mean up"]
expect(imu and 15.0 <= imu[0]["alarm_s"] - 0 <= 15.5 + 0.1, f"step +300 us at 15 s: IMU mean up at {imu[0]['alarm_s'] if imu else None} s",
       r["alarms"])
expect(not any(e["event_type"] in ("AGE_EXCEEDED", "AGE_UNCERTAIN") and e["source_id"] == 1 for e in step["events"]),
       "the hard rule (max_age 20 ms) never fires on the step")
ref = make("ref7", BASE.replace("seed = 42", "seed = 7"))
expect([w["verdict"] for w in step["windows"]] == [w["verdict"] for w in ref["windows"]],
       "window verdicts identical to the same run without the step (the warning does not touch them)")

ramp_text = BASE.replace("seed = 42", "seed = 9")
for i in range(20):
    ramp_text += f"\n[fault {i + 1}]\ntype = delay\nsource = 1\nat = {1000 + 100 * i}\ncount = 100\nvalue = {50 * (i + 1)}us\n"
ramp = make("ramp", ramp_text)
r = ew.analyse(ramp, cal)
imu = [a for a in r["alarms"] if a["source"] == "IMU" and a["kind"] == "mean up"]
level_us = 50 * (int((imu[0]["alarm_s"] * 100 - 1000) // 100) + 1) if imu else None
expect(imu and level_us is not None and level_us < 2000,
       f"ramp: IMU mean up at {imu[0]['alarm_s'] if imu else None} s, ramp then at {level_us} us (< 2 ms = max_age / 10)", r["alarms"])

out = os.path.join(WORK, "intel")
shutil.rmtree(out, ignore_errors=True)
p = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "intelligence_run.py"), os.path.join(WORK, "step"), "--mode", "host",
                    "--out", out, "--calibration", os.path.join(WORK, "cal")], capture_output=True, text=True)
rep = json.load(open(os.path.join(out, "report.json"))) if p.returncode == 0 else {}
expect(p.returncode == 0 and rep.get("early_warning", {}).get("alarms") and "Early warning" in open(os.path.join(out, "index.html")).read(),
       "Intelligence report carries the early_warning section", p.stderr)
ewj = os.path.join(WORK, "ew.json")
json.dump(rep.get("early_warning", {}), open(ewj, "w"))
p = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "run_report.py"), os.path.join(WORK, "step"), "--mode", "host",
                    "-o", os.path.join(WORK, "step.html"), "--early-warning", ewj], capture_output=True, text=True)
expect(p.returncode == 0 and "Early warnings (experimental" in open(os.path.join(WORK, "step.html")).read(),
       "run report shows the early warnings", p.stderr)
make("other", BASE.replace("rate_hz = 20\n", "rate_hz = 25\n", 1))
p = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "early_warning.py"), os.path.join(WORK, "step"), "--calibration",
                    os.path.join(WORK, "other"), "--mode", "host"], capture_output=True, text=True)
expect(p.returncode == 2 and "other sources" in p.stderr, "a calibration run with other sources (RADAR at 25 Hz) is refused",
       p.stdout + p.stderr)
sys.exit(1 if failures else 0)
