#!/usr/bin/env python3
"""Self-contained HTML report (and optional JUnit XML) for one verified run.

    run_report.py RUN_DIR --mode host|qnx -o REPORT.html [--receipt RECEIPT.json] [--provenance PROV.json]
                  [--junit JUNIT.xml] [--early-warning EW.json]

The run is read once through analyze_run.load_run: sizes and SHA-256 against the manifest and both
validators' rules. A run that does not verify gets no report (exit 2). The page has no external
resources (inline CSS, SVG and a few lines of JS), so it can be archived or mailed as one file.
Shown: what produced the run (provenance written by scripts/reproduce.sh, if given: git revision,
build, command), what went in (config and scenario digests), the receipt (computed here; if
--receipt names a published receipt, it must be byte-for-byte the same, else exit 2), window
verdicts per group as skew bounds against max_skew, a card for every FAIL and INDETERMINATE window
(tools/window_card.py), the anomaly counts, and optional early warnings from the Intelligence report.
JUnit: one test case per window; FAIL is a failure, INDETERMINATE is skipped with the card's reason
(the run cannot decide), PASS passes."""
import argparse
import html
import json
import os
import sys
from collections import Counter
from xml.sax.saxutils import quoteattr, escape

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_run as ar  # noqa: E402
import window_card  # noqa: E402

