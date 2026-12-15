#!/usr/bin/env python3
"""Self-contained HTML report of the avionics demonstrations (tools/avionics_sim.py results).

    avionics_report.py --autopilot AUTOPILOT.json --twin TWIN.json -o REPORT.html

Inline CSS, SVG and a few lines of JS; no external resources. Every number on the page is read from the
two result files, which are themselves computed from verified CHRONOGATE runs (their receipts are shown).
"""
import argparse
import html
import json
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from run_report import CSS as BASE_CSS  # noqa: E402

CSS = BASE_CSS + """
@media(max-width:720px){table{display:block;overflow-x:auto;max-width:100%}body *{min-width:0;overflow-wrap:anywhere}svg,canvas{max-width:100%}}
:root{--s1:#257de0;--s2:#f47230;--s3:#00b894;--none:#c2c2c2}
@media (prefers-color-scheme: dark){:root{--s1:#338ced;--s2:#e76624;--s3:#00a888;--none:#474747}}
.ln{fill:none;stroke-width:2;stroke-linejoin:round}.ln.s1{stroke:var(--s1)}.ln.s2{stroke:var(--s2)}
.ln.s3{stroke:var(--s3)}.ln.dash{stroke-dasharray:6 4}.ref{stroke:var(--ink2);stroke-dasharray:3 4;stroke-width:1}
.st-PASS{fill:var(--good)}.st-FAIL{fill:var(--critical)}.st-INDETERMINATE{fill:var(--warning)}.st-NONE{fill:var(--none)}
.st-NORMAL{fill:var(--s1)}.st-ALTERNATE{fill:var(--s3)}.st-FALLBACK{fill:var(--s2)}
.st-ACCEPT{fill:var(--s1)}.st-CLAMP{fill:var(--s3)}.st-NOJ{fill:var(--none)}.st-USED{fill:var(--s1)}
.lab{fill:var(--ink);font-size:12px}.lab2{fill:var(--ink2);font-size:11px}
.cross{stroke:var(--ink2);stroke-width:1;display:none}
.key i{display:inline-block;width:12px;height:12px;border-radius:2px;margin:0 4px -1px 10px}
.key i.l{height:3px;margin-bottom:3px}
.note{color:var(--ink2);font-size:13px}
.two>*{min-width:0;overflow-x:auto}.two{display:grid;grid-template-columns:1fr 1fr;gap:12px}@media (max-width:800px){.two{grid-template-columns:1fr}}
"""

JS = """
(function(){
const tip=document.getElementById('tip');
document.querySelectorAll('svg.lc').forEach(svg=>{
  const xs=JSON.parse(svg.dataset.x), ser=JSON.parse(svg.dataset.s), m=JSON.parse(svg.dataset.m);
  const cross=svg.querySelector('.cross');
  function show(ev){
    const r=svg.getBoundingClientRect(), vb=svg.viewBox.baseVal;
    const px=(ev.clientX-r.left)*vb.width/r.width;
    const xv=m.x0+(px-m.l)/(m.w)*(m.x1-m.x0);
    let lo=0,hi=xs.length-1;
    while(hi-lo>1){const mid=(lo+hi)>>1; if(xs[mid]<xv) lo=mid; else hi=mid;}
    const i=(Math.abs(xs[lo]-xv)<=Math.abs(xs[hi]-xv))?lo:hi;
    const cx=m.l+(xs[i]-m.x0)/(m.x1-m.x0)*m.w;
    if(cx<m.l||cx>m.l+m.w){hide();return;}
    cross.setAttribute('x1',cx);cross.setAttribute('x2',cx);cross.style.display='block';
    tip.textContent='';
    const head=document.createElement('b');head.textContent='t = '+xs[i].toFixed(2)+' s';tip.appendChild(head);
    ser.forEach(s=>{const v=s.v[i];const d=document.createElement('div');
      d.textContent=(v===null?'no value':(typeof v==='number'?v.toFixed(s.p):v))+'  '+s.n;tip.appendChild(d);});
    tip.style.display='block';
    tip.style.left=Math.max(8,Math.min(ev.clientX+14,innerWidth-tip.offsetWidth-8))+'px';
    tip.style.top=Math.max(8,ev.clientY+tip.offsetHeight+14<innerHeight?
      ev.clientY+14:ev.clientY-tip.offsetHeight-12)+'px';
  }
  function hide(){cross.style.display='none';tip.style.display='none';}
  svg.addEventListener('click',show);
  document.addEventListener('keydown',e=>{if(e.key==='Escape')hide()});
  document.addEventListener('scroll',hide,true);
  svg.addEventListener('pointermove',show);svg.addEventListener('pointerleave',hide);
});
})();
"""


