#!/usr/bin/env python3
"""Window card: why one alignment window got its verdict, with every number read from a verified run.

    window_card.py RUN_DIR --mode host|qnx [--window [SESSION:]GROUP:ID] [--verdict PASS|FAIL|INDETERMINATE]
                   [--json FILE]

The run is read through analyze_run.load_run (sizes and SHA-256 checked against the manifest, both
validator rule sets applied), so a card is only produced for evidence that verified. For each window:
the reference and every selected sample (source, generation, sequence, capture time, uncertainty and
the interval [capture - u, capture + u] in which the true capture lies), the group's max_skew and
tolerances from the sealed config.conf, the nominal skew, the proven lower bound L and the exact upper
bound U with the pair of samples that attains each, the evidence flags and losses, members that were
not selected and why, and the decision rule that gives the verdict:
    PASS           U <= max_skew with complete evidence: the window is within the limit whatever the
                   true times inside the intervals are;
    FAIL           L > max_skew with complete evidence: the limit is exceeded whatever the true times are;
    INDETERMINATE  otherwise: L <= max_skew < U (the intervals allow both), a member missing, a loss
                   that could have changed the selection, or an aborted window.
Selected samples come from the run's WINDOW_MEMBER events (V3.3); the validators re-measure the skew
and both bounds from them, so the card shows numbers the run itself proves."""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402

FLAG_TEXT = {
    ar.EVF_LOSS: ("LOSS", "a sample the rule could have selected was lost (retention, eviction or overflow)"),
    ar.EVF_CONTRACT: ("CONTRACT", "the reference broke its lateness contract; a contract-excluded sample near it "
                                  "was given up"),
    ar.EVF_MERGED: ("MERGED", "decided on a widened loss-ledger interval (conservative)"),
    ar.EVF_EARLY_CLOSE: ("EARLY_CLOSE", "closed by OVERFLOW / DISCONNECT before a member's watermark passed"),
}
MEMBER_DETAIL = {
    "MISSING_SAMPLE": "no sample of this member was available",
    "NO_MATCH_IN_WINDOW": "the nearest sample was outside the tolerance",
    "WINDOW_TIMEOUT": "the member was not ready when the window timeout ran out",
    "MEMBER_NOT_READY": "the window was closed early (FLUSH / OVERFLOW / DISCONNECT) before the member was ready",
}


def ms(ns):
    return None if ns is None else round(ns / 1e6, 6)


def fmt_ms(ns):
    return "-" if ns is None else f"{ns / 1e6:.3f} ms"


def window_events(events):
    out = {}
    for e in events:
        if e["window_id"] is not None:
            out.setdefault((e["session_id"], e["group_id"], e["window_id"]), []).append(e)
    return out


def card(w, evs, sources, groups):
    g = groups[w["group_id"]]
    limit = g["_max_skew_ns"]
    tol = dict(zip(g["_members"], g.get("_tolerances", [None] * len(g["_members"]))))
    name = lambda sid: sources.get(sid, {}).get("name", f"source {sid}")  # noqa: E731
    sel = [e for e in evs if e["event_type"] == "WINDOW_MEMBER"]
    samples = []
    for i, e in enumerate(sel):
        u = e["uncertainty_ns"]
        samples.append({"role": "reference" if i == 0 else "member", "source_id": e["source_id"],
                        "source": name(e["source_id"]), "boot_id": e["boot_id"], "sequence": e["sequence"],
                        "capture_ns": e["capture_ns"], "uncertainty_ns": u,
                        "interval_ns": [max(e["capture_ns"] - u, 0), e["capture_ns"] + u],
                        "distance_to_reference_ns": e["value"],
                        "tolerance_ns": None if i == 0 else tol.get(e["source_id"])})
    not_selected = []
    for e in evs:
        if e["event_type"] in MEMBER_DETAIL:
            item = {"source_id": e["source_id"], "source": name(e["source_id"]), "event": e["event_type"],
                    "why": MEMBER_DETAIL[e["event_type"]], "tolerance_ns": tol.get(e["source_id"])}
            if e["event_type"] == "NO_MATCH_IN_WINDOW":
                item.update(nearest_sequence=e["sequence"], nearest_capture_ns=e["capture_ns"], distance_ns=e["value"])
            elif e["event_type"] in ("WINDOW_TIMEOUT", "MEMBER_NOT_READY"):
                item["waited_ns"] = e["value"]
            not_selected.append(item)
    flags = w["evidence_flags"] or 0
    c = {"session_id": w["session_id"], "group_id": w["group_id"], "window_id": w["window_id"],
         "reference": {"source_id": w["ref_source"], "source": name(w["ref_source"]), "sequence": w["ref_sequence"],
                       "boot_id": w["ref_boot_id"], "ref_ns": w["ref_ns"]},
         "opened_arrival_ns": w["created_arrival_ns"], "closed_arrival_ns": w["closed_arrival_ns"],
         "close_reason": w["close_reason"], "status": w["status"], "evidence": w["evidence"], "verdict": w["verdict"],
         "max_skew_ns": limit, "members": w["members"], "matched": w["matched"],
         "skew_ns": w["skew_ns"], "lower_ns": w["skew_lower_ns"], "upper_ns": w["skew_upper_ns"],
         "samples": samples, "not_selected": not_selected,
         "evidence_flags": [{"flag": FLAG_TEXT[b][0], "meaning": FLAG_TEXT[b][1]} for b in sorted(FLAG_TEXT) if flags & b]}
    if w["skew_ns"] is not None and len(samples) >= 2:
        lo = max(samples, key=lambda s: s["interval_ns"][0])
        hi = min(samples, key=lambda s: s["interval_ns"][1])
        best = None
        for a in samples:
            for b in samples:
                if a is not b and (best is None or a["interval_ns"][1] - b["interval_ns"][0] > best[0]):
                    best = (a["interval_ns"][1] - b["interval_ns"][0], a, b)
        c["lower_pair"] = [f"{lo['source']}#{lo['sequence']}", f"{hi['source']}#{hi['sequence']}"]
        c["upper_pair"] = [f"{best[1]['source']}#{best[1]['sequence']}", f"{best[2]['source']}#{best[2]['sequence']}"]
    c["reason"] = reason(c)
    return c


