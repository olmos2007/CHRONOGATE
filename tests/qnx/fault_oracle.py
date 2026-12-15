#!/usr/bin/env python3
"""Judge a fault campaign (tests/qnx/fault_campaign.sh) from its artefacts only (CG-101).

    python3 tests/qnx/fault_oracle.py RUNS_DIR [--min-repeats N] [--json OUT.json]

RUNS_DIR is the campaign's $RUNS copied back from the target: campaign.csv and one directory per run.
The oracle does not reuse the monitor's or the supervisor's logic. It reads what the run left behind and
checks, per run:

  all runs    the supervisor ended by itself (no watchdog kill); no cg_* process was left alive;
              run_status.txt exists; COMPLETE only if cg_replay, cg_monitor and cg_runcheck all exited 0
              (read from run_status.txt), and a COMPLETE run has a manifest.json;
  none        status COMPLETE (the control must pass, or the campaign proves nothing);
  any fault   the fault was injected (else INVALID_TEST, counted apart, never as a pass);
              status is NOT COMPLETE: a run whose producer or monitor was killed or frozen must never be
              reported as a clean run;
  replay_*    (target gate T28) if events.csv and windows.csv were copied back: the monitor logged
              CLIENT_DISCONNECTED, and no window closed after that instant has the verdict PASS.

Result per case: runs, PASS, FAIL, INVALID_TEST, statuses seen, elapsed max. Exit 0 only if no run FAILs,
every case has at least --min-repeats valid runs, and nothing is INVALID_TEST.
"""
import argparse
import collections
import csv
import json
import os
import sys

FAULTS = {"replay_kill", "replay_stop", "monitor_kill", "monitor_stop"}


def read_status(run_dir):
    path = os.path.join(run_dir, "run_status.txt")
    if not os.path.isfile(path):
        return None
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            if "=" in line:
                k, v = line.rstrip("\n").split("=", 1)
                out[k] = v
    return out


def disconnect_check(run_dir):
    """-> (problems, note): T28 evidence from the monitor's own logs, if they were copied back."""
    ev, win = os.path.join(run_dir, "events.csv"), os.path.join(run_dir, "windows.csv")
    if not (os.path.isfile(ev) and os.path.isfile(win)):
        return [], "logs not copied"
    with open(ev, newline="", encoding="utf-8") as f:
        disc = [int(r["arrival_ns"]) for r in csv.DictReader(f) if r["event_type"] == "CLIENT_DISCONNECTED"]
    if not disc:
        return ["no CLIENT_DISCONNECTED logged after the producer was stopped or killed"], ""
    t = min(disc)
    with open(win, newline="", encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    after = [r for r in rows if int(r["closed_arrival_ns"]) > t]
    bad = [r["window_id"] for r in after if r["verdict"] == "PASS"]
    note = f"{len(rows)} windows, {len(after)} closed after the disconnect"
    return ([f"windows closed PASS after the disconnect: {bad[:5]}"] if bad else []), note


def judge(row, runs_dir):
    """-> (verdict, [problems], status)"""
    problems = []
    case = row["case"]
    if case not in FAULTS and case != "none":
        return "FAIL", [f"unknown case {case}"], None
    if case in FAULTS and row["inject"] == "INVALID_TEST":
        return "INVALID_TEST", ["the fault could not be injected"], None
    st = read_status(os.path.join(runs_dir, row["run_id"]))
    status = st.get("status") if st else None
    if row["supervisor"] != "finished":
        problems.append("the supervisor did not end by itself (watchdog)")
    if row["leftovers"] != "none":
        problems.append(f"processes left alive: {row['leftovers']}")
    if st is None:
        problems.append("no run_status.txt")
    else:
        exits = (st.get("replay_exit"), st.get("monitor_exit"), st.get("runcheck_exit"))
        if status == "COMPLETE" and exits != ("0", "0", "0"):
            problems.append(f"COMPLETE with exit codes {exits}")
        if status == "COMPLETE" and not os.path.isfile(os.path.join(runs_dir, row["run_id"], "manifest.json")):
            problems.append("COMPLETE without manifest.json")
    if case == "none" and status != "COMPLETE":
        problems.append(f"control run is {status}, expected COMPLETE")
    if case in FAULTS and status == "COMPLETE":
        problems.append("a faulted run is reported COMPLETE")
    if case.startswith("replay_"):
        more, note = disconnect_check(os.path.join(runs_dir, row["run_id"]))
        problems += more
        row["_note"] = note
    return ("FAIL" if problems else "PASS"), problems, status


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs_dir")
    ap.add_argument("--min-repeats", type=int, default=1)
    ap.add_argument("--json")
    a = ap.parse_args()
    with open(os.path.join(a.runs_dir, "campaign.csv"), newline="", encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    per = collections.OrderedDict()
    details = []
    for row in rows:
        verdict, problems, status = judge(row, a.runs_dir)
        c = per.setdefault(row["case"], {"runs": 0, "PASS": 0, "FAIL": 0, "INVALID_TEST": 0,
                                         "statuses": collections.Counter(), "elapsed_max_s": 0})
        c["runs"] += 1
        c[verdict] += 1
        c["statuses"][status or "none"] += 1
        c["elapsed_max_s"] = max(c["elapsed_max_s"], int(row["elapsed_s"]))
        details.append({"run_id": row["run_id"], "case": row["case"], "verdict": verdict,
                        "status": status, "elapsed_s": int(row["elapsed_s"]), "problems": problems,
                        "note": row.get("_note", "")})
        if problems and verdict != "PASS":
            print(f"{verdict} {row['run_id']}: " + "; ".join(problems))
    print(f"{'case':<14}{'runs':>5}{'PASS':>6}{'FAIL':>6}{'INVALID':>9}  max s  statuses")
    ok = True
    for case, c in per.items():
        stats = ", ".join(f"{k} {v}" for k, v in sorted(c["statuses"].items()))
        print(f"{case:<14}{c['runs']:>5}{c['PASS']:>6}{c['FAIL']:>6}{c['INVALID_TEST']:>9}  {c['elapsed_max_s']:>5}  {stats}")
        if c["FAIL"] or c["INVALID_TEST"] or c["PASS"] < a.min_repeats:
            ok = False
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump({"schema": "chronogate.fault_oracle/1", "ok": ok,
                       "cases": {k: dict(v, statuses=dict(v["statuses"])) for k, v in per.items()},
                       "runs": details}, f, indent=1)
    print("fault oracle: " + ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