VERDICT_STYLE = {"PASS": ("good", "✓"), "FAIL": ("critical", "✕"), "INDETERMINATE": ("warning", "?")}
CSS = """
body{margin:0;background:var(--page);color:var(--ink);font:14px/1.45 system-ui,-apple-system,Segoe UI,sans-serif}
#review{display:flex;gap:12px;align-items:center;flex-wrap:wrap;margin:12px 0}
#review input,#review select,#review button,.route{padding:9px 12px;border:1px solid var(--axis);border-radius:7px;background:var(--surface);color:var(--ink);font:inherit;max-width:100%;box-sizing:border-box}
#review button{cursor:pointer}.route{display:inline-block;margin:4px 6px 4px 0;font-weight:600}
:focus-visible{outline:3px solid #3684c5;outline-offset:2px}
main{max-width:1100px;margin:0 auto;padding:24px}
h1{font-size:22px;margin:0 0 4px}h2{font-size:17px;margin:28px 0 8px}h3{font-size:15px;margin:16px 0 6px}
.sub{color:var(--ink2)}
.panel{background:var(--surface);border:1px solid var(--grid);border-radius:8px;padding:14px 16px;margin:10px 0}
.tiles{display:flex;flex-wrap:wrap;gap:10px}.tile{background:var(--surface);border:1px solid var(--grid);
border-radius:8px;padding:10px 14px;min-width:120px}.tile b{display:block;font-size:24px}
.tile span{color:var(--ink2)}
table{border-collapse:collapse;width:100%}th,td{text-align:left;padding:4px 8px;border-bottom:1px solid var(--grid);
vertical-align:top}th{color:var(--ink2);font-weight:600}td.num,th.num{text-align:right;font-variant-numeric:tabular-nums}
code,.mono{font-family:ui-monospace,SFMono-Regular,Menlo,monospace;font-size:12.5px;word-break:break-all}
.badge{display:inline-block;border-radius:4px;padding:0 6px;font-weight:600;font-size:12px;color:var(--ink);
background:var(--surface);border:1.5px solid}.badge i{font-style:normal;margin-right:3px}
.badge.good{border-color:var(--good)}.badge.good i{color:var(--good)}.badge.critical{border-color:var(--critical)}
.badge.critical i{color:var(--critical)}.badge.warning{border-color:var(--warning)}.badge.warning i{color:#b07d00}
details>summary{cursor:pointer;color:var(--ink2)}
.card pre{white-space:pre-wrap;margin:6px 0 0}
svg text{fill:var(--ink2);font-size:11px}.grid{stroke:var(--grid)}.axis{stroke:var(--axis)}
.limit{stroke:var(--ink);stroke-dasharray:5 4}.m-good{fill:var(--good);stroke:var(--good)}
.m-critical{fill:var(--critical);stroke:var(--critical)}.m-warning{fill:var(--warning);stroke:var(--warning)}
.mark{stroke-width:2}.hit{fill:transparent;stroke:none;cursor:default}
a{color:inherit;text-underline-offset:3px}.panel{overflow-x:auto}.panel svg[viewBox]{min-width:640px}
main{overflow-wrap:anywhere}.tile{min-width:0;flex:1 1 150px}
@media(max-width:600px){main{padding:14px}.panel{padding:10px}.tile{flex-basis:125px;padding:8px}}
#tip{box-sizing:border-box;overflow-wrap:anywhere;max-height:85vh;overflow:hidden;position:fixed;pointer-events:none;background:var(--surface);color:var(--ink);border:1px solid var(--axis);
border-radius:6px;padding:6px 8px;font-size:12px;display:none;max-width:min(420px,calc(100vw - 16px));white-space:pre-wrap;z-index:9}
.legend span{margin-right:14px;color:var(--ink2)}
.warn{border-left:4px solid var(--warning)}.bad{border-left:4px solid var(--critical)}

:root{color-scheme:light dark;--surface:#fff;--page:#f1f6fb;--ink:#122338;--ink2:#4a607a;--axis:#b5c7d9;
--grid:#dae5ef;--good:#09735f;--warning:#98580b;--critical:#bc2f44;--accent:#1461a3;--bar:#112237}
@media(prefers-color-scheme:dark){:root{--surface:#0f1b2a;--page:#080f19;--ink:#edf4fc;--ink2:#a6b9cd;
--grid:#26384c;--axis:#425975;--good:#52e3c5;--critical:#ff8990;--warning:#ffbf68;--accent:#81c4ff;--bar:#101f32}}
body{font:15px/1.5 "Segoe UI",system-ui,sans-serif}
main{max-width:1180px;padding:24px 4% 42px}
main>h1:first-child{margin:0 0 18px;display:flex;align-items:center;gap:12px;flex-wrap:wrap;
background:var(--bar);color:#ecf4ff;border-radius:14px;padding:18px 24px;letter-spacing:.02em;font-size:21px}
main>h1:first-child:before{content:"";box-sizing:border-box;height:25px;width:25px;
border:3px solid #52e3c5;border-right-color:transparent;border-radius:50%;flex:none}
main>h1 code{color:#69ead5;font-size:18px;overflow-wrap:anywhere}
h2{font-size:20px;line-height:1.3;letter-spacing:-.015em;margin-top:26px;scroll-margin-top:16px}
h3{font-size:16px}p{margin:6px 0 12px}
.panel,.tile,#review,.source{border-radius:13px;box-shadow:0 3px 12px #04112605}
.panel{padding:16px 20px}
.tile{padding:14px 20px}
.tile b{font-size:29px;letter-spacing:-.025em;font-variant-numeric:tabular-nums}
.tile:has(.badge.good) b,.badge.good{color:var(--good)}
.tile:has(.badge.warning) b,.badge.warning,.badge.warning i{color:var(--warning)}
.tile:has(.badge.critical) b,.badge.critical{color:var(--critical)}
.badge{background:color-mix(in srgb,currentColor 7%,transparent);border:1px solid currentColor;
padding:2px 7px;font-size:12px;font-family:Consolas,monospace;letter-spacing:.025em;border-radius:6px}
.route{text-decoration:none;color:var(--accent);border:1px solid var(--grid);padding:9px 15px}
.route.primary{background:#52e3c5;color:#082128;border-color:#52e3c5}
.route:hover,#review button:hover,.pager button:hover{outline:1px solid var(--accent)}
.source{margin-top:18px;border:1px solid var(--grid);background:var(--surface);padding:12px 18px}
.source .panel{padding:0;border:0;box-shadow:none}
.source summary{font-weight:600;color:var(--accent)}
#review{padding:14px 16px;background:var(--surface);border:1px solid var(--grid)}
#review select,#review input,#review button,.pager button{font-size:14px;padding:8px 12px;background:var(--page)}
#review label{display:flex;align-items:center;flex-wrap:wrap;gap:8px}
#matches{color:var(--ink2);font-size:14px}
.pager{display:flex;align-items:center;gap:12px;margin:12px 0 14px;flex-wrap:wrap}
.pager[hidden]{display:none}
.pager button{cursor:pointer;border-radius:8px;border:1px solid var(--axis);color:var(--accent);font-weight:600;background:var(--surface)}
.pager button:disabled{opacity:.45;cursor:default}
.pager span{font-size:14px;color:var(--ink2)}
.card b{margin-left:10px}.card .sub{margin-left:6px;font-size:14px}
.card p{margin:10px 0}.card pre{padding:14px;border-radius:9px;background:var(--page)}
.legend{display:flex;align-items:baseline;gap:6px 14px;flex-wrap:wrap;font-size:14px}
.legend>span{margin:0}
.legend .badge{margin:0 2px}
details>summary{color:var(--accent)}
th,td{padding:8px 12px}th{font-weight:600}tr:last-child td,tr:last-child th{border-bottom:0}
tr:hover{background:color-mix(in srgb,var(--accent) 4%,transparent)}
code,.mono{font-family:Consolas,monospace;font-size:13px}
svg text{font-size:12px}
#tip{padding:10px 14px;border-radius:10px;box-shadow:0 10px 25px #0002;font-size:14px}
@media(max-width:620px){main{padding:12px}main>h1:first-child{padding:16px 13px;gap:8px;font-size:17px}
main>h1 code{font-size:15px}.panel{padding:12px}.tile{flex:1 1 32%;padding:11px}.tile b{font-size:24px}
.badge{padding:2px 4px;font-size:11px}.card .sub{display:block;margin:6px 0}.route{font-size:14px;padding:7px 9px}
h2{font-size:18px}.source{padding:10px 12px}th,td{padding:7px 8px}}
@media print{.pager,#review,.route{display:none}main{padding:0}.panel,.tile{break-inside:avoid;box-shadow:none}
main>h1:first-child,main>h1 code{background:white;color:#111}}
"""
JS = """
const tableAnchor=document.getElementById('all');
function revealTable(){
 if(location.hash==='#all'&&tableAnchor)tableAnchor.nextElementSibling.open=true;
}
window.addEventListener('hashchange',revealTable);
const tableLink=document.querySelector("a[href='#all']");
if(tableLink)tableLink.addEventListener('click',()=>tableAnchor.nextElementSibling.open=true);
revealTable();
const filters=document.getElementById('review');
if(filters){
 const items=Array.from(document.querySelectorAll('[data-review]'));
 const pager=document.createElement('div');
 pager.className='pager';
 const back=document.createElement('button'),more=document.createElement('button'),label=document.createElement('span');
 back.textContent='← Previous';more.textContent='Next →';label.setAttribute('aria-live','polite');
 pager.append(back,label,more);filters.after(pager);
 let first=0,selected=[];
 const size=10;
 const paint=(print=false)=>{
   const end=Math.min(first+size,selected.length);
   selected.forEach((card,i)=>{card.hidden=!print&&(i<first||i>=end)});
   back.disabled=first===0;more.disabled=end===selected.length;
   label.textContent=(first+1)+'–'+end+' of '+selected.length;
   pager.hidden=selected.length<=size;
 };
 back.onclick=()=>{first=Math.max(0,first-size);paint()};
 more.onclick=()=>{if(first+size<selected.length)first+=size;paint()};
 window.addEventListener('beforeprint',()=>paint(true));
 window.addEventListener('afterprint',()=>paint());
 const apply=()=>{
  const query=filters.elements.namedItem('windowKey').value.trim();
  const kind=filters.elements.namedItem('kind').value;
  let n=0;first=0;selected=[];
  for(const item of items){
   const id=item.dataset.window;
   item.hidden=!!((kind && item.dataset.review!==kind) ||
     (query && id!==query && id.split(':')[1]!==query));
   if(!item.hidden){n++;selected.push(item)}
  }
  paint();
  document.getElementById('matches').textContent=n ? n+' of '+items.length+' exceptions' : 'No matching exceptions. Clear filters or check the full table.';
 };
 filters.addEventListener('input',apply);
 filters.addEventListener('submit',e=>{e.preventDefault();apply()});
 filters.addEventListener('reset',()=>setTimeout(apply,0));
 apply();
}
const tip=document.getElementById('tip');
function hideTip(){tip.style.display='none'}
function showTip(e){
 const el=e.target.closest('[data-tip]');
 if(!el){hideTip();return}
 tip.textContent=el.dataset.tip;
 tip.style.display='block';
 tip.style.left=Math.max(8,Math.min(e.clientX+14,innerWidth-tip.offsetWidth-8))+'px';
 const y=e.clientY+14+tip.offsetHeight<innerHeight?e.clientY+14:e.clientY-tip.offsetHeight-12;
 tip.style.top=Math.max(8,y)+'px';
}
document.addEventListener('pointermove',e=>{if(e.pointerType==='mouse')showTip(e)});
document.addEventListener('click',showTip);
document.addEventListener('keydown',e=>{if(e.key==='Escape')hideTip()});
document.addEventListener('scroll',hideTip,true);
document.addEventListener('pointerleave',hideTip);
window.addEventListener('resize',hideTip);
"""


