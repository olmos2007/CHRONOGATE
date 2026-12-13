"""Independent policy/graph checks plus integration against actual sealed Monitor output."""
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'tools'))
from intelligence_run import graph_for, downstream, availability_what_if, diagnostics, StrictError

def reject(fn):
    try: fn()
    except StrictError: return
    raise AssertionError('expected rejection')

nodes,order=graph_for({1:{},2:{}},{1:{'reference':'1','members':'2@5ms'}},{'consumers':{'fusion':['group:1'],'tracking':['consumer:fusion']}})
assert downstream(nodes,order,['source:2'])==['consumer:fusion','consumer:tracking','group:1']
reject(lambda:graph_for({}, {}, {'consumers':{'a':['consumer:b'],'b':['consumer:a']}}))
reject(lambda:graph_for({}, {}, {'consumers':{'a':['source:999']}}))
# Quorum distinguishes loss of a redundant path from loss of a consumer.
qn,qo=graph_for({1:{},2:{},3:{}},{},{'consumers':{'vote':{'requires':['source:1','source:2','source:3'],'min_available':2},'sink':['consumer:vote']}})
q=availability_what_if(qn,qo,['source:1'])
assert q['unavailable']==['source:1'] and q['redundancy_reduced']==['consumer:vote']
q=availability_what_if(qn,qo,['source:1','source:2'])
assert q['unavailable']==['consumer:sink','consumer:vote','source:1','source:2']
for invalid in (0,3,True,1.5):
    reject(lambda:graph_for({1:{},2:{}},{},{'consumers':{'x':{'requires':['source:1','source:2'],'min_available':invalid}}}))
reject(lambda:graph_for({1:{}},{},{'consumers':{'x':['source:1','source:1']}}))
# Independent simple age bounds, with no scenario or fault labels at all.
def ev(t,age,u,valid=1):
    return {'source_id':1,'group_id':0,'window_id':None,'event_type':'ACCEPT','arrival_ns':t,'age_ns':age,'uncertainty_ns':u,'map_valid':valid}
def run(events):
    return {'config':({1:{'max_age':'10ns'}},{},{},{}),'events':events,'windows':[],'manifest':{},'server':{'run_id':'unit'},'execution_status':'NOT_RECORDED'}
for events,status in [([ev(1,8,2)],'PASS_OBSERVED'),([ev(1,9,2)],'UNKNOWN'),([ev(1,13,2)],'FAIL'),([ev(1,None,0,0)],'UNKNOWN'),([], 'UNKNOWN')]:
    assert diagnostics(run(events),{},'host')['observations']['source:1']['age_contract']['status']==status
