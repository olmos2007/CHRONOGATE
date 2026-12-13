#!/usr/bin/env python3
"""Research program 1, host scaffold: which link made a window's decision late?

    p1_latency_split.py SIM WORK [--json FILE]

SYNTHETIC: the corpus v1 base recording (corpus/v1), replayed by cg_host_sim in virtual time.

A window's decision latency is closed_arrival - ref_ns. The monitor closes a window while it processes
one arriving frame (the reference itself, or the member sample that moves the member's watermark past
the tolerance), so the frame whose arrival equals closed_arrival is the critical one. The method:
  * match each window of a trial run to the base run by its reference event;
  * if the decision latency grew by less than THRESHOLD: NO_CHANGE;
  * if the window closed on a timer, or several sources' frames share the closing arrival: UNDETERMINED;
  * otherwise PRIMARY = the source of the closing frame, when that frame's own delivery (age) grew by at
    least THRESHOLD against the base; else UNDETERMINED;
  * MASKED = other links of the window (the reference, the base run's closing frame) whose delivery grew
    by at least THRESHOLD but did not decide the time.
The truth is the injection log (corpus.py transforms; the monitor does not see it). A window's answer is
CORRECT when PRIMARY and every MASKED link were injected, and WRONG otherwise.

Links covered here: delivery of the reference, delivery of each member. Not covered, PROPOSED (see
docs/research_programs.md): a sensor that stamps late (needs program 3) and a consumer waiting for the
CPU (needs the QNX kernel trace on the target)."""
import argparse
import csv
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import corpus as cp  # noqa: E402

THRESHOLD_NS = 1_000_000
NAMES = {1: "IMU", 2: "RADAR", 3: "GPS", 4: "CAMERA"}

# trial -> list of (source, first frame, count, delay)
TRIALS = {
    "reference_link": [(3, 20, 20, 20_000_000)],
    "member_link": [(2, 40, 40, 20_000_000)],
    "two_links": [(3, 20, 20, 20_000_000), (2, 40, 40, 20_000_000)],
    "off_path": [(1, 200, 200, 8_000_000)],
    "near_tie": [(3, 20, 20, 17_000_000)],
}


def make(base_rows, spec):
    rows = [dict(x) for x in base_rows]
    log = []
    for src, first, count, d in spec:
        rows, part = cp.t_transport_delay(rows, {"source": src, "first": first, "count": count, "delay_ns": d})
        log += part
    return rows, log


def load(run):
    w = cp.read_csv(os.path.join(run, "windows.csv"))
    e = cp.read_csv(os.path.join(run, "events.csv"))
    acc = {}
    by_arrival = {}
    for x in e:
        if x["event_type"] == "ACCEPT" and x["capture_ns"]:
            k = (int(x["source_id"]), int(x["boot_id"]), int(x["sequence"]))
            acc[k] = (int(x["arrival_ns"]), int(x["capture_ns"]))
            by_arrival.setdefault(int(x["arrival_ns"]), []).append(k)
    wins = {}
    for r in w:
        wins[(r["group_id"], int(r["ref_source"]), int(r["ref_boot_id"]), int(r["ref_sequence"]))] = r
    return wins, acc, by_arrival


def closing(r, by_arrival):
    if r["close_reason"] != "READY":
        return None
    frames = by_arrival.get(int(r["closed_arrival_ns"]), [])
    sources = {f[0] for f in frames}
    if len(sources) != 1:
        return None
    return frames[0]


def delivery(acc, k):
    if k not in acc:
        return None
    a, c = acc[k]
    return a - c


