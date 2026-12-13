"""End-to-end: strict mode cannot silently discard a refused batch and continue.

V3.3 (S32-01): a strict configuration whose declared retention envelope does not fit the buffer is
refused before the start (100 Hz declared x 5 s = 503 slots > 256). The runtime path stays: a
declared envelope that fits (40 Hz x 5 s) while the scenario really sends 1 kHz fills the buffer,
and strict ends with bounded BUSY and a controlled stop, never an eviction."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile
ROOT = Path(__file__).resolve().parents[2]
with tempfile.TemporaryDirectory() as td:
    d = Path(td)
    base = (ROOT/'config/normal.conf').read_text().replace('overflow_policy = backpressure', 'overflow_policy = strict_backpressure').replace('retention = 1s','retention = 5s')
    header='send_offset_ns,source_id,boot_id,sequence,capture_offset_ns,uncertainty_ns,fault,fault_id\n'
    (d/'scenario.csv').write_text(header+''.join(f'{(i+1)*1000000},1,1,{i},{i*1000000},0,,0\n' for i in range(260)))

    (d/'refused.conf').write_text(base)
    p = subprocess.run([sys.argv[1],'-c',str(d/'refused.conf'),'-s',str(d/'scenario.csv'),'-o',str(d/'refused'),'-r','refused','-b','1'],cwd=ROOT,capture_output=True,text=True,timeout=10)
    assert p.returncode==1 and 'RETENTION_ENVELOPE' in p.stderr and not (d/'refused/server_summary.json').exists(),(p.returncode,p.stderr)
    print('strict: 100 Hz x 5 s needs 503 of 256 slots -> refused before the start')

    imu = base.index('[source 1]'); end = base.index('[source 2]')
    (d/'strict.conf').write_text(base[:imu] + base[imu:end].replace('rate_hz = 100','rate_hz = 40') + base[end:])
    p = subprocess.run([sys.argv[1],'-c',str(d/'strict.conf'),'-s',str(d/'scenario.csv'),'-o',str(d/'run'),'-r','strict','-b','1'],cwd=ROOT,capture_output=True,text=True,timeout=10)
    assert p.returncode==1,(p.returncode,p.stdout,p.stderr)
    s=json.loads((d/'run/server_summary.json').read_text()); c=json.loads((d/'run/client_summary.json').read_text())
    assert s['capacity_envelope']=='VERIFIED',s
    assert s['stop_reason']=='strict_backpressure_budget_exhausted',s
    assert s['frames_accepted']==256 and s['samples_evicted']==0,s
    assert c['status']=='INCOMPLETE' and c['frames_sent']==256 and c['dropped_batches']==1,c
    print('strict: declared 40 Hz, sent 1 kHz -> full queue -> bounded BUSY -> controlled abort, 256 accepted, no pressure eviction')