assert diagnostics(run([ev(i,1+i//5*3,0) for i in range(15)]),{},'host')['observed_trends'][0]['median_ns']==[1,4,7]
for conf in ({'max_age':'0ns'}, {}):
    disabled=run([ev(1,500,0)])
    disabled['config'][0][1]=conf
    obs=diagnostics(disabled,{},'host')['observations']['source:1']
    assert obs['age_contract']['status']=='DISABLED' and obs['age_contract']['proven_violations']==0
    assert obs['status']=='NO_REPORTED_VIOLATION'


sim,check=map(str,sys.argv[1:3]); tool=ROOT/'tools/intelligence_run.py'; policy=ROOT/'config/intelligence_demo.json'
def call(*args,ok=True):
    p=subprocess.run([str(x) for x in args],cwd=ROOT,capture_output=True,text=True,timeout=20)
    assert (p.returncode==0)==ok,(p.returncode,p.stdout,p.stderr)
    return p
with tempfile.TemporaryDirectory() as t:
    p=Path(t); d=p/'run'; call(sim,'-c','config/demo.conf','-o',d,'-r','intel_demo'); call(check,d,'--host')
    def hashes(): return {x.name:hashlib.sha256(x.read_bytes()).hexdigest() for x in d.iterdir() if x.is_file()}
    receipt_tool=ROOT/'tools/run_receipt.py'
    dest=p/'receipt.json'
    cmd=[sys.executable,receipt_tool,d,'--mode','host']
    call(*cmd,'--write',dest)
    call(*cmd,'--verify',dest)
    call(*cmd,'--write',dest,ok=False)
    call(*cmd,'--write',d/'receipt.json',ok=False)
    changed=p/'changed.json'
    obj=json.loads(dest.read_text())
    obj['execution']='CHANGED'
    changed.write_text(json.dumps(obj))
    call(*cmd,'--verify',changed,ok=False)
    before=hashes()
    for name in ('report','repeat'):
        call(sys.executable,tool,d,'--mode','host','--policy',policy,'--out',p/name)
    assert before==hashes()
    report=json.loads((p/'report/report.json').read_text()); assert report['schema']=='chronogate.intelligence/1'
    assert report==json.loads((p/'repeat/report.json').read_text())
    receipt=dict(report['receipt'])
    assert receipt['manifest_sha256']==before['manifest.json']
    seal=receipt.pop('sha256')
    assert seal==hashlib.sha256(json.dumps(receipt,sort_keys=True,separators=(',',':')).encode()).hexdigest()
    assert report['observations']['source:4']['status']=='UNKNOWN'
    assert report['observations']['consumer:tracking_example']['status']=='POTENTIALLY_AFFECTED'
    assert len(report['incidents'])>0
    assert all(h['causality']=='UNCONFIRMED' for i in report['incidents'] for h in i['investigation_candidates'])
    assert all('fault_id' not in h for i in report['incidents'] for h in i['investigation_candidates'])
    call(sys.executable,tool,d,'--mode','host','--out',d/'bad',ok=False)
    call(sys.executable,tool,d,'--mode','qnx','--out',p/'badmode',ok=False)
    call(sys.executable,tool,d,'--mode','host','--out',p/'report',ok=False)
    bad=p/'bad'; shutil.copytree(d,bad); (bad/'events.csv').write_bytes((bad/'events.csv').read_bytes()+b'\n')
    call(sys.executable,tool,bad,'--mode','host','--out',p/'tampered',ok=False)
    assert not (p/'tampered').exists()
print('intelligence: policy, bounds, trends, graph, repeatability, verified input, rejection and isolation passed')

from analyze_run import pct
assert pct(range(1,1001))['p99_9']==999
assert pct([5])['p99_9']==5 and pct([]) is None
sample=run([])
sample['config']=({1:{},2:{}},{},{},{1:{'reference':'1','members':'2@5ms','max_skew':'10ns'}})
w=dict(group_id=1,status='SKEW_EXCEEDED',pressure=1,matched=1,members=1,skew_lower_ns=11,skew_upper_ns=12,
       evidence='PARTIAL',verdict='INDETERMINATE')   # schema /3: pressure = PARTIAL evidence
sample['windows']=[w]
def group():
    return diagnostics(sample,{},'host')['observations']['group:1']
assert group()['skew_contract']['status']=='UNKNOWN' and group()['apparent_violations']==1
sample['windows'].append(dict(w,pressure=0,evidence='COMPLETE',verdict='FAIL'))
assert group()['skew_contract']['status']=='FAIL' and group()['skew_contract']['proven_violations']==1
assert group()['evidence']=='PARTIAL'
sample['windows']=[]
assert group()['evidence']=='NO_WINDOWS'
print('pressure, mixed evidence, empty group and exact tail ranks passed')

sample['windows']=[dict(w,status='OK')]
reject(group)
sample['windows']=[dict(w,group_id=99)]
reject(group)
sample=run([ev(1,1,0)])
sample['config']=({1:{},2:{}},{},{},{})
policy={'consumers':{'vote':{'requires':['source:1','source:2'],'min_available':1},'sink':['consumer:vote']}}
obs=diagnostics(sample,policy,'host')['observations']
assert obs['consumer:vote']['support_level']=='REDUCED'
assert obs['consumer:vote']['quorum'] in ('HELD','UNKNOWN')   # S32-05: Kleene k-of-n over the inputs
assert obs['consumer:sink']['observed_support']
assert obs['consumer:sink']['status']=='UNKNOWN'
policy['consumers']['vote']['min_available']=2
assert not diagnostics(sample,policy,'host')['observations']['consumer:sink']['observed_support']