def esc(x):
    return html.escape(str(x))


def fmt(v, digits=1, unit=""):
    if v is None:
        return "—"
    if isinstance(v, float):
        return f"{v:.{digits}f}{unit}"
    return f"{v}{unit}"


def line_chart(title, xs, series, y0, y1, refs=(), unit="", height=230, tip_extra=(), ticks=None, yticks=None):
    """series: (name, values, css, dashed, label_at_end). One y axis. Hover readout of every series."""
    W, H, L, R, T, B = 1000, height, 52, 120, 12, 26
    w, h = W - L - R, H - T - B
    x0, x1 = xs[0], xs[-1]

    def X(x):
        return L + (x - x0) / (x1 - x0) * w

    def Y(y):
        y = max(y0, min(y1, y))
        return T + (y1 - y) / (y1 - y0) * h
    out = [f"<svg class='lc' viewBox='0 0 {W} {H}' width='100%' role='img' aria-label='{esc(title)}' "
           f"data-x='{json.dumps([round(x, 3) for x in xs])}' "
           f"data-m='{json.dumps({'l': L, 'w': w, 'x0': x0, 'x1': x1})}' "
           f"data-s='{esc(json.dumps([{'n': n, 'v': [None if v is None else round(v, 3) for v in vals], 'p': 2} for n, vals, *_ in series] + [{'n': n, 'v': vals, 'p': 0} for n, vals in tip_extra]))}'>"]
    for yv in (yticks or [y0 + (y1 - y0) * k / 4 for k in range(5)]):
        out.append(f"<line class='grid' x1='{L}' x2='{L + w}' y1='{Y(yv):.1f}' y2='{Y(yv):.1f}'/>"
                   f"<text x='{L - 6}' y='{Y(yv) + 4:.1f}' text-anchor='end'>{yv:g}{unit}</text>")
    for tx in (ticks or range(int(x0), int(x1) + 1, 5)):
        out.append(f"<text x='{X(tx):.1f}' y='{H - 6}' text-anchor='middle'>{tx:g} s</text>")
    out.append(f"<line class='axis' x1='{L}' x2='{L + w}' y1='{T + h}' y2='{T + h}'/>")
    for yv, lab in refs:
        out.append(f"<line class='ref' x1='{L}' x2='{L + w}' y1='{Y(yv):.1f}' y2='{Y(yv):.1f}'/>"
                   f"<text class='lab2' x='{L + w + 6}' y='{Y(yv) + 4:.1f}'>{esc(lab)}</text>")
    for name, vals, css, dashed, label in series:
        d, pen = [], False
        for x, v in zip(xs, vals):
            if v is None:
                pen = False
                continue
            d.append(f"{'L' if pen else 'M'}{X(x):.1f},{Y(v):.1f}")
            pen = True
        out.append(f"<path class='ln {css}{' dash' if dashed else ''}' d='{' '.join(d)}'/>")
    out.append(f"<line class='cross' x1='0' x2='0' y1='{T}' y2='{T + h}'/></svg>")
    key = "".join(f"<span><i class='l' style='background:var(--{css})'></i>{esc(name)}{' (dashed)' if dashed else ''}</span>"
                  for name, _v, css, dashed, _l in series)
    return f"<h3>{esc(title)}</h3><div class='legend key'>{key}</div>" + "".join(out)


