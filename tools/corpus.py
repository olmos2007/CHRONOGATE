#!/usr/bin/env python3
"""Versioned corpus: recording -> transform -> expected result.

A corpus version (corpus/v1) holds
  base/monitor.conf     the monitor configuration of every trial;
  base/recording.csv    the base recording, in the scenario.csv format cg_host_sim / cg_replay replay;
  manifest.json         provenance, licence, SHA-256 of both files, and for every trial its transform
                        parameters and its expected result.

A trial applies one transform to the base recording. The transform writes two files:
  recording.csv         what the monitor gets: the fault/fault_id columns stay empty, so nothing in the
                        input says what was changed;
  injections.json       the log of what was changed, row by row. Only the checker reads it.

The checker replays the base and the transformed recording through cg_host_sim, then decides from the
injection log alone which windows a change reaches: a window is affected when its reference, or a sample
the base run selected for it (WINDOW_MEMBER), is a changed row, or when it starts after a change that is
declared to hold from then on (a restart). The expected result of the trial says what affected and
unaffected windows must show, and which events must appear. It is written in the manifest before the run,
not taken from it.

Usage:
  corpus.py apply  CORPUS_DIR TRIAL OUT_DIR       write the transformed recording and the injection log
  corpus.py check  CORPUS_DIR [--sim PATH] [--trial NAME] [--keep DIR] [--json]
  corpus.py verify CORPUS_DIR                     only the checksums of the manifest
Exit status: 0 all trials as expected, 1 a mismatch, 2 usage or input error."""
import argparse
import csv
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile

HEADER = ["send_offset_ns", "source_id", "boot_id", "sequence", "capture_offset_ns",
          "uncertainty_ns", "fault", "fault_id"]


class CorpusError(Exception):
    pass


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(corpus):
    path = os.path.join(corpus, "manifest.json")
    try:
        with open(path) as f:
            m = json.load(f)
    except (OSError, ValueError) as e:
        raise CorpusError("cannot read %s: %s" % (path, e))
    if m.get("schema") != "chronogate.corpus/1":
        raise CorpusError("%s: schema is not chronogate.corpus/1" % path)
    return m


def verify(corpus, m):
    bad = []
    for name, want in sorted(m["files"].items()):
        p = os.path.join(corpus, name)
        if not os.path.isfile(p):
            bad.append("%s: missing" % name)
        elif sha256(p) != want:
            bad.append("%s: SHA-256 differs from the manifest" % name)
    return bad


def read_rows(path):
    with open(path, newline="") as f:
        r = csv.reader(f)
        head = next(r)
        if head != HEADER:
            raise CorpusError("%s: not a scenario.csv header" % path)
        rows = []
        for line in r:
            rows.append({"send": int(line[0]), "source": int(line[1]), "boot": int(line[2]),
                         "seq": int(line[3]), "capture": int(line[4]), "unc": int(line[5])})
    return rows


