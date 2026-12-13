#!/usr/bin/env python3
"""plot_metrics.py - charts of ONE verified CHRONOGATE run, as standalone SVG files plus index.html.

    python3 tools/plot_metrics.py RUN_DIR --mode qnx|host --out DIR [--allow-incomplete]

Swiss-clock P1-12 (restores the role of the v2 plot tool on the current schema). Data comes only
from analyze_run.load_run(): every file was read once and matched the manifest's size and SHA-256.
If the run is not verified the tool writes nothing and exits 2; with --allow-incomplete every chart
carries an UNVERIFIED banner (diagnostics only, not for reported results).
No third-party packages: plain SVG, byte-for-byte reproducible for the same run.

Charts
  anomalies.svg  anomaly events over receive time, one row per event type
  windows.svg    every window: close latency (closed - created) over time, colour = status,
                 marker = close reason; windows with PARTIAL evidence outlined
  latency.svg    nearest-rank percentiles of core_ns (OK / BUSY batches), handler_ns and RTT (QNX)
  queues.svg     member queue depth and pending windows per batch over receive time
  drain.svg      log drain histogram against its budget (P0-08)
Percentiles are samples of this run, not worst-case bounds.
"""
import argparse
import html
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402

W, H = 900, 360
ML, MR, MT, MB = 70, 20, 40, 50
STATUS_COLOUR = {"OK": "#2e7d32", "SKEW_EXCEEDED": "#c62828", "SKEW_UNCERTAIN": "#ef6c00",
                 "INCOMPLETE": "#6a1b9a", "ABORTED": "#455a64"}
REASON_MARK = {"READY": "circle", "TIMEOUT": "square", "FLUSH": "diamond", "OVERFLOW": "cross",
               "RESTART": "triangle", "DISCONNECT": "cross"}


class Svg:
    def __init__(self, title, banner=None):
        self.parts = []
        self.title = title
        self.banner = banner

    def add(self, s):
        self.parts.append(s)

    def text(self, x, y, s, size=11, anchor="start", colour="#222", weight="normal"):
        self.add(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}" fill="{colour}" '
                 f'font-family="sans-serif" font-weight="{weight}">{html.escape(str(s))}</text>')

    def render(self):
        head = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}">',
                f'<rect width="{W}" height="{H}" fill="#ffffff"/>']
        title = [f'<text x="{ML}" y="22" font-size="14" font-family="sans-serif" font-weight="bold" '
                 f'fill="#111">{html.escape(self.title)}</text>']
        if self.banner:
            title.append(f'<text x="{W - MR}" y="22" font-size="13" text-anchor="end" font-family="sans-serif" '
                         f'font-weight="bold" fill="#c62828">{html.escape(self.banner)}</text>')
        return "\n".join(head + title + self.parts + ["</svg>", ""])


def scale(v, lo, hi, a, b):
    if hi <= lo:
        return (a + b) / 2.0
    return a + (v - lo) * (b - a) / (hi - lo)


def axes(svg, x_lo, x_hi, y_lo, y_hi, x_label, y_label, y_ticks=5, y_fmt=str, x_numeric=True):
    x0, x1, y0, y1 = ML, W - MR, H - MB, MT
    svg.add(f'<line x1="{x0}" y1="{y0}" x2="{x1}" y2="{y0}" stroke="#444"/>')
    svg.add(f'<line x1="{x0}" y1="{y0}" x2="{x0}" y2="{y1}" stroke="#444"/>')
    for i in range(6 if x_numeric else 0):
        v = x_lo + (x_hi - x_lo) * i / 5.0
        x = scale(v, x_lo, x_hi, x0, x1)
        svg.add(f'<line x1="{x:.1f}" y1="{y0}" x2="{x:.1f}" y2="{y0 + 4}" stroke="#444"/>')
        svg.text(x, y0 + 16, f"{v:.2f}", 10, "middle")
    for i in range(y_ticks + 1):
        v = y_lo + (y_hi - y_lo) * i / float(y_ticks)
        y = scale(v, y_lo, y_hi, y0, y1)
        svg.add(f'<line x1="{x0 - 4}" y1="{y:.1f}" x2="{x1}" y2="{y:.1f}" stroke="#eee"/>')
        svg.text(x0 - 6, y + 3, y_fmt(v), 10, "end")
    svg.text((x0 + x1) / 2, H - 12, x_label, 11, "middle")
    svg.add(f'<text x="14" y="{(y0 + y1) / 2:.1f}" font-size="11" font-family="sans-serif" fill="#222" '
            f'transform="rotate(-90 14 {(y0 + y1) / 2:.1f})" text-anchor="middle">{html.escape(y_label)}</text>')