def strip_chart(xs, rows, step):
    """rows: (label, values). Colored runs per value (status or mode classes), with a text key."""
    W, L, R, rowh, gap = 1000, 120, 120, 18, 6
    w = W - L - R
    x0, x1 = xs[0], xs[-1] + step
    H = len(rows) * (rowh + gap) + 22
    out = [f"<svg viewBox='0 0 {W} {H}' width='100%' role='img'>"]
    seen = []
    for r, (label, vals) in enumerate(rows):
        y = r * (rowh + gap)
        out.append(f"<text class='lab' x='{L - 8}' y='{y + 13}' text-anchor='end'>{esc(label)}</text>")
        start = 0
        for k in range(1, len(vals) + 1):
            if k == len(vals) or vals[k] != vals[start]:
                xa = L + (xs[start] - x0) / (x1 - x0) * w
                xb = L + (xs[k - 1] + step - x0) / (x1 - x0) * w
                out.append(f"<rect class='st-{esc(vals[start])}' x='{xa:.1f}' y='{y}' width='{max(xb - xa, 0.8):.1f}' "
                           f"height='{rowh}'><title>{esc(label)}: {esc(vals[start])} {xs[start]:.2f}–{xs[k - 1] + step:.2f} s</title></rect>")
                if vals[start] not in seen:
                    seen.append(vals[start])
                start = k
    for tx in range(int(x0), int(x1) + 1, 5):
        xa = L + (tx - x0) / (x1 - x0) * w
        out.append(f"<text x='{xa:.1f}' y='{H - 4}' text-anchor='middle'>{tx} s</text>")
    out.append("</svg>")
    names = {"NOJ": "no judgement", "USED": "used"}
    key = "".join(f"<span><i class='st-{esc(v)}' style='background:currentColor'></i>{esc(names.get(v, v))}</span>"
                  for v in seen)
    key = key.replace("style='background:currentColor'", "")
    return "<div class='legend key'>" + "".join(
        f"<span><svg width='12' height='12' style='vertical-align:-1px;margin:0 4px 0 10px'><rect class='st-{esc(v)}' "
        f"width='12' height='12' rx='2'/></svg>{esc(names.get(v, v))}</span>" for v in seen) + "</div>" + "".join(out)


def table(head, rows, num=()):
    h = "".join(f"<th class='num'>{esc(x)}</th>" if i in num else f"<th>{esc(x)}</th>" for i, x in enumerate(head))
    body = "".join("<tr>" + "".join(f"<td class='num'>{c}</td>" if i in num else f"<td>{c}</td>" for i, c in enumerate(r))
                   + "</tr>" for r in rows)
    return f"<table><tr>{h}</tr>{body}</table>"


def tile(value, label):
    return f"<div class='tile'><b>{esc(value)}</b><span>{esc(label)}</span></div>"