def esc(x):
    return html.escape(str(x), quote=True)


def badge(verdict):
    cls, icon = VERDICT_STYLE[verdict]
    return f'<span class="badge {cls}"><i>{icon}</i>{verdict}</span>'


def chart(group_id, cards, limit):
    """Skew bounds [L, U] per window against max_skew, one chart per group (one y scale)."""
    W, H, ml, mr, mt, mb = 1040, 300, 56, 16, 14, 58
    pw, ph = W - ml - mr, H - mt - mb
    t0 = min(c["reference"]["ref_ns"] for c in cards)
    t1 = max(c["reference"]["ref_ns"] for c in cards)
    span = max(t1 - t0, 1)
    top = max([limit * 1.2] + [c["upper_ns"] for c in cards if c["upper_ns"] is not None]) or 1
    step = next(s * 10 ** e for e in range(3, 13) for s in (1, 2, 5) if s * 10 ** e * 5 >= top)
    ymax = step * 5
    X = lambda t: ml + (t - t0) / span * pw  # noqa: E731
    Y = lambda v: mt + ph - v / ymax * ph  # noqa: E731
    out = [f'<svg viewBox="0 0 {W} {H}" width="100%" role="img" aria-label="Skew bounds per window, group {group_id}">']
    for k in range(6):
        v = step * k
        out.append(f'<line class="grid" x1="{ml}" x2="{W - mr}" y1="{Y(v):.1f}" y2="{Y(v):.1f}"/>'
                   f'<text x="{ml - 6}" y="{Y(v) + 4:.1f}" text-anchor="end">{v / 1e6:g}</text>')
    out.append(f'<text x="14" y="{mt + ph / 2}" transform="rotate(-90 14 {mt + ph / 2})" text-anchor="middle">skew, ms</text>')
    out.append(f'<line class="axis" x1="{ml}" x2="{W - mr}" y1="{mt + ph}" y2="{mt + ph}"/>')
    for k in range(6):
        t = t0 + span * k / 5
        out.append(f'<text x="{X(t):.1f}" y="{mt + ph + 14}" text-anchor="middle">{(t - t0) / 1e9:.1f}</text>')
    out.append(f'<text x="{ml + pw / 2}" y="{mt + ph + 28}" text-anchor="middle">reference time since first window, s</text>')
    out.append(f'<line class="limit" x1="{ml}" x2="{W - mr}" y1="{Y(limit):.1f}" y2="{Y(limit):.1f}"/>'
               f'<text x="{W - mr}" y="{Y(limit) - 4:.1f}" text-anchor="end">max_skew {limit / 1e6:g} ms</text>')
    strip = mt + ph + 44
    out.append(f'<text x="{ml - 6}" y="{strip + 4}" text-anchor="end">no skew</text>')
    for c in cards:
        cls = "m-" + VERDICT_STYLE[c["verdict"]][0]
        x = X(c["reference"]["ref_ns"])
        tipv = esc(f"window {c['group_id']}:{c['window_id']}  {c['verdict']} ({c['status']})\n" + c["reason"])
        if c["skew_ns"] is None:
            out.append(f'<path class="mark {cls}" d="M{x - 4:.1f},{strip + 4} L{x + 4:.1f},{strip + 4} L{x:.1f},{strip - 4} Z"/>'
                       f'<rect class="hit" x="{x - 6:.1f}" y="{strip - 8}" width="12" height="16" data-tip="{tipv}"/>')
            continue
        yl, yu, ys = Y(c["lower_ns"]), Y(c["upper_ns"]), Y(c["skew_ns"])
        out.append(f'<line class="mark {cls}" x1="{x:.1f}" x2="{x:.1f}" y1="{yl:.1f}" y2="{min(yu, yl - 2):.1f}"/>'
                   f'<circle class="mark {cls}" cx="{x:.1f}" cy="{ys:.1f}" r="3.5"/>'
                   f'<rect class="hit" x="{x - 6:.1f}" y="{min(yu, ys) - 6:.1f}" width="12" height="{abs(yl - yu) + 12:.1f}" data-tip="{tipv}"/>')
    out.append("</svg>")
    return "".join(out)


