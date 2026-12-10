"""End-to-end: strict mode cannot silently discard a refused batch and continue."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
ROOT = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    cfg = (ROOT/'config/normal.conf').read_text().replace('overflow_policy = backpressure', 'overflow_policy = strict_backpressure').replace('retention = 1s','retention = 5s')
    (d/'strict.conf').write_text(cfg)
    header='send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id\n'
    (d/'scenario.csv').write_text(header+''.join(f'{(i+1)*1000000},1,1,{i},{i*1000000},0,,0\n' for i in range(260)))
    p = subprocess.run([sys.argv[1],'-c',str(d/'strict.conf'),'-s',str(d/'scenario.csv'),'-o',str(d/'run'),'-r','strict','-b','1'],cwd=ROOT,capture_output=True,text=True,timeout=10)
    assert p.returncode==1,(p.returncode,p.stdout,p.stderr)
    s=json.loads((d/'run/server_summary.json').read_text()); c=json.loads((d/'run/client_summary.json').read_text())
    assert s['stop_reason']=='strict_backpressure_budget_exhausted',s
    assert s['frames_accepted']==256 and s['samples_evicted']==0,s
    assert c['status']=='INCOMPLETE' and c['frames_sent']==256 and c['dropped_batches']==1,c
    print('strict: full queue -> bounded BUSY -> controlled abort, 256 accepted, no pressure eviction')