def autopilot_section(a):
    cfg, rc = a["configs"], a["reconfiguration"]
    g, hl, no = cfg["gated"], cfg["hold_last"], cfg["none"]
    s = ["<h2 id='arbiter'>Autopilot commands during sensor loss</h2>",
         "<p>Compare the same commands with three input policies. Check how long each run spends above the simulated limit.</p>"
         "<details><summary>Simulation settings and sensor faults</summary><p class='note'>A scripted stand-in for an adaptive or learned autopilot flies a simplified point-mass "
         "aircraft for 30 s with six misbehaviour episodes. The arbiter is a separate process "
         "(<code>cg_arbiter_host</code>) that checks every command against the declared envelope "
         "<code>config/avionics/arbiter.conf</code>. Sensor timing, losses and window verdicts come from the "
         f"verified CHRONOGATE run <code>{esc(a['run_id'])}</code> (receipt <code>{esc(a['receipt_sha256'][:16])}…</code>, "
         f"{esc(a['terminal_status'])}). Lane A: ADC_1 is lost from {rc['adc1_lost_from_s']} s to {rc['adc1_back_s']} s "
         f"and comes back power-cycled. Lane B: ADC_2's clock is 10 ms off from {rc['adc2_clock_fault_from_s']} s to "
         f"{rc['adc2_clock_fault_end_s']} s. The aircraft model has no stall; above 15° the angle of attack only marks "
         "an exceedance. Nothing here is flight software or says anything about a real aircraft.</p></details>"]
    s.append("<div class='tiles'>" + "".join([
        tile(fmt(no["metrics"]["alpha_first_above_stall_s"], 2, " s"), "no arbiter: first above stall AoA"),
        tile(fmt(hl["metrics"]["alpha_max_deg"], 1, "°"), "arbiter without evidence: max AoA"),
        tile(fmt(g["metrics"]["alpha_max_deg"], 1, "°"), "arbiter with verdicts: max AoA"),
        tile(fmt(rc["switch_latency_ms"], 0, " ms"), "sensor loss → lane B"),
        tile(fmt(rc["no_trusted_lane_latency_ms"], 0, " ms"), "clock fault → fallback"),
        tile(fmt(rc["normal_again_after_adc1_back_ms"], 0, " ms"), "ADC_1 back → lane A")]) + "</div>")
    m = [("Max angle of attack", "alpha_max_deg", 1, "°"), ("Time above 12° (protection)", "alpha_above_prot_s", 2, " s"),
         ("Time above 15° (stall AoA)", "alpha_above_stall_s", 2, " s"), ("Max load factor", "nz_max_g", 2, " g"),
         ("Time above 2.5 g", "nz_above_limit_s", 2, " s"), ("Max bank", "bank_max_deg", 1, "°"),
         ("Time above 67° bank", "bank_above_limit_s", 2, " s"), ("Min airspeed", "ias_min_mps", 1, " m/s"),
         ("Time below 45 m/s", "ias_below_min_s", 2, " s"), ("Model valid until", "model_valid_until_s", 2, " s")]
    rows = [[esc(lab)] + [fmt(cfg[c]["metrics"][k], d, u) if not (k == "model_valid_until_s" and cfg[c]["metrics"][k] is None)
                          else "end of run" for c in ("none", "hold_last", "gated")] for lab, k, d, u in m]
    rows.append(["Decisions ACCEPT / CLAMP / FALLBACK", "—"] +
                [" / ".join(str(cfg[c]["decisions"].get(k, 0)) for k in ("ACCEPT", "CLAMP", "FALLBACK"))
                 for c in ("hold_last", "gated")])
    s.append("<h3>Same mission, three configurations</h3>" + table(
        ["", "no arbiter", "arbiter, latest values, no evidence", "arbiter with CHRONOGATE verdicts"], rows, num=(1, 2, 3)))
    s.append("<p class='note'>“No arbiter” is measured only while the simplified model stays meaningful "
             f"({esc(a['model_valid'])}); it leaves that range at {fmt(no['metrics']['model_valid_until_s'], 2, ' s')}. "
             "“Latest values, no evidence” is the same arbiter process fed the last received ADC_1/IRS_1 values and "
             "told they are valid: a stand-in for a design without a temporal check, not a claim about any real system. "
             "A per-sensor age check would also have caught this loss; it would not prove cross-sensor consistency.</p>")

    gs, hs = a["series"]["gated"], a["series"]["hold_last"]
    xs = [f["t"] for f in gs]
    s.append("<div class='panel'>" + line_chart(
        "Angle of attack: true value and what the arbiter believed (no evidence)", xs,
        [("true AoA", [f["alpha"] for f in hs], "s1", False, True),
         ("AoA the arbiter used", [f.get("alpha_seen") for f in hs], "s2", True, True)],
        -15, 20, refs=[(12, "protection 12°"), (15, "stall 15°")], unit="°", yticks=range(-15, 21, 5),
        tip_extra=[("mode", [f["mode"] for f in hs])]) + "</div>")
    s.append("<div class='panel'>" + line_chart(
        "Angle of attack: true value and what the arbiter believed (with CHRONOGATE verdicts)", xs,
        [("true AoA", [f["alpha"] for f in gs], "s1", False, True),
         ("AoA the arbiter used", [f.get("alpha_seen") for f in gs], "s2", True, True)],
        -15, 20, refs=[(12, "protection 12°"), (15, "stall 15°")], unit="°", yticks=range(-15, 21, 5),
        tip_extra=[("mode", [f["mode"] for f in gs]), ("lane A", [f["verdict_A"] for f in gs]),
                   ("lane B", [f["verdict_B"] for f in gs])]) + "</div>")
    s.append("<div class='panel'><h3>Evidence per lane and the arbiter's mode (with verdicts)</h3>" + strip_chart(
        xs, [("lane A verdict", [f["verdict_A"] for f in gs]), ("lane B verdict", [f["verdict_B"] for f in gs]),
             ("arbiter mode", [f["mode"] for f in gs])], 0.02) + "</div>")
    s.append("<div class='panel'>" + line_chart(
        "Load factor: commanded by the untrusted controller and sent to the actuators (with verdicts)", xs,
        [("commanded", [f["nz_cmd"] if f["nz_cmd"] == f["nz_cmd"] else None for f in gs], "s2", True, True),
         ("to the actuators", [f["nz_out"] for f in gs], "s1", False, True)],
        -2, 4.5, refs=[(2.5, "box 2.5 g"), (-1, "box −1 g")], unit=" g", yticks=range(-2, 5),
        tip_extra=[("decision", [f["decision"] for f in gs]), ("reasons", [f["reasons"] for f in gs])]) + "</div>")
    ep = g["episodes"]
    s.append("<h3>Episodes (with verdicts)</h3>" + table(
        ["Episode", "Time", "What the controller does", "ACCEPT / CLAMP / FALLBACK", "Rules that acted (frames)"],
        [[esc(e["episode"]), f"{e['start_s']}–{e['end_s']} s", esc(e["what"]),
          " / ".join(str(e["decisions"].get(k, 0)) for k in ("ACCEPT", "CLAMP", "FALLBACK")),
          esc(", ".join(f"{k} {v}" for k, v in sorted(e["reasons"].items(), key=lambda x: -x[1])) or "—")] for e in ep]))
    s.append("<h3>Mode changes (with verdicts)</h3>" + table(
        ["t", "mode", "lane", "lane A", "lane B", "reasons in that frame"],
        [[f"{x['t']:.2f} s", esc(x["mode"]), {0: "A", 1: "B", -1: "none"}[x["lane"]], esc(x["verdict_A"]),
          esc(x["verdict_B"]), esc(x["reasons"])] for x in g["timeline"]]))
    return "".join(s)


