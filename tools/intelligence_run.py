#!/usr/bin/env python3
"""Offline, observe-only diagnostics over a strictly verified CHRONOGATE run."""
import argparse
import hashlib
import html
import json
import os
from pathlib import Path
import re
import sys
from collections import Counter, defaultdict
from analyze_run import load_run, load_json_blob, StrictError, NOT_ANOMALY, pct
import cg_logic
import cg_tfpg
from cg_logic import quorum  # S32-05: the one k-of-n rule (cg_logic.kofn)

SCHEMA = 'chronogate.intelligence/1'
MAX_NODES = 128
MAX_INCIDENTS = 1000
MAX_EVIDENCE = 12
UNCERTAIN = {'CLOCK_DOMAIN_UNKNOWN', 'CLOCK_MAPPING_UNCERTAIN', 'AGE_UNCERTAIN', 'SKEW_UNCERTAIN'}
DIRECT = {
    'SOURCE_SILENT': ('SOURCE_AVAILABILITY', 'Check source availability, transport and scheduling.'),
    'SOURCE_NEVER_SEEN': ('SOURCE_AVAILABILITY', 'Check source startup and transport.'),
    'SOURCE_RESTART': ('GENERATION_CHANGE', 'Inspect producer restart and generation logs.'),
    'GAP_CONFIRMED': ('SEQUENCE_DISCONTINUITY', 'Compare producer and receiver sequence logs.'),
    'CLOCK_DOMAIN_UNKNOWN': ('CLOCK_COMPARABILITY', 'Obtain a calibrated clock mapping.'),
    'CLOCK_MAPPING_UNCERTAIN': ('CLOCK_COMPARABILITY', 'Obtain independent clock calibration evidence.'),
    'CLOCK_DOMAIN_MISMATCH': ('CLOCK_COMPARABILITY', 'Check the declared clock domain.'),
    'AGE_EXCEEDED': ('AGE_VIOLATION', 'Compare capture and arrival timing with an independent clock reference.'),
    'FUTURE_TIMESTAMP': ('TIMESTAMP_VIOLATION', 'Check clock mapping and capture timestamps.'),
    'BACKPRESSURE': ('RESOURCE_PRESSURE', 'Inspect queue and service timing.'),
    'QUEUE_OVERFLOW': ('RESOURCE_PRESSURE', 'Inspect capacity and service timing.'),
    'SAMPLE_EVICTED': ('RESOURCE_PRESSURE', 'Inspect retention and capacity evidence.'),
}


def duration(v):
    m = re.fullmatch(r'(\d+)(ns|us|ms|s)?', v.strip())
    if not m:
        raise StrictError('unsupported duration in verified configuration')
    return int(m[1]) * {None:1, 'ns':1, 'us':1000, 'ms':1000000, 's':1000000000}[m[2]]


def digest(obj):
    return hashlib.sha256(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode()).hexdigest()


def graph_for(sources, groups, policy):
    nodes = {f'source:{s}': {'kind':'source', 'label':v.get('name', str(s)), 'requires':[]} for s,v in sorted(sources.items())}
    for g,v in sorted(groups.items()):
        deps = [f'source:{int(v["reference"])}'] + [f'source:{int(x.split("@")[0])}' for x in v['members'].split(',') if x.strip()]
        if len(set(deps))!=len(deps): raise StrictError('duplicate group dependency')
        if not all(x in nodes for x in deps):
            raise StrictError('unknown group dependency')
        nodes[f'group:{g}'] = {'kind':'group','label':f'Group {g}', 'requires':sorted(set(deps))}
    consumers = policy.get('consumers', {})
    if not isinstance(consumers, dict) or len(consumers) + len(nodes) > MAX_NODES:
        raise StrictError('graph node budget exceeded or invalid consumers')
    for name, declaration in sorted(consumers.items()):
        # A legacy list is AND. Object form adds explicit k-of-n redundancy.
        if isinstance(declaration, dict):
            if set(declaration) != {'requires', 'min_available'}:
                raise StrictError('invalid consumer threshold fields')
            deps, minimum = declaration['requires'], declaration['min_available']
        else:
            deps = declaration
            minimum = len(deps) if isinstance(deps,list) else 0
        if not re.fullmatch(r'[A-Za-z0-9_-]{1,48}', name) or not isinstance(deps, list) or not deps or len(deps)>MAX_NODES or not all(isinstance(x,str) for x in deps):
            raise StrictError('invalid consumer declaration')
        if len(set(deps)) != len(deps) or type(minimum) is not int or not 1 <= minimum <= len(deps):
            raise StrictError('invalid or duplicate consumer dependencies / threshold')
        nodes[f'consumer:{name}'] = {'kind':'consumer','label':name,'requires':sorted(deps),'min_available':minimum}
    order, active, done = [], set(), set()
    def visit(n):
        if n in active: raise StrictError('dependency cycle')
        if n in done: return
        if n not in nodes: raise StrictError('unknown consumer dependency')
        active.add(n)
        for d in nodes[n]['requires']: visit(d)
        active.remove(n); done.add(n); order.append(n)
    for n in nodes: visit(n)
    return nodes, order


