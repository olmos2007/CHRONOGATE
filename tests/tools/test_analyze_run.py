#!/usr/bin/env python3
"""Tests of tools/analyze_run.py on real host runs (T18 strict mode, T19 attribution)."""
import csv
import json
import os
import shutil
import subprocess
import sys

SIM, CHECK, WORK = sys.argv[1:4]
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ANALYZE = [sys.executable, os.path.join(ROOT, "tools", "analyze_run.py")]
failures = 0


def run(args):
    return subprocess.run(args, capture_output=True, text=True, cwd=ROOT)


def expect(cond, what, detail=""):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1
        if detail:
            print(detail)


def make_run(name, config):
    out = os.path.join(WORK, name)
    shutil.rmtree(out, ignore_errors=True)
    r = run([SIM, "-c", config, "-o", out, "-r", name])
    expect(r.returncode == 0, f"{name}: host run completes", r.stderr)
    r = run([CHECK, out, "--host"])
    expect(r.returncode == 0, f"{name}: cg_runcheck accepts", r.stdout)
    return out


os.makedirs(WORK, exist_ok=True)
demo = make_run("demo", "config/demo.conf")
report_path = os.path.join(WORK, "demo_report.json")
r = run(ANALYZE + [demo, "--mode", "host", "--json", report_path])
expect(r.returncode == 0, "demo: analysis succeeds", r.stderr)
rep = json.load(open(report_path))
expect(rep["faults_matched"] == "7/7", f"demo: every injected fault matched ({rep['faults_matched']})")
expect(rep["unattributed_candidates"] == {}, f"demo: no unattributed anomaly ({rep['unattributed_candidates']})")
expect(rep["anomalies_explained_by_config"] == {"CLOCK_DOMAIN_UNKNOWN": 1}, "demo: unknown camera clock explained by config")
expect(rep["metrics"]["handler_ns"].startswith("N/A"), "demo: host handler_ns reported as N/A")
used = sum(sum(f["secondary_events"].values()) + (1 if f["matched"] else 0) for f in rep["faults"])
anom = sum(rep["metrics"]["anomalies_by_type"].values())
expect(used + 1 == anom, f"demo: every anomaly attributed exactly once ({used} + 1 config == {anom})")

normal = make_run("normal", "config/normal.conf")
r = run(ANALYZE + [normal, "--mode", "host", "--json", os.path.join(WORK, "normal_report.json")])
rep = json.load(open(os.path.join(WORK, "normal_report.json")))
expect(r.returncode == 0 and rep["faults_matched"] == "0/0" and rep["unattributed_candidates"] == {},
       "normal: no fault, no candidate")

# T18: strict mode rejects wrong, mixed and incomplete runs
r = run(ANALYZE + [demo, "--mode", "qnx"])
expect(r.returncode == 2, "strict: a host run is not accepted as a QNX run", r.stderr)

mixed = os.path.join(WORK, "mixed")
shutil.rmtree(mixed, ignore_errors=True)
shutil.copytree(demo, mixed)
with open(os.path.join(mixed, "events.csv")) as fh:
    lines = fh.readlines()
lines[5] = "other_run" + lines[5][len("demo"):]
with open(os.path.join(mixed, "events.csv"), "w") as fh:
    fh.writelines(lines)
r = run(ANALYZE + [mixed, "--mode", "host"])
expect(r.returncode == 2, "strict: rows of another run are rejected", r.stderr)
r = run(ANALYZE + [mixed, "--mode", "host", "--allow-incomplete"])
expect(r.returncode == 2, "strict: rows of another run are rejected even without integrity checks", r.stderr)

nomanifest = os.path.join(WORK, "nomanifest")
shutil.rmtree(nomanifest, ignore_errors=True)
shutil.copytree(demo, nomanifest)
os.remove(os.path.join(nomanifest, "manifest.json"))
r = run(ANALYZE + [nomanifest, "--mode", "host"])
expect(r.returncode == 2, "strict: a run without manifest is rejected", r.stderr)
r = run(ANALYZE + [nomanifest, "--mode", "host", "--allow-incomplete"])
expect(r.returncode == 0, "--allow-incomplete analyses it anyway (and says so)", r.stderr)

badnum = os.path.join(WORK, "badnum")
shutil.rmtree(badnum, ignore_errors=True)
shutil.copytree(demo, badnum)
with open(os.path.join(badnum, "batches.csv")) as fh:
    lines = fh.readlines()
cols = lines[3].split(",")
cols[8] = "12x"
lines[3] = ",".join(cols)
with open(os.path.join(badnum, "batches.csv"), "w") as fh:
    fh.writelines(lines)
