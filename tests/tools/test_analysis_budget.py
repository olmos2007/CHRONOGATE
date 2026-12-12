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