def downstream(nodes, order, initial):
    affected = set(initial)
    for n in order:
        if any(d in affected for d in nodes[n]['requires']): affected.add(n)
    return sorted(affected - set(initial))


def availability_what_if(nodes, order, initial):
    """Binary structural what-if only. Never infer measured consumer health."""
    unavailable = set(initial)
    reduced = set()
    for n in order:
        if n in unavailable: continue
        deps = nodes[n]['requires']
        minimum = nodes[n].get('min_available', len(deps))
        remaining = sum(d not in unavailable for d in deps)
        level = quorum(remaining, minimum, len(deps))
        if level == 'BELOW':
            unavailable.add(n)
        elif level == 'REDUCED':
            reduced.add(n)
    return {'unavailable':sorted(unavailable), 'redundancy_reduced':sorted(reduced),
            'model':'DECLARED_K_OF_N; structural only; all other inputs assumed available'}


def event_ref(i,e):
    return {'csv_row':i+2,'type':e['event_type'],'arrival_ns':e['arrival_ns'], 'source_id':e['source_id'], 'group_id':e['group_id'], 'window_id':e['window_id']}


def diagnostics(run, policy, mode):
    sources, _, _, groups = run['config'] # deliberately ignore fault labels and scenario rows
    nodes, order = graph_for(sources, groups, policy)
    by_source, by_group = defaultdict(list), defaultdict(list)
    for i,e in enumerate(run['events']):
        if e['source_id'] in sources: by_source[e['source_id']].append((i,e))
    for w in run['windows']:
        if w['group_id'] not in groups:
            raise StrictError('window refers to undeclared group')
        by_group[w['group_id']].append(w)
    results, trends, incidents = {}, [], []
    # Full-run historical observation, not a live state or safety rating.
    for s, conf in sorted(sources.items()):
        rows = by_source[s]
        accept = [e for _,e in rows if e['event_type']=='ACCEPT']
        ages = [e for e in accept if e['age_ns'] is not None and e['map_valid'] == 1]
        limit = duration(conf['max_age']) if 'max_age' in conf else 0
        # Monitor defines max_age=0 (including the default) as disabled.
        if limit == 0: limit = None
        bad = [(i,e) for i,e in rows if e['event_type'] not in NOT_ANOMALY and e['window_id'] is None]
        types = Counter(e['event_type'] for _,e in bad)
        proven = sum(e['age_ns']-e['uncertainty_ns'] > limit for e in ages) if limit is not None else 0
        uncertain = sum(e['age_ns']-e['uncertainty_ns'] <= limit < e['age_ns']+e['uncertainty_ns'] for e in ages) if limit is not None else 0
        # Distinguish missing evidence from a proven age violation or any other recorded anomaly.
        age_status = ('DISABLED' if limit is None else 'FAIL' if proven else 'UNKNOWN' if not accept or len(ages)!=len(accept) or uncertain else 'PASS_OBSERVED')
        status = ('DEGRADED' if any(t not in UNCERTAIN for t in types) or proven else
                  'UNKNOWN' if not accept or len(ages)!=len(accept) or types or uncertain else 'NO_REPORTED_VIOLATION')
        results[f'source:{s}'] = {'status':status,'accepted':len(accept),'mapped_age_samples':len(ages), 'events':dict(sorted(types.items())),
            'age_contract':{'status':age_status,'max_age_ns':limit,'proven_violations':proven,'uncertain':uncertain},
            'age_ns':pct([e['age_ns'] for e in ages])}
        # 3 nonoverlapping equal time bins; report an observed trend, not a forecast.
        if len(ages)>=15 and limit is not None:
            start=min(e['arrival_ns'] for e in ages); end=max(e['arrival_ns'] for e in ages)
            if end>start:
                bins=[[] for _ in range(3)]
                for e in ages: bins[min(2,(e['arrival_ns']-start)*3//(end-start+1))].append(e['age_ns'])
                if all(len(b)>=5 for b in bins):
                    med=[pct(b)['p50'] for b in bins]
                    if med[0]<med[1]<med[2] and med[2]-med[0]>=max(1,limit//10):
                        trends.append({'source':f'source:{s}','kind':'OBSERVED_AGE_INCREASE','median_ns':med,'counts':list(map(len,bins)), 'note':'No prediction of failure time or clock drift cause.'})
    for g,conf in sorted(groups.items()):
        ws=by_group[g]; counts=Counter(w['status'] for w in ws); pressure=sum(bool(w['pressure']) for w in ws)
        limit=duration(conf['max_skew']) if 'max_skew' in conf else None
        for w in ws:
            if w['status'] in ('ABORTED','INCOMPLETE') or limit is None:
                continue
            lo,hi=w['skew_lower_ns'],w['skew_upper_ns']
            expected='SKEW_EXCEEDED' if lo>limit else 'SKEW_UNCERTAIN' if hi>limit else 'OK'
            if expected!=w['status']:
                raise StrictError('window status contradicts configured skew limit')
        # V3.3: the per-window verdict (status x evidence) is the single rule; a group FAILs if one window
        # FAILs, PASSes (observed) only if every window PASSes. A violation observed on a window with
        # PARTIAL evidence stays visible (observed_violations) but is not proven.
        verdicts=Counter(w['verdict'] for w in ws); evidence=Counter(w['evidence'] for w in ws)
        observed=sum(w['skew_lower_ns'] is not None and limit is not None and w['skew_lower_ns']>limit for w in ws)
        fail=verdicts['FAIL']
        passed=bool(ws) and limit is not None and verdicts['PASS']==len(ws)
        results[f'group:{g}']={'status':'DEGRADED' if fail or observed or pressure or counts['INCOMPLETE'] or counts['ABORTED'] else 'NO_REPORTED_VIOLATION' if passed else 'UNKNOWN',
            'windows':len(ws),'window_statuses':dict(sorted(counts.items())), 'pressure_windows':pressure,
            'window_evidence':dict(sorted(evidence.items())), 'apparent_violations':observed,
            'evidence':'NO_WINDOWS' if not ws else 'PARTIAL' if evidence['COMPLETE']!=len(ws) or counts['ABORTED'] or counts['INCOMPLETE'] else 'ALL_WINDOWS_MATCHED', 'window_verdicts':dict(sorted(verdicts.items())),
            'skew_contract':{'status':'FAIL' if fail else 'PASS_OBSERVED' if passed else 'UNKNOWN','max_skew_ns':limit,
                             'proven_violations':fail,'observed_violations':observed}}
    for n in order:
        if nodes[n]['kind']=='consumer':
            ds=[results[d]['status'] for d in nodes[n]['requires']]
            supported=sum(results[d].get('observed_support',results[d]['status']=='NO_REPORTED_VIOLATION')
                          for d in nodes[n]['requires'])
            level=quorum(supported,nodes[n]['min_available'],len(ds))
            # S32-05: the same Kleene k-of-n over what the inputs show (T clean, F degraded, U unknown)
            tri=[cg_logic.T if (results[d].get('observed_support') is True or results[d]['status']=='NO_REPORTED_VIOLATION')
                 else cg_logic.F if results[d]['status'] in ('DEGRADED','POTENTIALLY_AFFECTED') else cg_logic.U
                 for d in nodes[n]['requires']]
            held={cg_logic.T:'HELD',cg_logic.F:'LOST',cg_logic.U:'UNKNOWN'}[cg_logic.kofn(nodes[n]['min_available'],tri)]
            results[n]={'status':'POTENTIALLY_AFFECTED' if level=='BELOW' and any(x in ('DEGRADED','POTENTIALLY_AFFECTED') for x in ds) else 'UNKNOWN',
                        'observed_support':level!='BELOW','supported_inputs':supported,'support_level':level,'quorum':held,
                        'min_available':nodes[n]['min_available'], 'dependency_observations':dict(Counter(ds)),
                        'note':'Derived from declared dependencies; consumer not measured. Redundancy is a structural assumption.'}
    # Incident clusters by entity and fixed gap. No inference of causal order across entities.
    buckets=defaultdict(list)
    for i,e in enumerate(run['events']):
        if e['event_type'] in NOT_ANOMALY: continue
        entity=f'group:{e["group_id"]}' if e['window_id'] is not None else f'source:{e["source_id"]}'
        if entity not in nodes: entity='monitor'
        buckets[entity].append((i,e))
    gap=policy.get('incident_gap_ns', 300000000)
    if type(gap) is not int or not 1<=gap<=60000000000: raise StrictError('invalid incident_gap_ns')
    def emit(entity, cluster):
        types=Counter(e['event_type'] for _,e in cluster)
        hypotheses=[]
        for typ in sorted(types.keys() & DIRECT.keys()):
            name,action=DIRECT[typ]
            hypotheses.append({'observed_signal':typ,'investigation':name,'action':action,'evidence':event_ref(*next((i,e) for i,e in cluster if e['event_type']==typ)), 'causality':'UNCONFIRMED'})
        incidents.append({'entity':entity,'first_ns':cluster[0][1]['arrival_ns'],'last_ns':cluster[-1][1]['arrival_ns'], 'events':len(cluster),'types':dict(sorted(types.items())), 'evidence':[event_ref(i,e) for i,e in cluster[:MAX_EVIDENCE]],'evidence_truncated':len(cluster)>MAX_EVIDENCE,'investigation_candidates':hypotheses, 'potential_downstream':downstream(nodes,order,[entity]),'structural_scenario_source':entity if entity in nodes and nodes[entity]['kind']=='source' else None})
    for entity,rows in sorted(buckets.items()):
        cluster=[]
        for item in sorted(rows,key=lambda x:(x[1]['arrival_ns'],x[0])):
            if cluster and item[1]['arrival_ns']-cluster[-1][1]['arrival_ns']>gap:
                if len(incidents)>=MAX_INCIDENTS: raise StrictError('incident budget exceeded; use a shorter run')
                emit(entity,cluster); cluster=[]
            cluster.append(item)
        if cluster:
            if len(incidents)>=MAX_INCIDENTS: raise StrictError('incident budget exceeded; use a shorter run')
            emit(entity,cluster)
    tfpg_section=tfpg(run,policy,results,by_source,by_group)
    incidents.sort(key=lambda x:(x['first_ns'],x['entity']))
    for i,x in enumerate(incidents,1): x['id']=i
    return {'schema':SCHEMA,'run_id':run['server']['run_id'],'mode':mode,'integrity':'VERIFIED_MANIFEST_CONSISTENCY','manifest_digest':digest(run['manifest']), 'policy_digest':digest(policy),'execution_status':run['execution_status'],
            'nodes':nodes,'observations':results,'incidents':incidents,'observed_trends':trends,
            'tfpg':tfpg_section,
            'what_if_source_unavailable':[{'source':n,**availability_what_if(nodes,order,[n])} for n in order if nodes[n]['kind']=='source'],
            'limitations':['Offline post-run, not live control.','Hashes are consistency, not authenticity.','No causal proof, physical validity, calibrated failure probabilities or safety certification.','Consumers and what-if results are declared graph assumptions, not measurements.','No independent clock calibration; unknown remains unknown.','No scenario fault labels used.']}


def tfpg(run, policy, results, by_source, by_group):
    """V3.3 stage E: timed failure propagation graph over the same declared dependencies."""
    sources, domains, _, groups = run['config']
    try:
        g = cg_tfpg.build(sources, domains, groups, policy)
        L = cg_tfpg.dur(policy.get('detection', cg_tfpg.DEFAULT_DETECTION))
        rest = policy.get('restoration', {})
        if not isinstance(rest, dict) or set(rest) - {'repair', 'default_repair', 'budget', 'weights'}:
            raise cg_tfpg.ModelError('invalid restoration fields')
        repair_default = cg_tfpg.dur(rest.get('default_repair', '1s'))
        repair_of = {k: cg_tfpg.dur(v) for k, v in rest.get('repair', {}).items()}
        budget = cg_tfpg.dur(rest.get('budget', '10s'))
        weights = rest.get('weights') or None
    except (cg_tfpg.ModelError, KeyError, TypeError, ValueError) as exc:
        raise StrictError(f'invalid failure propagation model: {exc}')
    times = [e['arrival_ns'] for e in run['events']] + [w['closed_arrival_ns'] for w in run['windows'] if 'closed_arrival_ns' in w]
    t0, t1 = (min(times), max(times) + 1) if times else (0, 1)
    obs = {}
    for s in sources:
        n = f'source:{s}'
        st = results[n]['status']
        bad = [e['arrival_ns'] for _, e in by_source[s] if e['event_type'] not in NOT_ANOMALY
               and e['event_type'] not in UNCERTAIN and e['window_id'] is None]
        obs[n] = ('ALARM', min(bad)) if st == 'DEGRADED' and bad else ('CLEAN',) if st == 'NO_REPORTED_VIOLATION' else ('UNKNOWN',)
    for gid in groups:
        n = f'group:{gid}'
        st = results[n]['status']
        bad = [w['closed_arrival_ns'] for w in by_group[gid] if 'closed_arrival_ns' in w and (
               w.get('verdict') == 'FAIL' or w['pressure'] or w['status'] in ('INCOMPLETE', 'ABORTED', 'SKEW_EXCEEDED'))]
        obs[n] = ('ALARM', min(bad)) if st == 'DEGRADED' and bad else ('CLEAN',) if st == 'NO_REPORTED_VIOLATION' else ('UNKNOWN',)
    diagnosis = cg_tfpg.diagnose(g, obs, t0, t1, L)
    consumers = [n for n in g.order if g.nodes[n]['kind'] == 'consumer']
    structure = {c: {'cut_sets': cg_tfpg.cut_sets(g, c), 'dominators': cg_tfpg.dominators(g, c)} for c in consumers}
    failed = [n for n in g.roots if obs.get(n, ('UNKNOWN',))[0] == 'ALARM']
    if not failed or not consumers:
        restoration = {'status': 'NO_FAILED_ROOTS' if not failed else 'NO_CONSUMERS', 'failed': failed}
    else:
        restoration = cg_tfpg.restoration(g, failed, {r: repair_of.get(r, repair_default) for r in failed}, budget, weights)
    return {'nodes': {n: {'kind': v['kind'], 'inputs': v['inputs'], 'min_available': v['min'],
                          'delay_ns': {i: list(d) for i, d in v['delay'].items()}} for n, v in g.nodes.items()},
            'observation': {n: list(o) for n, o in sorted(obs.items())}, 'interval_ns': [t0, t1], 'detection_ns': L,
            'diagnosis': diagnosis, 'structure': structure, 'lambda2': cg_tfpg.algebraic_connectivity(g),
            'restoration': restoration,
            'limitations': ['Single-fault hypotheses over declared delays; not a causal proof.',
                            'Restoration values are declared weights over a structural model, not measured availability.',
                            'lambda_2 is a structural metric only.']}


def render(report):
    esc=lambda s:html.escape(str(s),quote=True)
    rows=''.join(f'<tr><td>{esc(n)}</td><td>{esc(report["nodes"][n]["label"])}</td><td>{esc(v["status"])}</td><td><pre>{esc(json.dumps(v,ensure_ascii=False,indent=2))}</pre></td></tr>' for n,v in report['observations'].items())
    inc=''.join(f'<details><summary>#{x["id"]} {esc(x["entity"])} — {x["events"]} events</summary><pre>{esc(json.dumps(x,ensure_ascii=False,indent=2))}</pre></details>' for x in report['incidents'])
    other=esc(json.dumps({'observed_trends':report['observed_trends'],'what_if_source_unavailable':report['what_if_source_unavailable'],'limitations':report['limitations']},ensure_ascii=False,indent=2))
    return f'<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width"><title>CHRONOGATE Intelligence</title><style>body{{font:16px system-ui;max-width:1150px;margin:32px auto;padding:0 18px;color:#17243a}}table{{width:100%;border-collapse:collapse}}td,th{{text-align:left;border-bottom:1px solid #cbd5e1;padding:12px;vertical-align:top}}pre{{white-space:pre-wrap;overflow-wrap:anywhere;font-size:12px}}details{{padding:12px;border-bottom:1px solid #cbd5e1}}small{{color:#52647b}}</style><h1>CHRONOGATE — Intelligence &amp; Resilience</h1><p>Run {esc(report["run_id"])} · {esc(report["mode"])} · {esc(report["integrity"])}</p><small>Historical evidence, not a live or safety assessment.</small><h2>Temporal contracts and dependency observations</h2><table><tr><th>Node</th><th>Label</th><th>Status</th><th>Evidence summary</th></tr>{rows}</table>{early_html(report)}<h2>Incident reconstruction</h2>{inc}<h2>Trends and structural what-if</h2><pre>{other}</pre></html>'


def early_html(report):
    esc=lambda s:html.escape(str(s),quote=True)
    ew=report.get('early_warning')
    if not ew: return ''
    rows=''.join(f'<tr><td>{esc(x["source"])}</td><td>{esc(x["kind"])}</td><td>{x["alarm_s"]:.2f} s</td><td>{esc(x["segment"])}</td><td>{esc(x["calibration"])}</td></tr>' for x in ew['alarms']) or '<tr><td colspan="5">no alarm</td></tr>'
    return f'<h2>Early warning (experimental)</h2><p><small>{esc(ew["note"])}</small></p><table><tr><th>Source</th><th>Detector</th><th>Alarm</th><th>Segment</th><th>Calibration</th></tr>{rows}</table>'


def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument('run_dir'); p.add_argument('--mode',required=True,choices=['host','qnx']); p.add_argument('--policy'); p.add_argument('--out',required=True,help='new output directory outside sealed run'); p.add_argument('--calibration',help='normal run of the same configuration: adds the experimental early_warning section (tools/early_warning.py)'); a=p.parse_args()
    try:
        policy={}
        if a.policy:
            with open(a.policy,'rb') as f: raw=f.read(65537)
            if len(raw)>65536: raise StrictError('policy exceeds byte budget')
            policy=load_json_blob("policy", raw)
            if not isinstance(policy,dict) or set(policy)-{'consumers','incident_gap_ns','propagation','common_causes','detection','restoration'}: raise StrictError('invalid policy fields')
        run=load_run(a.run_dir,a.mode)
        report=diagnostics(run,policy,a.mode)
        report['receipt']=run['receipt']
        if a.calibration:
            import early_warning
            cal=load_run(a.calibration,a.mode)
            if early_warning.source_signature(cal)!=early_warning.source_signature(run): raise StrictError('calibration run has other sources')
            report['early_warning']=early_warning.analyse(run,cal)
        out=Path(a.out).resolve(); src=Path(a.run_dir).resolve()
        if out==src or src in out.parents or out.exists(): raise StrictError('output must be a new directory outside the sealed run')
        # Prepare both files before publishing the new directory; never change sealed input.
        import tempfile
        with tempfile.TemporaryDirectory(prefix='.cg-intel-',dir=out.parent) as tmp:
            stage=Path(tmp)/'report'; stage.mkdir()
            (stage/'report.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n',encoding='utf-8')
            (stage/'index.html').write_text(render(report),encoding='utf-8')
            os.rename(stage,out)
        print(f'{report["run_id"]}: {len(report["incidents"])} incident clusters; report {out}')
        return 0
    except (StrictError,OSError,ValueError,KeyError,TypeError,MemoryError,RecursionError) as e:
        print(f'intelligence: REJECTED: {e}',file=sys.stderr); return 2

if __name__=='__main__': sys.exit(main())
