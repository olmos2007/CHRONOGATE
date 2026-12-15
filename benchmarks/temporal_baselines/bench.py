#!/usr/bin/env python3
"""Temporal baselines B0-B3 against CHRONOGATE (B4) on one input, judged against hidden truth (CG-201, reduced).

    bench.py CORPUS --sim PATH [--work DIR] [--json OUT]       run cg_host_sim (B4) here
    bench.py CORPUS --emit DIR                                  only write the recordings (to run B4 elsewhere)
    bench.py CORPUS --runs DIR [--json OUT]                     B4 from runs made elsewhere: DIR/<trial>/{windows,events}.csv

CORPUS is a corpus version (corpus/v1). Its trials are applied with tools/corpus.py's own transforms, and every
row also keeps its TRUE capture time (the base recording's stamp, before the transform). Two bench-only trials
are added (see EXTRA_TRIALS); they are not part of the corpus and its manifest.

What every method sees: per sample the source, generation (boot id), sequence, stamp, declared stamp
uncertainty and arrival time; the group of monitor.conf (reference GPS, members IMU 5 ms and RADAR 30 ms,
max_skew 20 ms, timeout 300 ms). Nothing is tuned: every method uses the tolerances of the config.

  B0  latest available: at the reference's arrival, the last arrived sample of each member; always PASS.
  B1  nearest stamp with tolerance, at the reference's arrival: FAIL if a member has no sample within its
      tolerance or the stamps spread over max_skew, else PASS.
  B2  timestamp-aware buffering with a watermark and a timeout (an approximate-time matcher): waits until each
      member has a sample stamped past the reference + tolerance, or the timeout; nearest stamp; no candidate
      -> no output (UNKNOWN); spread over max_skew -> FAIL; else PASS.
  B3  B2 with stamps as intervals [stamp - u, stamp + u]: PASS if the upper skew bound <= max_skew, FAIL if the
      lower bound > max_skew, else UNKNOWN; no loss ledger (a missing candidate is FAIL), no generations.
  B4  CHRONOGATE: the verdict of cg_host_sim and its WINDOW_MEMBER selection (INDETERMINATE -> UNKNOWN).

Truth, from true times (hidden from every method):
  a selection is SAFE when each member's true time is within its tolerance of the reference's true time and
  the true times spread <= max_skew; a PASS is judged by this alone (is the fused data really consistent?).
  A stamp is honest when |stamp - true| <= its declared uncertainty. The window's label, used to judge FAIL
  and UNKNOWN:
  OK            the reference stamp is honest and a safe selection of honest samples was delivered in time;
  BAD_TIME      not OK because a stamp is dishonest (a clock fault): FAIL or UNKNOWN is right, and a PASS
                is still correct if its selection happens to be truly consistent;
  MISSING       none among the delivered samples, but one existed before transport loss;
  INCONSISTENT  none at all.
Scores: correct PASS (PASS with a safe selection), UNSAFE PASS (PASS with any other selection), false FAIL
(FAIL when OK), coverage loss (UNKNOWN when OK), correct reject (FAIL or UNKNOWN when not OK), and among those,
FAIL on MISSING (a loss reported as a timing fault). Exit 0 unless an input is wrong.
"""
import argparse
import collections
import csv
import itertools
import json
import os
import random
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools"))
import corpus  # noqa: E402  (the corpus's own transforms; nothing else)

REF, MEMBERS, MAX_SKEW, TIMEOUT = 3, {1: 5_000_000, 2: 30_000_000}, 20_000_000, 300_000_000
DOMAIN_UNC = {1: 0, 2: 1_000}          # source -> uncertainty of its clock domain (monitor.conf)
EPS = 1_000                             # 1 us: what counts as an exact stamp
METHODS = ["B0", "B1", "B2", "B3", "B4"]
NAMES = {"B0": "latest available", "B1": "nearest stamp + tolerance", "B2": "watermark/timeout matcher",
         "B3": "interval-aware matcher", "B4": "CHRONOGATE"}