def analyse(base, trial, injected):
    bw, bacc, bby = base
    tw, tacc, tby = trial
    out = []
    for key, b in bw.items():
        t = tw.get(key)
        if t is None:
            continue
        db = int(b["closed_arrival_ns"]) - int(b["ref_ns"])
        dt = int(t["closed_arrival_ns"]) - int(t["ref_ns"])
        ref = key[1:]
        truth = set()
        grown = {}
        cb, ct = closing(b, bby), closing(t, tby)
        for k in {ref, cb, ct} - {None}:
            x, y = delivery(bacc, k), delivery(tacc, k)
            if x is not None and y is not None and y - x >= THRESHOLD_NS:
                grown[k[0]] = y - x
            if k in injected:
                truth.add(k[0])
        if dt - db < THRESHOLD_NS:
            answer = {"class": "NO_CHANGE"}
        elif ct is None:
            answer = {"class": "UNDETERMINED", "why": "closed on a timer or by frames of several sources"}
        elif ct[0] not in grown:
            answer = {"class": "UNDETERMINED", "why": "the closing frame's delivery did not grow"}
        else:
            answer = {"class": "LOCALIZED", "primary": ct[0], "masked": sorted(s for s in grown if s != ct[0])}
        if answer["class"] == "LOCALIZED":
            ok = answer["primary"] in truth and set(answer["masked"]) <= truth
            answer["score"] = "CORRECT" if ok else "WRONG"
        elif answer["class"] == "NO_CHANGE":
            answer["score"] = "CORRECT" if not (truth & {ref[0]}) or dt - db < THRESHOLD_NS else "WRONG"
        else:
            answer["score"] = "UNDETERMINED"
        answer.update({"window": t["window_id"], "decision_delay_change_ns": dt - db, "injected": sorted(truth)})
        out.append(answer)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sim")
    ap.add_argument("work")
    ap.add_argument("--json", default=None)
    a = ap.parse_args()
    corpus = os.path.join(ROOT, "corpus", "v1")
    m = cp.load_manifest(corpus)
    conf = os.path.join(corpus, m["base"]["config"])
    base_rec = os.path.join(corpus, m["base"]["recording"])
    os.makedirs(a.work, exist_ok=True)
    cp.run_sim(a.sim, conf, base_rec, os.path.join(a.work, "base"), "base")
    base = load(os.path.join(a.work, "base"))
    base_rows = cp.read_rows(base_rec)
    report = {"synthetic": True, "threshold_ns": THRESHOLD_NS, "trials": {}}
    for name, spec in TRIALS.items():
        rows, log = make(base_rows, spec)
        d = os.path.join(a.work, name)
        os.makedirs(d, exist_ok=True)
        rec = os.path.join(d, "recording.csv")
        cp.write_rows(rec, rows)
        cp.run_sim(a.sim, conf, rec, os.path.join(d, "run"), name)
        injected = {tuple(c["row"]) for c in log}
        res = analyse(base, load(os.path.join(d, "run")), injected)
        changed = [r for r in res if r["class"] != "NO_CHANGE"]
        tally = {}
        for r in changed:
            tally[r["score"]] = tally.get(r["score"], 0) + 1
        primaries = {}
        for r in changed:
            if r["class"] == "LOCALIZED":
                lab = NAMES[r["primary"]] + ("" if not r["masked"] else " (masked: %s)" % ",".join(NAMES[s] for s in r["masked"]))
                primaries[lab] = primaries.get(lab, 0) + 1
        verdicts = {}
        for w in cp.read_csv(os.path.join(d, "run", "windows.csv")):
            verdicts[w["verdict"]] = verdicts.get(w["verdict"], 0) + 1
        report["trials"][name] = {"injected": [{"source": NAMES[s], "frames": [f, f + c - 1], "delay_ns": dl}
                                                for s, f, c, dl in spec],
                                  "windows_with_later_decision": len(changed), "scores": tally,
                                  "answers": primaries, "verdicts": verdicts}
    print("research program 1 (host scaffold, SYNTHETIC corpus v1)")
    for name, r in report["trials"].items():
        print("  %-15s later decisions %3d  %s  %s" % (name, r["windows_with_later_decision"], r["scores"], r["answers"]))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(report, f, indent=1)
            f.write("\n")
    return report


if __name__ == "__main__":
    main()