r = run(ANALYZE + [badnum, "--mode", "host"])
expect(r.returncode == 2, "strict: a non-numeric field is rejected", r.stderr)
r = run(ANALYZE + [badnum, "--mode", "host", "--allow-incomplete"])
expect(r.returncode == 2, "strict: a non-numeric field is rejected even without integrity checks", r.stderr)

# T36 (Swiss-clock P1-04): batches that share an arrival time are told apart by (request_id, attempt).
# The ipc.csv here is SYNTHETIC - derived from a host run to exercise the analyzer's QNX path; it is
# not evidence about QNX.
small = os.path.join(WORK, "small_batches")
shutil.rmtree(small, ignore_errors=True)
r = run([SIM, "-c", "config/demo.conf", "-o", small, "-r", "small", "-p", "20", "-b", "2"])
expect(r.returncode == 0, "small batches: host run completes", r.stderr)
with open(os.path.join(small, "batches.csv")) as fh:
    rows = [l.rstrip("\n").split(",") for l in fh][1:]
arrivals = [x[9] for x in rows]
expect(len(arrivals) != len(set(arrivals)), "small batches: several batches share an arrival_ns")
with open(os.path.join(small, "ipc.csv"), "w") as fh:
    fh.write("run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,server_core_ns,"
             "server_receive_ns,accepted,rejected,queue_depth\n")
    for x in rows:
        # run_id,session,batch,request,attempt,frames,acc,rej,status,arrival,core,handler,qd,qc,pw,pc
        fh.write(",".join([x[0], x[3], x[5], x[4], x[8], "0", "1000", x[10], x[9], x[6], x[7], x[12]]) + "\n")
for name, mode_fix in (("server_summary.json", None), ("client_summary.json", len(rows))):
    path = os.path.join(small, name)
    js = json.load(open(path))
    js["mode"] = "qnx"
    if mode_fix is not None:
        js["batch_attempts"] = mode_fix
    json.dump(js, open(path, "w"), indent=2)
r = run([CHECK, small])
expect(r.returncode == 0, "small batches (synthetic qnx format): cg_runcheck seals it", r.stdout)
rep_path = os.path.join(WORK, "small_report.json")
r = run(ANALYZE + [small, "--mode", "qnx", "--json", rep_path])
expect(r.returncode == 0, "small batches: analysis by (request_id, attempt) succeeds", r.stderr)
if r.returncode == 0:
    m = json.load(open(rep_path))["metrics"]
    expect(m["ipc_rows_correlated"] == f"{len(rows)}/{len(rows)}" and m["ipc_rows_receive_stamp_mismatch"] == 0,
           f"small batches: every attempt correlated exactly ({m['ipc_rows_correlated']})")
# bench_summary: metrics come from verified reports only, every index row is kept
bench_dir = os.path.join(WORK, "bench_reports")
shutil.rmtree(bench_dir, ignore_errors=True)
os.makedirs(bench_dir)
if os.path.exists(rep_path):
    shutil.copy(rep_path, os.path.join(bench_dir, "small.json"))
idx = os.path.join(WORK, "bench.index.csv")
with open(idx, "w") as fh:
    fh.write("bench_id,run_id,platform,load,scenario,batch,rep,status,end_phase,exit,analysis\n")
    fh.write("b,small,synthetic,idle,demo,2,1,COMPLETE,FINALIZE,0,ok\n")
    fh.write("b,lost,synthetic,idle,demo,2,2,TIMEOUT,RUN,1,skipped\n")
summ = os.path.join(WORK, "bench.summary.csv")
r = run([sys.executable, os.path.join(ROOT, "tools", "bench_summary.py"), idx, bench_dir, summ])
rows = list(csv.DictReader(open(summ))) if os.path.exists(summ) else []
expect(r.returncode == 0 and len(rows) == 2 and rows[0]["included"] == "1" and rows[0]["rtt_ok_p99_ns"] != ""
       and rows[1]["included"] == "0" and rows[1]["rtt_ok_p99_ns"] == "" and rows[1]["status"] == "TIMEOUT",
       "bench_summary keeps every run and fills metrics only from a verified report", r.stdout + r.stderr)

dup = os.path.join(WORK, "dup_ids")
shutil.rmtree(dup, ignore_errors=True)
shutil.copytree(small, dup)
os.remove(os.path.join(dup, "manifest.json"))
with open(os.path.join(dup, "ipc.csv")) as fh:
    lines = fh.readlines()
lines[2] = lines[1]
with open(os.path.join(dup, "ipc.csv"), "w") as fh:
    fh.writelines(lines)
r = run(ANALYZE + [dup, "--mode", "qnx", "--allow-incomplete"])
expect(r.returncode == 2 and "not unique" in r.stderr, "ambiguous (request_id, attempt) is refused explicitly", r.stderr)

print("analyze_run tests:", "passed" if failures == 0 else f"{failures} failed")
sys.exit(1 if failures else 0)