def t_honest_jitter(rows, p):
    """Bench-only: RADAR frames report a wide uncertainty AND their stamps really are off, by a seeded error
    inside that uncertainty. The stamps are honest; only interval reasoning knows how far to trust them."""
    rnd = random.Random(p["seed"])
    log = []
    for k, x in enumerate(corpus.frames_of(rows, p["source"])):
        if p["first"] <= k < p["first"] + p["count"]:
            err = rnd.randint(-p["uncertainty_ns"] * 9 // 10, p["uncertainty_ns"] * 9 // 10)
            log.append({"row": corpus.key(x), "frame": k, "stamp_error_ns": err})
            x["capture"] += err
            x["unc"] = p["uncertainty_ns"]
    return rows, log


def t_drift(rows, p):
    """Bench-only: a source's clock drifts (ppm) from frame `first` on, with no new mapping: a slowly growing
    stamp error that passes the tolerances part-way through."""
    log = []
    frames = corpus.frames_of(rows, p["source"])
    t0 = frames[p["first"]]["capture"]
    for k, x in enumerate(frames):
        if k >= p["first"]:
            err = (x["capture"] - t0) * p["ppm"] // 1_000_000
            log.append({"row": corpus.key(x), "frame": k, "stamp_error_ns": err})
            x["capture"] += err
    return rows, log


EXTRA_TRIALS = [
    {"name": "x_honest_jitter", "transform": "honest_jitter",
     "params": {"source": 2, "first": 60, "count": 40, "uncertainty_ns": 25_000_000, "seed": 7}},
    # GPS drifts against the clock it shares with the IMU (domain 1, declared exact): kept as first run,
    # although one clock drifting against itself is not physical; see README.
    {"name": "x_drift", "transform": "drift", "params": {"source": 3, "first": 20, "ppm": 8000}},
    # the physical case: RADAR's own oscillator (domain 2) drifts with no new mapping
    {"name": "x_drift_member", "transform": "drift", "params": {"source": 2, "first": 40, "ppm": 8000}},
    # the same oscillator running slow: its stamps fall behind and never look like the future
    {"name": "x_drift_member_slow", "transform": "drift", "params": {"source": 2, "first": 40, "ppm": -8000}},
]
EXTRA = {"honest_jitter": t_honest_jitter, "drift": t_drift}


def trials(cdir):
    m = corpus.load_manifest(cdir)
    out = [{"name": "base", "transform": None, "params": {}}]
    out += [{"name": t["name"], "transform": t["transform"], "params": t["params"]} for t in m["trials"]]
    return m, out + EXTRA_TRIALS


def build(cdir, m, t):
    rows = corpus.read_rows(os.path.join(cdir, m["base"]["recording"]))
    for x in rows:
        x["true"] = x["capture"]        # hidden truth: copied with the row by every transform
    base = [dict(x) for x in rows]
    if t["transform"] in corpus.TRANSFORMS:
        rows, _ = corpus.TRANSFORMS[t["transform"]](rows, t["params"])
    elif t["transform"] in EXTRA:
        rows, _ = EXTRA[t["transform"]](rows, t["params"])
    return base, rows


# ---------------------------------------------------------------- truth

def honest(x):
    return abs(x["capture"] - x["true"]) <= x["unc"] + DOMAIN_UNC.get(x["source"], 0) + EPS


def safe(ref, sel):
    """Is fusing this selection actually safe? By true times only: what the samples really are, whatever
    their stamps say. A wrong stamp that still leaves the data consistent is not an unsafe PASS."""
    if set(sel) != set(MEMBERS):
        return False
    ts = [ref["true"]]
    for s, x in sel.items():
        if abs(x["true"] - ref["true"]) > MEMBERS[s] + EPS:
            return False
        ts.append(x["true"])
    return max(ts) - min(ts) <= MAX_SKEW + EPS


def exists_safe(ref, pool, need_honest=True):
    cands = []
    for s, tol in MEMBERS.items():
        c = [x for x in pool if x["source"] == s and abs(x["true"] - ref["true"]) <= tol + EPS
             and (honest(x) or not need_honest)]
        if not c:
            return False
        cands.append(c)
    for combo in itertools.product(*cands):
        ts = [ref["true"]] + [x["true"] for x in combo]
        if max(ts) - min(ts) <= MAX_SKEW + EPS:
            return True
    return False


def truth(ref, rows, base):
    deadline = ref["send"] + TIMEOUT
    pool = [x for x in rows if x["send"] <= deadline and x["source"] in MEMBERS]
    if honest(ref) and exists_safe(ref, pool):
        return "OK"
    if not honest(ref) or exists_safe(ref, pool, need_honest=False):
        return "BAD_TIME"
    bpool = [x for x in base if x["source"] in MEMBERS]
    return "MISSING" if exists_safe(ref, bpool) else "INCONSISTENT"


# ---------------------------------------------------------------- baselines

def unc(x):
    return x["unc"] + DOMAIN_UNC.get(x["source"], 0)


def nearest(ref, pool, s):
    c = [x for x in pool if x["source"] == s]
    return min(c, key=lambda x: (abs(x["capture"] - ref["capture"]), -x["send"])) if c else None


def b0(ref, rows):
    pool = [x for x in rows if x["send"] <= ref["send"]]
    sel = {}
    for s in MEMBERS:
        c = [x for x in pool if x["source"] == s]
        if c:
            sel[s] = max(c, key=lambda x: x["send"])
    return ("PASS" if len(sel) == len(MEMBERS) else "UNKNOWN"), sel


def spread(ref, sel):
    ts = [ref["capture"]] + [x["capture"] for x in sel.values()]
    return max(ts) - min(ts)


def b1(ref, rows):
    pool = [x for x in rows if x["send"] <= ref["send"]]
    sel = {}
    for s, tol in MEMBERS.items():
        x = nearest(ref, pool, s)
        if x is None or abs(x["capture"] - ref["capture"]) > tol:
            return "FAIL", sel
        sel[s] = x
    return ("PASS" if spread(ref, sel) <= MAX_SKEW else "FAIL"), sel


def decide_time(ref, rows):
    """Watermark: the first arrival after which every member has a sample stamped past ref + tolerance."""
    deadline = ref["send"] + TIMEOUT
    t = ref["send"]
    for s, tol in MEMBERS.items():
        past = [x["send"] for x in rows if x["source"] == s and x["capture"] > ref["capture"] + tol
                and x["send"] >= 0]
        first = min((a for a in past if a >= 0), default=None)
        t = max(t, first if first is not None else deadline)
    return min(t, deadline)


def b2(ref, rows, intervals=False):
    t = decide_time(ref, rows)
    pool = [x for x in rows if x["send"] <= t]
    sel = {}
    for s, tol in MEMBERS.items():
        x = nearest(ref, pool, s)
        if x is not None:
            d = abs(x["capture"] - ref["capture"])
            if (d - (unc(x) + unc(ref) if intervals else 0)) > tol:
                x = None
        if x is None:
            return ("FAIL" if intervals else "UNKNOWN"), sel
        sel[s] = x
    if not intervals:
        return ("PASS" if spread(ref, sel) <= MAX_SKEW else "FAIL"), sel
    items = [ref] + list(sel.values())
    lo = [x["capture"] - unc(x) for x in items]
    hi = [x["capture"] + unc(x) for x in items]
    upper = max(hi) - min(lo)
    lower = max(0, max(lo) - min(hi))
    if upper <= MAX_SKEW:
        return "PASS", sel
    return ("FAIL" if lower > MAX_SKEW else "UNKNOWN"), sel


def b3(ref, rows):
    return b2(ref, rows, intervals=True)


def b4_decisions(run_dir, rows):
    """(ref source, boot, seq) -> (decision, selection) from a cg_host_sim run."""
    with open(os.path.join(run_dir, "windows.csv"), newline="") as f:
        wins = list(csv.DictReader(f))
    with open(os.path.join(run_dir, "events.csv"), newline="") as f:
        members = collections.defaultdict(list)
        for e in csv.DictReader(f):
            if e["event_type"] == "WINDOW_MEMBER":
                members[(e["group_id"], e["window_id"])].append(
                    (int(e["source_id"]), int(e["boot_id"]), int(e["sequence"])))
    by_key = {}
    for x in rows:
        by_key.setdefault((x["source"], x["boot"], x["seq"]), x)
    out = {}
    for w in wins:
        sel = {}
        for k in members.get((w["group_id"], w["window_id"]), []):
            if k in by_key and k[0] in MEMBERS:
                sel[k[0]] = by_key[k]
        d = {"PASS": "PASS", "FAIL": "FAIL"}.get(w["verdict"], "UNKNOWN")
        out[(int(w["ref_source"]), int(w["ref_boot_id"]), int(w["ref_sequence"]))] = (d, sel)
    return out


# ---------------------------------------------------------------- scoring

def score(dec, sel, ref, label):
    if dec == "PASS":
        return "correct_pass" if safe(ref, sel) else "unsafe_pass"
    if label == "OK":
        return "false_fail" if dec == "FAIL" else "coverage_loss"
    if dec == "FAIL" and label == "MISSING":
        return "fail_on_missing"
    return "correct_reject"


COLS = ["correct_pass", "unsafe_pass", "false_fail", "coverage_loss", "correct_reject", "fail_on_missing"]


def bench_trial(rows, base, b4):
    refs = sorted((x for x in rows if x["source"] == REF), key=lambda x: x["send"])
    labels = collections.Counter()
    res = {m: collections.Counter() for m in METHODS}
    for ref in refs:
        label = truth(ref, rows, base)
        labels[label] += 1
        decisions = {"B0": b0(ref, rows), "B1": b1(ref, rows), "B2": b2(ref, rows), "B3": b3(ref, rows)}
        if b4 is not None:
            decisions["B4"] = b4.get((ref["source"], ref["boot"], ref["seq"]), ("UNKNOWN", {}))
        for m, (d, sel) in decisions.items():
            res[m][score(d, sel, ref, label)] += 1
    return labels, res


def write_recording(rows, path):
    corpus.write_rows(path, rows)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("corpus")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--sim")
    g.add_argument("--runs")
    g.add_argument("--emit")
    ap.add_argument("--work", default="bench-work")
    ap.add_argument("--json")
    a = ap.parse_args()
    m, ts = trials(a.corpus)
    conf = os.path.join(a.corpus, m["base"]["config"])
    report = {"schema": "chronogate.temporal_baselines/1", "methods": NAMES, "trials": {}}
    total = {mm: collections.Counter() for mm in METHODS}
    total_labels = collections.Counter()
    for t in ts:
        base, rows = build(a.corpus, m, t)
        if a.emit:
            os.makedirs(os.path.join(a.emit, t["name"]), exist_ok=True)
            write_recording(rows, os.path.join(a.emit, t["name"], "recording.csv"))
            continue
        if a.sim:
            d = os.path.join(a.work, t["name"])
            os.makedirs(d, exist_ok=True)
            rec = os.path.join(d, "recording.csv")
            write_recording(rows, rec)
            corpus.run_sim(a.sim, conf, rec, os.path.join(d, "run"), t["name"])
            run_dir = os.path.join(d, "run")
        else:
            run_dir = os.path.join(a.runs, t["name"])
        labels, res = bench_trial(rows, base, b4_decisions(run_dir, rows))
        report["trials"][t["name"]] = {"transform": t["transform"], "params": t["params"],
                                       "truth": dict(labels), "scores": {k: dict(v) for k, v in res.items()}}
        total_labels.update(labels)
        for mm in METHODS:
            total[mm].update(res[mm])
        print(f"\n{t['name']}  truth: " + ", ".join(f"{k} {v}" for k, v in sorted(labels.items())))
        print(f"  {'method':<30}" + "".join(f"{c:>16}" for c in COLS))
        for mm in METHODS:
            print(f"  {mm + ' ' + NAMES[mm]:<30}" + "".join(f"{res[mm][c]:>16}" for c in COLS))
    if a.emit:
        print(f"recordings written to {a.emit}; config {conf}")
        return 0
    print("\nALL TRIALS  truth: " + ", ".join(f"{k} {v}" for k, v in sorted(total_labels.items())))
    print(f"  {'method':<30}" + "".join(f"{c:>16}" for c in COLS))
    for mm in METHODS:
        print(f"  {mm + ' ' + NAMES[mm]:<30}" + "".join(f"{total[mm][c]:>16}" for c in COLS))
    report["total"] = {"truth": dict(total_labels), "scores": {k: dict(v) for k, v in total.items()}}
    if a.json:
        with open(a.json, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