def marker(svg, kind, x, y, colour, r=3.5, outline=False):
    stroke = ' stroke="#000" stroke-width="1.2"' if outline else ""
    if kind == "square":
        svg.add(f'<rect x="{x - r:.1f}" y="{y - r:.1f}" width="{2 * r:.1f}" height="{2 * r:.1f}" fill="{colour}"{stroke}/>')
    elif kind == "diamond":
        svg.add(f'<polygon points="{x:.1f},{y - r:.1f} {x + r:.1f},{y:.1f} {x:.1f},{y + r:.1f} {x - r:.1f},{y:.1f}" '
                f'fill="{colour}"{stroke}/>')
    elif kind == "triangle":
        svg.add(f'<polygon points="{x:.1f},{y - r:.1f} {x + r:.1f},{y + r:.1f} {x - r:.1f},{y + r:.1f}" fill="{colour}"{stroke}/>')
    elif kind == "cross":
        svg.add(f'<path d="M{x - r:.1f},{y - r:.1f}L{x + r:.1f},{y + r:.1f}M{x - r:.1f},{y + r:.1f}L{x + r:.1f},{y - r:.1f}" '
                f'stroke="{colour}" stroke-width="2"/>')
    else:
        svg.add(f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{r:.1f}" fill="{colour}"{stroke}/>')


def t0_of(run):
    stamps = [b["arrival_ns"] for b in run["batches"]] + [e["arrival_ns"] for e in run["events"]]
    return min(stamps) if stamps else 0


def chart_anomalies(run, banner):
    svg = Svg("Anomaly events over receive time", banner)
    t0 = t0_of(run)
    ev = [e for e in run["events"] if e["event_type"] not in ar.NOT_ANOMALY]
    types = sorted({e["event_type"] for e in ev})
    t_hi = max([(e["arrival_ns"] - t0) / 1e9 for e in ev] + [1.0])
    x0, x1 = ML + 150, W - MR
    svg.add(f'<line x1="{x0}" y1="{H - MB}" x2="{x1}" y2="{H - MB}" stroke="#444"/>')
    for i in range(6):
        v = t_hi * i / 5.0
        x = scale(v, 0, t_hi, x0, x1)
        svg.text(x, H - MB + 16, f"{v:.2f}", 10, "middle")
    svg.text((x0 + x1) / 2, H - 12, "receive time since the first batch (s)", 11, "middle")
    if not types:
        svg.text(W / 2, H / 2, "no anomaly events", 13, "middle")
        return svg.render()
    row_h = (H - MT - MB) / float(len(types))
    for i, t in enumerate(types):
        y = MT + row_h * (i + 0.5)
        n = sum(1 for e in ev if e["event_type"] == t)
        svg.text(x0 - 8, y + 3, f"{t} ({n})", 10, "end")
        svg.add(f'<line x1="{x0}" y1="{y:.1f}" x2="{x1}" y2="{y:.1f}" stroke="#f0f0f0"/>')
        for e in ev:
            if e["event_type"] == t:
                x = scale((e["arrival_ns"] - t0) / 1e9, 0, t_hi, x0, x1)
                svg.add(f'<line x1="{x:.1f}" y1="{y - row_h * 0.3:.1f}" x2="{x:.1f}" y2="{y + row_h * 0.3:.1f}" '
                        f'stroke="#c62828" stroke-width="1.5"/>')
    return svg.render()


def chart_windows(run, banner):
    svg = Svg("Windows: close latency over time (colour = status, marker = close reason)", banner)
    t0 = t0_of(run)
    w = run["windows"]
    pts = [((x["closed_arrival_ns"] - t0) / 1e9, (x["closed_arrival_ns"] - x["created_arrival_ns"]) / 1e6, x)
           for x in w if x["closed_arrival_ns"] >= x["created_arrival_ns"]]
    t_hi = max([p[0] for p in pts] + [1.0])
    y_hi = max([p[1] for p in pts] + [1.0]) * 1.1
    axes(svg, 0, t_hi, 0, y_hi, "receive time since the first batch (s)", "closed - created (ms)",
         y_fmt=lambda v: f"{v:.0f}")
    for t, lat, x in pts:
        marker(svg, REASON_MARK.get(x["close_reason"], "circle"), scale(t, 0, t_hi, ML, W - MR),
               scale(lat, 0, y_hi, H - MB, MT), STATUS_COLOUR.get(x["status"], "#000"), outline=x.get("evidence") == "PARTIAL")
    lx = ML + 10
    for name, colour in STATUS_COLOUR.items():
        n = sum(1 for x in w if x["status"] == name)
        if n:
            marker(svg, "circle", lx, MT + 8, colour)
            svg.text(lx + 7, MT + 11, f"{name} {n}", 10)
            lx += 112
    lx = ML + 10
    for name, kind in REASON_MARK.items():
        n = sum(1 for x in w if x["close_reason"] == name)
        if n:
            marker(svg, kind, lx, MT + 24, "#555")
            svg.text(lx + 7, MT + 27, f"{name} {n}", 10)
            lx += 112
    return svg.render()


def chart_latency(run, mode, banner):
    svg = Svg("Latency percentiles (nearest rank; samples, not worst-case bounds)", banner)
    b = run["batches"]
    series = [("core OK", [x["core_ns"] for x in b if x["status"] == 0]),
              ("core BUSY", [x["core_ns"] for x in b if x["status"] == 2])]
    if mode == "qnx":
        series.append(("handler", [x["handler_ns"] for x in b if x["status"] == 0]))
        series.append(("RTT OK", [r["round_trip_ns"] for r in run["ipc"] or [] if r["status"] == 0]))
        series.append(("RTT BUSY", [r["round_trip_ns"] for r in run["ipc"] or [] if r["status"] == 2]))
    stats = [(name, ar.pct(v)) for name, v in series]
    y_hi = max([s["max"] for _, s in stats if s] + [1]) / 1e3 * 1.1
    axes(svg, 0, 1, 0, y_hi, "", "microseconds", y_fmt=lambda v: f"{v:.0f}", x_numeric=False)
    slot = (W - ML - MR) / float(len(stats))
    for i, (name, s) in enumerate(stats):
        cx = ML + slot * (i + 0.5)
        svg.text(cx, H - MB + 30, name, 11, "middle", weight="bold")
        if not s:
            svg.text(cx, H / 2, "no samples", 10, "middle", "#888")
            continue
        for k, colour, off in (("p50", "#1565c0", -18), ("p95", "#ef6c00", -6), ("p99", "#c62828", 6), ("max", "#000", 18)):
            y = scale(s[k] / 1e3, 0, y_hi, H - MB, MT)
            svg.add(f'<rect x="{cx + off - 5:.1f}" y="{y:.1f}" width="10" height="{H - MB - y:.1f}" fill="{colour}"/>')
        svg.text(cx, MT + 12, f"n={s['n']} p99={s['p99'] / 1e3:.1f}us", 10, "middle")
    svg.text(W - MR, MT + 12, "bars: p50 p95 p99 max", 10, "end", "#555")
    return svg.render()


def chart_queues(run, banner):
    svg = Svg("Member queue depth and pending windows per batch", banner)
    t0 = t0_of(run)
    b = run["batches"]
    t_hi = max([(x["arrival_ns"] - t0) / 1e9 for x in b] + [1.0])
    cap = max([x["queue_capacity"] for x in b] + [1])
    y_hi = max([x["queue_depth"] for x in b] + [x["pending_windows"] for x in b] + [1]) * 1.2
    axes(svg, 0, t_hi, 0, y_hi, "receive time since the first batch (s)", "entries", y_fmt=lambda v: f"{v:.0f}")
    for key, colour in (("queue_depth", "#1565c0"), ("pending_windows", "#ef6c00")):
        pts = " ".join(f"{scale((x['arrival_ns'] - t0) / 1e9, 0, t_hi, ML, W - MR):.1f},"
                       f"{scale(x[key], 0, y_hi, H - MB, MT):.1f}" for x in b)
        if pts:
            svg.add(f'<polyline points="{pts}" fill="none" stroke="{colour}" stroke-width="1.2"/>')
    svg.text(ML + 10, MT + 12, f"queue_depth (capacity {cap})", 10, colour="#1565c0")
    svg.text(ML + 220, MT + 12, "pending_windows", 10, colour="#ef6c00")
    busy = [x for x in b if x["status"] == 2]
    for x in busy:
        xx = scale((x["arrival_ns"] - t0) / 1e9, 0, t_hi, ML, W - MR)
        svg.add(f'<line x1="{xx:.1f}" y1="{H - MB}" x2="{xx:.1f}" y2="{H - MB - 8}" stroke="#c62828"/>')
    svg.text(ML + 380, MT + 12, f"BUSY batches {len(busy)} (red ticks)", 10, colour="#c62828")
    return svg.render()


def chart_drain(run, mode, banner):
    s = run["server"]
    svg = Svg("Log drain durations (P0-08)" + (" - host wall clock, indicative only" if mode == "host" else ""), banner)
    names = ["le_10us", "le_100us", "le_1ms", "le_10ms", "le_100ms", "gt_100ms"]
    vals = [s.get("drain_" + n) or 0 for n in names]
    y_hi = max(vals + [1]) * 1.15
    axes(svg, 0, 1, 0, y_hi, "", "drains", y_fmt=lambda v: f"{v:.0f}", x_numeric=False)
    slot = (W - ML - MR) / float(len(names))
    for i, (n, v) in enumerate(zip(names, vals)):
        cx = ML + slot * (i + 0.5)
        y = scale(v, 0, y_hi, H - MB, MT)
        svg.add(f'<rect x="{cx - slot * 0.3:.1f}" y="{y:.1f}" width="{slot * 0.6:.1f}" height="{H - MB - y:.1f}" fill="#1565c0"/>')
        svg.text(cx, y - 4, v, 10, "middle")
        svg.text(cx, H - MB + 30, n.replace("_", " "), 11, "middle")
    svg.text(W - MR, MT + 12, f"budget {s.get('drain_budget_ns')} ns, over budget {s.get('drain_over_budget')}, "
             f"max {s.get('drain_ns_max')} ns", 10, "end", "#c62828" if s.get("drain_over_budget") else "#555")
    return svg.render()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("--out", required=True, help="output directory (created; must be empty or absent)")
    ap.add_argument("--allow-incomplete", action="store_true")
    args = ap.parse_args()
    try:
        run = ar.load_run(args.run_dir, args.mode, args.allow_incomplete)
    except ar.StrictError as exc:
        print(f"plot_metrics: REJECTED ({exc}); nothing written", file=sys.stderr)
        return 2
    except OSError as exc:
        print(f"plot_metrics: {exc}", file=sys.stderr)
        return 1
    if os.path.exists(args.out) and os.listdir(args.out):
        print(f"plot_metrics: {args.out} is not empty", file=sys.stderr)
        return 1
    os.makedirs(args.out, exist_ok=True)
    banner = "UNVERIFIED - diagnostics only" if run["problems"] else None
    charts = [("anomalies.svg", chart_anomalies(run, banner)), ("windows.svg", chart_windows(run, banner)),
              ("latency.svg", chart_latency(run, args.mode, banner)), ("queues.svg", chart_queues(run, banner)),
              ("drain.svg", chart_drain(run, args.mode, banner))]
    for name, body in charts:
        with open(os.path.join(args.out, name), "w", encoding="utf-8", newline="\n") as fh:
            fh.write(body)
    run_id = run["server"].get("run_id")
    integrity = "UNVERIFIED: " + "; ".join(run["problems"]) if run["problems"] else "VERIFIED against manifest.json"
    page = ["<!DOCTYPE html>", "<html><head><meta charset=\"utf-8\">",
            f"<title>CHRONOGATE run {html.escape(str(run_id))}</title></head>",
            "<body style=\"font-family:sans-serif;max-width:940px;margin:20px auto\">",
            f"<h1>Run {html.escape(str(run_id))} ({args.mode})</h1>",
            f"<p>Integrity: {html.escape(integrity)}. Percentiles are samples of this run, not worst-case bounds."
            + (" Host timings are wall-clock indications only." if args.mode == "host" else "") + "</p>"]
    for name, body in charts:
        page.append(body)
    page += ["</body></html>", ""]
    with open(os.path.join(args.out, "index.html"), "w", encoding="utf-8", newline="\n") as fh:
        fh.write("\n".join(page))
    print(f"plot_metrics: {len(charts)} charts in {args.out} ({'UNVERIFIED' if banner else 'verified'})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