def reason(c):
    m, L, U = c["max_skew_ns"], c["lower_ns"], c["upper_ns"]
    if c["status"] == "ABORTED":
        return "Aborted: a source of the group restarted (new generation) while the window was open; no decision."
    if c["status"] == "INCOMPLETE":
        miss = ", ".join(f"{x['source']} ({x['event']})" for x in c["not_selected"]) or "a member"
        return (f"Incomplete: {c['matched']} of {c['members']} members selected; missing {miss}. "
                "The skew is undefined, so the max_skew contract cannot be decided (completeness is its own contract).")
    head = (f"Skew {fmt_ms(c['skew_ns'])} nominal; the true skew lies in [L, U] = [{fmt_ms(L)}, {fmt_ms(U)}] "
            f"against max_skew {fmt_ms(m)}. ")
    if U <= m:
        core = f"U = {fmt_ms(U)} <= {fmt_ms(m)}: within the limit whatever the true capture times are."
    elif L > m:
        core = f"L = {fmt_ms(L)} > {fmt_ms(m)}: the limit is exceeded whatever the true capture times are."
    else:
        core = (f"L = {fmt_ms(L)} <= {fmt_ms(m)} < U = {fmt_ms(U)}: the intervals allow both outcomes, "
                "so the run cannot decide.")
    tail = ""
    if c["evidence"] != "COMPLETE":
        tail = (" Evidence is PARTIAL (" + ", ".join(f["flag"] for f in c["evidence_flags"]) +
                "): a lost sample could have changed the selection, so the verdict is INDETERMINATE.")
    return head + core + tail


def build(run, verdict=None, window=None):
    sources, _, _, groups = run["config"]
    by_window = window_events(run["events"])
    cards = []
    for w in run["windows"]:
        key = (w["session_id"], w["group_id"], w["window_id"])
        if window is not None and key[3 - len(window):] != window:
            continue
        if verdict is not None and w["verdict"] != verdict:
            continue
        cards.append(card(w, by_window.get(key, []), sources, groups))
    return cards


def render_text(c):
    lines = [f"Window {c['group_id']}:{c['window_id']} (session {c['session_id']})  {c['verdict']}  "
             f"[{c['status']}, evidence {c['evidence']}, closed {c['close_reason']}]",
             f"  reference {c['reference']['source']} #{c['reference']['sequence']} "
             f"(generation {c['reference']['boot_id']}) at {c['reference']['ref_ns']} ns",
             f"  max_skew {fmt_ms(c['max_skew_ns'])}; selected {c['matched']} of {c['members']} members"]
    for s in c["samples"]:
        lines.append(f"    {s['role']:9} {s['source']:>8} #{s['sequence']:<6} gen {s['boot_id']}  capture {s['capture_ns']} ns "
                     f"± {s['uncertainty_ns']} ns -> [{s['interval_ns'][0]}, {s['interval_ns'][1]}]"
                     + (f"  |Δref| {fmt_ms(s['distance_to_reference_ns'])} (tolerance {fmt_ms(s['tolerance_ns'])})"
                        if s["role"] == "member" else ""))
    for x in c["not_selected"]:
        extra = ""
        if "distance_ns" in x:
            extra = f"; nearest #{x['nearest_sequence']} at {fmt_ms(x['distance_ns'])} > tolerance {fmt_ms(x['tolerance_ns'])}"
        lines.append(f"    missing   {x['source']:>8}  {x['event']}: {x['why']}{extra}")
    if c["skew_ns"] is not None:
        lines.append(f"  skew {fmt_ms(c['skew_ns'])}; L {fmt_ms(c['lower_ns'])} ({' vs '.join(c.get('lower_pair', []))}); "
                     f"U {fmt_ms(c['upper_ns'])} ({' vs '.join(c.get('upper_pair', []))})")
    for f in c["evidence_flags"]:
        lines.append(f"  flag {f['flag']}: {f['meaning']}")
    lines.append("  decision: " + c["reason"])
    return "\n".join(lines)


def parse_window(text):
    parts = tuple(int(x) for x in text.split(":"))
    if not 2 <= len(parts) <= 3:
        raise argparse.ArgumentTypeError("use GROUP:ID or SESSION:GROUP:ID")
    return parts


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--window", type=parse_window)
    ap.add_argument("--verdict", choices=("PASS", "FAIL", "INDETERMINATE"))
    ap.add_argument("--json")
    a = ap.parse_args()
    try:
        run = ar.load_run(a.run_dir, a.mode)
    except ar.StrictError as exc:
        print(f"window_card: REJECTED: {exc}", file=sys.stderr)
        return 2
    if run["legacy_schema"]:
        print("window_card: legacy /2 run: the selection was not recorded; regenerate with tools/rerun_legacy.py",
              file=sys.stderr)
        return 2
    cards = build(run, a.verdict, a.window)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"schema": "chronogate.window_cards/1", "receipt_sha256": run["receipt"]["sha256"],
                       "cards": cards}, f, indent=1)
    for c in cards:
        print(render_text(c))
        print()
    if not cards:
        print("window_card: no window matches", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