def junit(cards, run_id):
    fails = sum(c["verdict"] == "FAIL" for c in cards)
    skips = sum(c["verdict"] == "INDETERMINATE" for c in cards)
    out = ['<?xml version="1.0" encoding="UTF-8"?>',
           f'<testsuite name={quoteattr("chronogate." + run_id)} tests="{len(cards)}" failures="{fails}" skipped="{skips}">']
    for c in cards:
        name = quoteattr(f"group {c['group_id']} window {c['window_id']} (session {c['session_id']})")
        out.append(f'  <testcase classname={quoteattr("chronogate.window")} name={name}>')
        if c["verdict"] == "FAIL":
            out.append(f'    <failure message={quoteattr(c["status"])}>{escape(c["reason"])}</failure>')
        elif c["verdict"] == "INDETERMINATE":
            out.append(f'    <skipped message={quoteattr(c["reason"])}/>')
        out.append("  </testcase>")
    out.append("</testsuite>")
    return "\n".join(out) + "\n"


def kv_table(rows):
    return "<table>" + "".join(f"<tr><th>{esc(k)}</th><td class='mono'>{esc(v)}</td></tr>" for k, v in rows) + "</table>"


def build_html(run, cards, prov, early):
    r, m, srv = run["receipt"], run["manifest"], run["server"]
    vcount = Counter(c["verdict"] for c in cards)
    anomalies = Counter(e["event_type"] for e in run["events"] if e["event_type"] not in ar.NOT_ANOMALY)
    groups = run["config"][3]
    p = []
    p.append(f"<h1>CHRONOGATE run <code>{esc(r.get('run_id'))}</code></h1>")
    p.append(f"<div class='sub'>mode {esc(m.get('mode'))} · terminal status <b>{esc(r.get('terminal_status'))}</b> · "
             f"validation {esc(r.get('validation'))} · {len(cards)} windows</div>")
    p.append("<div class='tiles' style='margin-top:12px'>" + "".join(
        f"<div class='tile'><b>{vcount.get(v, 0)}</b><span>{badge(v)}</span></div>" for v in ("PASS", "FAIL", "INDETERMINATE"))
        + f"<div class='tile'><b>{sum(anomalies.values())}</b><span>anomaly events</span></div></div>")
    if not cards:
        summary = "No windows to evaluate."
    elif vcount["FAIL"]:
        summary = "Timing violations found. Review the failed windows first."
    elif vcount["INDETERMINATE"]:
        summary = "Some windows lack enough evidence to decide. Review missing measurements."
    else:
        summary = "All evaluated windows meet the timing limit."
    p.append(f"<h2>{summary}</h2>")
    p.append("<p class='sub'>PASS confirms timing under the configured bounds. FAIL proves excessive skew. "
             "INDETERMINATE means the evidence cannot settle the question. "
             "</p><nav><a class='route primary' href='#cards'>Review exceptions</a> "
             "<a class='route' href='#verdicts'>Inspect timing</a> <a class='route' href='#all'>All windows</a></nav>")
    p.append("<details class='source'><summary>Run provenance, inputs and verification hashes</summary><div class='panel'>")
    rows = []
    if prov:
        for k in ("git_revision", "git_dirty", "platform", "target", "build_type", "compiler", "command", "created_utc"):
            if k in prov:
                rows.append((k, prov[k]))
    else:
        rows.append(("provenance", "not supplied (run scripts/reproduce.sh to record git revision and build)"))
    rows += [("config.conf sha256", m.get("file.config.conf.sha256")),
             ("scenario.csv sha256", m.get("file.scenario.csv.sha256")),
             ("server summary schema", srv.get("schema")),
             ("manifest sha256", r.get("manifest_sha256")),
             ("receipt schema", r.get("schema")), ("receipt sha256", r.get("sha256")),
             ("execution (supervisor)", r.get("execution"))]
    p.append(kv_table(rows) + "</div></details>")
    p.append("<h2 id='verdicts'>Window verdicts</h2><div class='legend'>"
             "<span>vertical bar: proven interval [L, U] of the true skew</span><span>dot: nominal skew</span>"
             "<span>triangle: no skew (member missing or window aborted)</span><span>"
             + " ".join(badge(v) for v in ("PASS", "FAIL", "INDETERMINATE")) + "</span></div>")
    for gid, g in sorted(groups.items()):
        gc = [c for c in cards if c["group_id"] == gid]
        if gc:
            p.append(f"<h3>Group {gid}: reference {esc(gc[0]['reference']['source'])}, members "
                     f"{esc(', '.join(str(x) for x in g['_members']))}</h3><div class='panel'>"
                     + chart(gid, gc, g["_max_skew_ns"]) + "</div>")
    if early:
        p.append("<h2>Early warnings (experimental, Intelligence)</h2><div class='panel warn'>")
        p.append("<p class='sub'>" + esc(early.get("note", "")) + "</p><table><tr><th>source</th><th>kind</th>"
                 "<th class='num'>alarm at, s</th><th>segment</th><th>calibration</th></tr>")
        for a in early.get("alarms", []):
            p.append(f"<tr><td>{esc(a['source'])}</td><td>{esc(a['kind'])}</td><td class='num'>{a['alarm_s']:.2f}</td>"
                     f"<td class='mono'>{esc(a['segment'])}</td><td class='mono'>{esc(a['calibration'])}</td></tr>")
        if not early.get("alarms"):
            p.append("<tr><td colspan='5'>no alarm</td></tr>")
        p.append("</table></div>")
    p.append("<h2 id='cards'>Window cards: FAIL and INDETERMINATE</h2>")
    bad = sorted((c for c in cards if c["verdict"] != "PASS"), key=lambda c: c["verdict"] != "FAIL")
    if bad:
        p.append("<form id='review'><label>Verdict <select name='kind'><option value=''>All exceptions</option>"
                 "<option>FAIL</option><option>INDETERMINATE</option></select></label>"
                 "<label>Window <input name='windowKey' type='search' placeholder='243 or 1:243' size='14'></label>"
                 "<button type='reset'>Clear filters</button><span role='status' id='matches'></span></form>")
    for c in bad:
        cls = "bad" if c["verdict"] == "FAIL" else "warn"
        p.append(f"<div class='panel card {cls}' data-review='{esc(c['verdict'])}' data-window='{c['group_id']}:{c['window_id']}'>{badge(c['verdict'])} <b>window {c['group_id']}:{c['window_id']}</b> "
                 f"<span class='sub'>{esc(c['status'])}, evidence {esc(c['evidence'])}</span>"
                 f"<p>{esc(c['reason'])}</p><details><summary>Show evidence</summary>"
                 f"<pre class='mono'>{esc(window_card.render_text(c))}</pre></details></div>")
    if not bad:
        p.append("<p class='sub'>none</p>")
    good = [c for c in cards if c["verdict"] == "PASS"]
    p.append(f"<details><summary>{len(good)} PASS windows (cards)</summary>")
    for c in good[:500]:
        p.append(f"<div class='panel card'><pre class='mono'>{esc(window_card.render_text(c))}</pre></div>")
    if len(good) > 500:
        p.append(f"<p class='sub'>{len(good) - 500} more: tools/window_card.py --verdict PASS</p>")
    p.append("</details>")
    p.append("<h2>Anomaly events</h2><div class='panel'><table><tr><th>event</th><th class='num'>count</th></tr>"
             + "".join(f"<tr><td>{esc(k)}</td><td class='num'>{n}</td></tr>" for k, n in sorted(anomalies.items()))
             + "</table></div>")
    p.append("<h2 id='all'>Windows (table view)</h2><details><summary>all windows</summary><div class='panel'><table>"
             "<tr><th class='num'>window</th><th>verdict</th><th>status</th><th>evidence</th>"
             "<th class='num'>skew ms</th><th class='num'>L ms</th><th class='num'>U ms</th><th>close</th></tr>")
    for c in cards:
        f = lambda v: "-" if v is None else f"{v / 1e6:.3f}"  # noqa: E731
        p.append(f"<tr><td class='num'>{c['group_id']}:{c['window_id']}</td><td>{c['verdict']}</td><td>{c['status']}</td>"
                 f"<td>{c['evidence']}</td><td class='num'>{f(c['skew_ns'])}</td><td class='num'>{f(c['lower_ns'])}</td>"
                 f"<td class='num'>{f(c['upper_ns'])}</td><td>{c['close_reason']}</td></tr>")
    p.append("</table></div></details>")
    p.append("<p class='sub' style='margin-top:24px'>Generated by tools/run_report.py from a run that verified "
             "(manifest sizes and SHA-256, validation contract). Linux host results say nothing about QNX timing.</p>")
    return ("<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
            f"<title>CHRONOGATE run {esc(r.get('run_id'))}</title><style>{CSS}</style></head><body><main>"
            + "\n".join(p) + f"</main><div id='tip'></div><script>{JS}</script></body></html>\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run_dir")
    ap.add_argument("--mode", required=True, choices=("qnx", "host"))
    ap.add_argument("-o", "--out", required=True)
    ap.add_argument("--receipt")
    ap.add_argument("--provenance")
    ap.add_argument("--junit")
    ap.add_argument("--early-warning")
    a = ap.parse_args()
    try:
        run = ar.load_run(a.run_dir, a.mode)
    except ar.StrictError as exc:
        print(f"run_report: REJECTED: {exc}", file=sys.stderr)
        return 2
    if run["legacy_schema"]:
        print("run_report: legacy /2 run; regenerate with tools/rerun_legacy.py", file=sys.stderr)
        return 2
    if a.receipt:
        with open(a.receipt, "rb") as f:
            published = f.read()
        if published.rstrip(b"\n") != ar.canonical_json(run["receipt"]) and json.loads(published) != run["receipt"]:
            print("run_report: REJECTED: the published receipt differs from this run's receipt", file=sys.stderr)
            return 2
    prov = json.load(open(a.provenance)) if a.provenance else None
    early = json.load(open(a.early_warning)) if a.early_warning else None
    cards = window_card.build(run)
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(build_html(run, cards, prov, early))
    if a.junit:
        with open(a.junit, "w", encoding="utf-8") as f:
            f.write(junit(cards, run["receipt"]["run_id"]))
    print(os.path.abspath(a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
