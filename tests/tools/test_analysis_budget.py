import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import analyze_run as ar


def reject(fn, expected):
    try:
        fn()
    except ar.StrictError as e:
        assert expected in str(e), str(e)
    else:
        raise AssertionError('expected rejection')


with tempfile.TemporaryDirectory() as tmp:
    p = pathlib.Path(tmp)
    ar.MAX_TOTAL_BYTES = 16
    (p / 'config.conf').write_bytes(b'x' * 10)
    (p / 'scenario.csv').write_bytes(b'x' * 10)
    reject(lambda: ar.load_verified(tmp, 'host', True), 'aggregate input byte budget')
    budget = [1]
    assert len(ar.read_csv('a', b'x\n1\n', ['x'], row_budget=budget)) == 1
    reject(lambda: ar.read_csv('b', b'x\n2\n', ['x'], row_budget=budget), 'row budget')
    reject(lambda: ar.load_json_blob('summary', b'[]'), 'JSON object')
    reject(lambda: ar.load_json_blob('summary', b'{"x":1,"x":2}'), 'duplicate JSON field')

    assert ar.execution_status(tmp, 'r') == 'NOT_RECORDED'
    status = p / 'run_status.txt'
    status.write_text('status=TIMEOUT\nrun_id=r\n')
    assert ar.execution_status(tmp, 'r') == 'TIMEOUT'
    status.write_text('status=COMPLETE\nrun_id=r\nend_phase=FINALIZE\nreplay_exit=0\nmonitor_exit=0\nruncheck_exit=1\nsignals=0\n')
    reject(lambda: ar.execution_status(tmp, 'r'), 'contradicts')

runner = [sys.executable, str(ROOT / 'tools/run_bounded.py')]
assert subprocess.run(runner + ['0.2', sys.executable, '-c', 'import time; time.sleep(5)'], timeout=4).returncode == 124
assert subprocess.run(runner + ['2', sys.executable, '-c', 'raise SystemExit(7)'], timeout=4).returncode == 7
print('analysis budget: PASS')

b=dict(request_id=1,attempt=1,status=0,frames=3,accepted=3,rejected=0,arrival_ns=42,core_ns=123)
r=dict(b,server_receive_ns=42,server_core_ns=123)
ar.check_ipc_pairs([b],[r])
for key in ('status','frames','accepted','rejected','server_receive_ns','server_core_ns'):
    reject(lambda:ar.check_ipc_pairs([b],[dict(r,**{key:r[key]+1})]),'disagree')
reject(lambda:ar.check_ipc_pairs([b],[]),'missing')
reject(lambda:ar.check_ipc_pairs([b],[r,r]),'unconfirmed')
with tempfile.TemporaryDirectory() as tmp:
    p=pathlib.Path(tmp)/'run_status.txt'
    p.write_text('status=COMPLETE\nrun_id=r\nend_phase=FINALIZE\nreplay_exit=0\nmonitor_exit=0\nruncheck_exit=0\nsignals=0\n')
    receipt={}
    assert ar.execution_status(tmp,'r',receipt)=='COMPLETE'
    import hashlib
    assert receipt['supervisor_sha256']==hashlib.sha256(p.read_bytes()).hexdigest()
    assert receipt['supervisor_fields']['monitor_exit']=='0'

busy=dict(b,status=2,accepted=0)
done=dict(b,attempt=2)
client=dict(batch_attempts=2,frames_accepted=3,frames_rejected=0,dropped_batches=0)
ar.check_attempts([busy,done],client)
reject(lambda:ar.check_attempts([busy],client),'unresolved')
# V3.3 schema /3: a batch the client dropped after its BUSY budget stays BUSY, once per dropped_batches
ar.check_attempts([busy],dict(client,batch_attempts=1,frames_accepted=0,dropped_batches=1))
reject(lambda:ar.check_attempts([busy,dict(done,attempt=3)],client),'invalid retry')
reject(lambda:ar.check_attempts([busy,dict(done,frames=4)],client),'changed batch')
reject(lambda:ar.check_attempts([dict(b,status=2)],client),'inconsistent')
reject(lambda:ar.check_attempts([b,done],client),'invalid retry')
reject(lambda:ar.check_attempts([busy,done],dict(client,frames_accepted=2)),'differs')