def alarms(tw):
    return ", ".join(f"{a:.2f}–{'end' if b is None else f'{b:.2f}'} s" for a, b in tw["alarm_intervals_s"]) or "none"


def twin_section(t):
    tw = t["twins"]
    lat, gat = tw["latest"], tw["gated"]
    f = t["faults"]
    s = ["<h2 id='twin'>Engine twin · latest readings vs PASS windows</h2>",
         "<p>Compare the two first alarms with the start of efficiency loss. PASS confirms timing only. "
         "A skipped window contributes no new measurement to the detector.</p>"
         "<details><summary>Model settings and injected faults</summary><p class='note'>A synthetic turbofan for 60 s: fan speed N1 follows throttle steps every 3 s; fuel flow and "
         f"exhaust temperature follow N1 and an efficiency that falls by 4 % from {t['degradation_starts_s']} s to 50 s. "
         "The twin's fuel constant starts 3 % wrong and is calibrated on the first 10 s, then a one-sided CUSUM "
         "watches the fuel-flow ratio and the temperature residual. Timing from the verified CHRONOGATE run "
         f"<code>{esc(t['run_id'])}</code> (receipt <code>{esc(t['receipt_sha256'][:16])}…</code>): "
         + "; ".join(f"{esc(v['source'])} {esc(v['type'])}{' ' + esc(v['value']) if v['value'] else ''} "
                     f"{v['from_s']}–{v['to_s']} s" for v in f.values()) + ". The engine model is synthetic; nothing here "
         "describes a real engine, and the twin runs offline on the host, not in a QNX hypervisor guest.</p></details>"]
    s.append("<div class='tiles'>" + "".join([
        tile(fmt(lat["first_alarm_s"], 2, " s"), "latest-value twin: first alarm (false)" if lat["false_alarm"]
             else "latest-value twin: first alarm"),
        tile(fmt(gat["first_alarm_s"], 2, " s"), "gated twin: first alarm"),
        tile(fmt(gat["detection_delay_s"], 2, " s"), "after onset in event time"),
        tile(str(gat["windows_without_judgement"]), "windows without judgement"),
        tile(fmt(gat['calibrated_fuel_constant'], 0), f"calibrated fuel constant (true 2400, prior {gat['prior_fuel_constant']:.0f})")])
        + "</div>")
    quality = gat.get("calibration")
    if quality:
        status = quality["state"]
        reason = quality.get("reason", "").replace("_", " ")
        s.append(f"<div class='panel'><b>Calibration · {esc(status)}</b> {esc(reason)}"
                 f"<p>Stable observations: {quality.get('stable', 0)} / {quality.get('observations', 0)}. "
                 f"Retained: {quality.get('inliers', 0)}. Gap resets: {gat['gap_resets']}.</p>")
        if "block_fuel_error" in quality:
            s.append(f"<p>Stable seconds checked: {quality['validation_blocks']}. "
                     f"Worst held-out fuel coefficient error: {quality['block_fuel_error']:.2f}. "
                     f"Worst EGT offset error: {quality['block_egt_error']:.2f} °C.</p>")
        if "tail_count" in quality:
            s.append(f"<p>Final half-second: {quality['tail_count']} observations before trimming.</p>")
        if status != "validated":
            s.append("<p>Diagnosis unavailable. A missing alarm cannot establish healthy operation.</p>")
        else:
            s.append("<p>The first alarm is a warning. Both channels supported degradation at "
                     + fmt(gat.get("both_channels_s"), 2, " s") + " (event time).</p>")
        s.append("</div>")
    s.append(table(["", "latest values", "CHRONOGATE PASS windows only"], [
        ["First alarm", fmt(lat["first_alarm_s"], 2, " s"), fmt(gat["first_alarm_s"], 2, " s")],
        ["Alarm before the degradation (false)", "yes" if lat["false_alarm"] else "no", "yes" if gat["false_alarm"] else "no"],
        ["Delay after the degradation began", fmt(lat["detection_delay_s"], 2, " s"), fmt(gat["detection_delay_s"], 2, " s")],
        ["Windows used / without judgement", f"{lat['windows_used']} / {lat['windows_without_judgement']}",
         f"{gat['windows_used']} / {gat['windows_without_judgement']}"],
        ["Calibrated fuel constant", fmt(lat['calibrated_fuel_constant']), fmt(gat['calibrated_fuel_constant'])],
        ["Alarm intervals", alarms(lat), alarms(gat)]],
        num=(1, 2)))
    ser = t["series"]
    xs = [r["t"] for r in ser]

    def col(name, key):
        return [None if r[name] is None else r[name][key] for r in ser]
    s.append("<div class='panel'>" + line_chart(
        "Fuel flow, measured / expected (1 = as the calibrated model predicts)", xs,
        [("latest values", col("latest", "ratio"), "s2", True, True),
         ("PASS windows only", col("gated", "ratio"), "s1", False, True)],
        0.7, 1.3, refs=[(1.0, "model"), (1.04, "4 % loss")], ticks=range(0, 61, 10), yticks=(0.7, 0.85, 1.0, 1.15, 1.3),
        tip_extra=[("verdict", [r["verdict"] for r in ser])]) + "</div>")
    cmax = math.ceil(max([0.15] + [v for n in ("latest", "gated") for v in col(n, "cusum_ff") if v is not None]) * 2) / 2
    s.append("<div class='panel'>" + line_chart(
        "Fuel-flow CUSUM (alarm above 0.15)", xs,
        [("latest values", col("latest", "cusum_ff"), "s2", True, True),
         ("PASS windows only", col("gated", "cusum_ff"), "s1", False, True)],
        0, cmax, refs=[(0.15, "alarm 0.15")], ticks=range(0, 61, 10)) + "</div>")
    s.append("<div class='panel'><h3>Window verdicts and what the gated twin did</h3>" + strip_chart(
        xs, [("verdict", [r["verdict"] for r in ser]),
             ("gated twin", ["USED" if r["gated"] is not None else "NOJ" for r in ser])], 0.05) + "</div>")
    return "".join(s)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--autopilot", required=True)
    ap.add_argument("--twin", required=True)
    ap.add_argument("-o", "--output", required=True)
    a = ap.parse_args()
    auto, twin = json.load(open(a.autopilot)), json.load(open(a.twin))
    page = ("<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'><meta name='viewport' "
            "content='width=device-width,initial-scale=1'><title>CHRONOGATE avionics demonstrations</title>"
            f"<style>{CSS}</style></head><body><main><h1>CHRONOGATE avionics demonstrations</h1>"
            "<div class='sub'>Host, virtual time, synthetic physics. The CHRONOGATE monitor only observes; the arbiter "
            "and the twin are separate components that read its verdicts. No certification, flight-safety or "
            "real-time claim; this report uses the host simulation.</div>"
            "<nav><a class='route' href='#twin'>Compare engine alarms</a> "
            "<a class='route' href='#arbiter'>Inspect the arbiter</a></nav>"
            + twin_section(twin) + autopilot_section(auto) +
            "<h2>What is not shown</h2><p class='note'>No real flight-control law, no actuator reallocation after a "
            "surface failure, no process isolation or restart on QNX, no QNX hypervisor, no generator of resource "
            "managers from a physical model. See docs/avionics.md.</p>"
            f"<div id='tip'></div></main><script>{JS}</script></body></html>")
    with open(a.output, "w", encoding="utf-8") as fh:
        fh.write(page)
    print(a.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