def write_rows(path, rows):
    with open(path, "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(HEADER)
        for x in sorted(rows, key=lambda x: (x["send"], x["source"], x["capture"])):
            w.writerow([x["send"], x["source"], x["boot"], x["seq"], x["capture"], x["unc"], "", 0])


def frames_of(rows, source):
    """Rows of one source in capture order: index k is the source's k-th frame."""
    return sorted((x for x in rows if x["source"] == source), key=lambda x: x["capture"])


def key(x):
    return [x["source"], x["boot"], x["seq"]]


# ---------------------------------------------------------------- transforms
# Each returns the injection log entries; rows are changed in place (or removed / added).

def t_clock_shift(rows, p):
    """The source's clock is off by a known amount: its capture stamps move, its send times do not."""
    log = []
    for k, x in enumerate(frames_of(rows, p["source"])):
        if p["first"] <= k < p["first"] + p["count"]:
            log.append({"row": key(x), "frame": k, "field": "capture_offset_ns",
                        "before": x["capture"], "after": x["capture"] + p["shift_ns"]})
            x["capture"] += p["shift_ns"]
    return rows, log


def t_transport_delay(rows, p):
    """The transport holds frames longer: send (arrival) times move, capture stamps do not."""
    log = []
    for k, x in enumerate(frames_of(rows, p["source"])):
        if p["first"] <= k < p["first"] + p["count"]:
            log.append({"row": key(x), "frame": k, "field": "send_offset_ns",
                        "before": x["send"], "after": x["send"] + p["delay_ns"]})
            x["send"] += p["delay_ns"]
    return rows, log


def t_lost_candidate(rows, p):
    """Frames of a member are lost in transport: every k-th frame in a range is removed."""
    gone = set()
    log = []
    for k, x in enumerate(frames_of(rows, p["source"])):
        if p["first"] <= k < p["first"] + p["count"] and (k - p["first"]) % p["every"] == 0:
            gone.add(id(x))
            log.append({"row": key(x), "frame": k, "field": "row", "before": "present", "after": "removed"})
    return [x for x in rows if id(x) not in gone], log


def t_restart(rows, p):
    """The source restarts at frame `at`: a new generation, sequence numbers from `restart_seq`, and its
    clock starts again from an earlier value (capture stamps move back by `clock_step_ns`) without a new
    clock mapping. One frame of the old generation is sent again after the restart."""
    log = []
    frames = frames_of(rows, p["source"])
    bits = p["sequence_bits"]
    mask = (1 << bits) - 1
    old = frames[p["replay_frame"]]
    replay = dict(old)
    restart_send = frames[p["at"]]["send"]
    for k, x in enumerate(frames):
        if k >= p["at"]:
            before = key(x)
            x["boot"] = p["new_boot"]
            x["seq"] = (p["restart_seq"] + (k - p["at"])) & mask
            x["capture"] += p["clock_step_ns"]
            log.append({"row": before, "frame": k, "field": "boot_id,sequence,capture_offset_ns",
                        "before": before, "after": key(x), "capture_step_ns": p["clock_step_ns"]})
    replay["send"] = restart_send + p["replay_after_ns"]
    rows.append(replay)
    log.append({"row": key(replay), "frame": p["replay_frame"], "field": "row", "before": "sent once",
                "after": "sent again %d ns after the restart" % p["replay_after_ns"]})
    return rows, log


def t_weak_observability(rows, p):
    """The source reports a wide stamp uncertainty: the sample is kept, but its time is known only coarsely."""
    log = []
    for k, x in enumerate(frames_of(rows, p["source"])):
        if p["first"] <= k < p["first"] + p["count"]:
            log.append({"row": key(x), "frame": k, "field": "uncertainty_ns",
                        "before": x["unc"], "after": p["uncertainty_ns"]})
            x["unc"] = p["uncertainty_ns"]
    return rows, log


TRANSFORMS = {
    "clock_shift": t_clock_shift,
    "transport_delay": t_transport_delay,
    "lost_candidate": t_lost_candidate,
    "restart": t_restart,
    "weak_observability": t_weak_observability,
}


def find_trial(m, name):
    for t in m["trials"]:
        if t["name"] == name:
            return t
    raise CorpusError("no trial %r in the manifest" % name)


def apply(corpus, m, trial, out_dir):
    t = find_trial(m, trial)
    if t["transform"] not in TRANSFORMS:
        raise CorpusError("unknown transform %r" % t["transform"])
    os.makedirs(out_dir, exist_ok=True)
    base = os.path.join(corpus, m["base"]["recording"])
    rows, log = TRANSFORMS[t["transform"]](read_rows(base), t["params"])
    rec = os.path.join(out_dir, "recording.csv")
    write_rows(rec, rows)
    entry = {"schema": "chronogate.corpus.injections/1", "corpus": m["version"], "trial": t["name"],
             "transform": t["transform"], "params": t["params"],
             "base_recording_sha256": sha256(base), "recording_sha256": sha256(rec),
             "note": "Read by the checker only. The monitor sees recording.csv, whose fault columns are empty.",
             "changes": log}
    with open(os.path.join(out_dir, "injections.json"), "w") as f:
        json.dump(entry, f, indent=1)
        f.write("\n")
    return rec, entry


# ---------------------------------------------------------------- checking

def run_sim(sim, conf, rec, out, run_id):
    r = subprocess.run([sim, "-c", conf, "-s", rec, "-o", out, "-r", run_id],
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if r.returncode != 0:
        raise CorpusError("cg_host_sim failed on %s: %s" % (rec, r.stderr.strip()[-400:]))


def read_csv(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def selections(events):
    """(group, window) -> list of (source, boot, seq) the run selected, from WINDOW_MEMBER."""
    sel = {}
    for e in events:
        if e["event_type"] == "WINDOW_MEMBER":
            sel.setdefault((e["group_id"], e["window_id"]), []).append(
                (int(e["source_id"]), int(e["boot_id"]), int(e["sequence"])))
    return sel


def affected_windows(base_windows, base_events, inj):
    """Base windows the injection log reaches, keyed by (group, ref_source, ref_boot, ref_seq)."""
    changed = set()
    from_ns = None
    for c in inj["changes"]:
        changed.add(tuple(c["row"]))
    if inj["transform"] == "restart":
        p = inj["params"]
        # from the first restarted frame on, every window that could select the source is reached
        firsts = [c for c in inj["changes"] if c["field"].startswith("boot_id")]
        if firsts:
            from_ns = None   # resolved below from the base events (capture time of that frame)
            first = tuple(firsts[0]["row"])
            for e in base_events:
                if e["event_type"] == "ACCEPT" and (int(e["source_id"]), int(e["boot_id"]),
                                                    int(e["sequence"])) == first:
                    from_ns = int(e["capture_ns"])
                    break
            if from_ns is None:
                raise CorpusError("restart: the first restarted frame is not in the base run")
            from_ns -= p.get("reach_back_ns", 0)
    sel = selections(base_events)
    out = {}
    for w in base_windows:
        wkey = (w["group_id"], w["ref_source"], w["ref_boot_id"], w["ref_sequence"])
        ref = (int(w["ref_source"]), int(w["ref_boot_id"]), int(w["ref_sequence"]))
        picked = sel.get((w["group_id"], w["window_id"]), [])
        hit = ref in changed or any(s in changed for s in picked)
        if from_ns is not None and int(w["ref_ns"]) >= from_ns:
            hit = True
        out[wkey] = hit
    return out


def match(row, want):
    """want: {"verdict": V or [V..], "evidence": E or [E..], "flags_any": [..], "status": S}."""
    names = {1: "LOSS", 2: "CONTRACT", 4: "MERGED", 8: "EARLY_CLOSE"}
    for field in ("verdict", "evidence", "status"):
        if field in want:
            allowed = want[field] if isinstance(want[field], list) else [want[field]]
            if row[field] not in allowed:
                return "%s %s, expected %s" % (field, row[field], "/".join(allowed))
    if "flags_any" in want:
        flags = {names[b] for b in names if int(row["evidence_flags"]) & b}
        if not flags & set(want["flags_any"]):
            return "evidence_flags %s, expected one of %s" % (sorted(flags) or "none", want["flags_any"])
    return None


def check_trial(corpus, m, t, sim, work, base_run):
    conf = os.path.join(corpus, m["base"]["config"])
    tdir = os.path.join(work, t["name"])
    rec, inj = apply(corpus, m, t["name"], tdir)
    run = os.path.join(tdir, "run")
    run_sim(sim, conf, rec, run, t["name"])
    exp = t["expected"]
    problems = []

    bw, be = base_run
    tw = read_csv(os.path.join(run, "windows.csv"))
    te = read_csv(os.path.join(run, "events.csv"))
    reach = affected_windows(bw, be, inj)
    by_key = {(w["group_id"], w["ref_source"], w["ref_boot_id"], w["ref_sequence"]): w for w in tw}

    n_aff = sum(1 for v in reach.values() if v)
    if "affected_windows" in exp and n_aff != exp["affected_windows"]:
        problems.append("the injection log reaches %d windows, the manifest expects %d"
                        % (n_aff, exp["affected_windows"]))
    counts = {"affected": {}, "unaffected": {}}
    for wkey, hit in sorted(reach.items(), key=lambda kv: int(kv[0][3])):
        side = "affected" if hit else "unaffected"
        row = by_key.get(wkey)
        if row is None:
            if exp[side].get("may_be_absent"):
                counts[side]["ABSENT"] = counts[side].get("ABSENT", 0) + 1
                continue
            problems.append("window of reference %s/%s/%s: absent from the trial run" % wkey[1:])
            continue
        counts[side][row["verdict"]] = counts[side].get(row["verdict"], 0) + 1
        why = match(row, exp[side])
        if why:
            problems.append("%s window %s:%s (reference seq %s): %s"
                            % (side, row["group_id"], row["window_id"], wkey[3], why))
    extra = [w for k, w in by_key.items() if k not in reach]
    if extra and "new_windows" in exp:
        for w in extra:
            why = match(w, exp["new_windows"])
            if why:
                problems.append("new window %s:%s: %s" % (w["group_id"], w["window_id"], why))
    elif extra:
        problems.append("%d windows not in the base run" % len(extra))

    ev_counts = {}
    for e in te:
        ev_counts[e["event_type"]] = ev_counts.get(e["event_type"], 0) + 1
    for name, n in exp.get("events", {}).items():
        if ev_counts.get(name, 0) != n:
            problems.append("%d %s events, expected %d" % (ev_counts.get(name, 0), name, n))

    if "age_shift" in exp:
        # every delayed frame's age, as the monitor measured it, moves by exactly the injected delay
        base_age = {(e["source_id"], e["boot_id"], e["sequence"]): int(e["age_ns"])
                    for e in be if e["event_type"] == "ACCEPT" and e["age_ns"]}
        t_age = {(e["source_id"], e["boot_id"], e["sequence"]): int(e["age_ns"])
                 for e in te if e["event_type"] == "ACCEPT" and e["age_ns"]}
        wrong = 0
        for c in inj["changes"]:
            k = tuple(str(v) for v in c["row"])
            d = c["after"] - c["before"]
            if k not in t_age or k not in base_age or t_age[k] - base_age[k] != d:
                wrong += 1
        if wrong:
            problems.append("%d of %d delayed frames: age did not move by the injected delay"
                            % (wrong, len(inj["changes"])))

    # both validators must accept the trial run: cg_runcheck (C, seals it) and analyze_run.py (Python)
    runcheck = os.path.join(os.path.dirname(os.path.abspath(sim)), "cg_runcheck")
    rc = subprocess.run([runcheck, run, "--host"], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
    if rc.returncode != 0:
        problems.append("cg_runcheck rejected the trial run: " + rc.stderr.strip()[-300:])
    else:
        rc = subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                          "analyze_run.py"), "--mode", "host", run],
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if rc.returncode != 0 or "REJECTED" in rc.stdout:
            problems.append("analyze_run.py rejected the trial run: " + rc.stdout.strip()[-300:])

    return {"trial": t["name"], "transform": t["transform"], "changes": len(inj["changes"]),
            "affected_windows": n_aff, "verdicts": counts,
            "events": {k: ev_counts.get(k, 0) for k in exp.get("events", {})},
            "result": "AS EXPECTED" if not problems else "MISMATCH", "problems": problems}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    a = sub.add_parser("apply")
    a.add_argument("corpus")
    a.add_argument("trial")
    a.add_argument("out_dir")
    c = sub.add_parser("check")
    c.add_argument("corpus")
    c.add_argument("--sim", default=None, help="cg_host_sim (default: build-rel, then build)")
    c.add_argument("--trial", action="append", default=None)
    c.add_argument("--keep", default=None, help="keep trial runs in this directory")
    c.add_argument("--json", action="store_true")
    v = sub.add_parser("verify")
    v.add_argument("corpus")
    args = ap.parse_args()

    try:
        m = load_manifest(args.corpus)
        bad = verify(args.corpus, m)
        if args.cmd == "verify":
            for b in bad:
                print("corpus:", b)
            print("corpus %s: %s" % (m["version"], "checksums OK" if not bad else "CHECKSUM MISMATCH"))
            return 0 if not bad else 1
        if bad:
            for b in bad:
                print("corpus:", b, file=sys.stderr)
            return 1
        if args.cmd == "apply":
            rec, inj = apply(args.corpus, m, args.trial, args.out_dir)
            print("%s: %d changes -> %s" % (args.trial, len(inj["changes"]), rec))
            return 0

        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        sim = args.sim
        if sim is None:
            for cand in ("build-rel/cg_host_sim", "build/cg_host_sim"):
                if os.path.isfile(os.path.join(root, cand)):
                    sim = os.path.join(root, cand)
                    break
        if sim is None or not os.path.isfile(sim):
            raise CorpusError("cg_host_sim not found; pass --sim")
        work = args.keep or tempfile.mkdtemp(prefix="cg_corpus_")
        if args.keep and os.path.exists(os.path.join(work, "base")):
            raise CorpusError("%s already holds a corpus check; choose an empty directory" % work)
        try:
            base_run = os.path.join(work, "base")
            run_sim(sim, os.path.join(args.corpus, m["base"]["config"]),
                    os.path.join(args.corpus, m["base"]["recording"]), base_run, "base")
            bw = read_csv(os.path.join(base_run, "windows.csv"))
            be = read_csv(os.path.join(base_run, "events.csv"))
            base_counts = {}
            for w in bw:
                base_counts[w["verdict"]] = base_counts.get(w["verdict"], 0) + 1
            results = []
            if base_counts != m["base"]["expected_verdicts"]:
                results.append({"trial": "base", "result": "MISMATCH", "problems": [
                    "base verdicts %s, manifest %s" % (base_counts, m["base"]["expected_verdicts"])]})
            names = args.trial or [t["name"] for t in m["trials"]]
            for n in names:
                results.append(check_trial(args.corpus, m, find_trial(m, n), sim, work, (bw, be)))
        finally:
            if not args.keep:
                shutil.rmtree(work, ignore_errors=True)
    except CorpusError as e:
        print("corpus:", e, file=sys.stderr)
        return 2

    ok = all(r["result"] == "AS EXPECTED" for r in results)
    if args.json:
        json.dump({"corpus": m["version"], "synthetic": m["provenance"]["synthetic"], "results": results},
                  sys.stdout, indent=1)
        print()
    else:
        print("corpus %s (%s)" % (m["version"], "SYNTHETIC" if m["provenance"]["synthetic"] else "recorded"))
        for r in results:
            line = "  %-20s %s" % (r["trial"], r["result"])
            if "verdicts" in r:
                line += "  changes=%d affected=%d %s" % (r["changes"], r["affected_windows"], r["verdicts"])
            print(line)
            for p in r["problems"]:
                print("      -", p)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
