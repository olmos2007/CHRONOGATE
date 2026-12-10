"""Independent small-case model for nominal selection and conservative interval bounds.
No use of Monitor logs, C selection functions, or simulator. Not a full system oracle.
"""
import random
import subprocess
import sys

U64 = 2**64 - 1
rng = random.Random(32026)

def expected(case):
    ref, unc, tol, limit, samples = case
    chosen = [(ref, unc)]
    for member in range(2):
        candidates = [(t, u) for m, t, u in samples if m == member and abs(t-ref) <= tol]
        if candidates:
            chosen.append(min(candidates, key=lambda x: (abs(x[0]-ref), x[0], x[1])))
    if len(chosen) < 3:
        return (3, 1, len(chosen)-1, 0, 0, 0, 0)
    times = [t for t, u in chosen]
    intervals = [(max(0,t-u), min(U64,t+u)) for t,u in chosen]
    # Pairwise enumeration, excluding self pairs by index, even for identical intervals.
    lower = max(0, max(a[0]-b[1] for a in intervals for b in intervals))
    upper = max(a[1]-b[0] for i,a in enumerate(intervals) for j,b in enumerate(intervals) if i != j)
    status = 1 if lower > limit else 2 if upper > limit else 0
    return (status,1,2,1,max(times)-min(times),lower,upper)

cases = [(50, 0, 10, 5, [(0,50,0),(0,50,20),(1,50,0)])]
for limit in (9, 10):
    cases.append((50,10,1,limit,[(0,50,0),(1,50,0)]))
    cases.append((50,0,1,limit,[(0,50,10),(1,50,0)]))
cases.append((50,10,1,19,[(0,50,10),(1,50,0)]))
# Exhaustive discrete cases for one sample per member, with uncertainty and threshold boundaries.
for a in range(3):
    for b in range(3):
        for ua in range(3):
            for ub in range(3):
                for limit in range(3):
                    cases.append((1,1,1,limit,[(0,a,ua),(1,b,ub)]))
for _ in range(2000):
    ref = rng.choice([0,1,50,100,U64-1,U64])
    samples = [(rng.randrange(2), max(0,min(U64,ref+rng.randrange(-12,13))), rng.randrange(10)) for _ in range(rng.randrange(13))]
    case=(ref,rng.randrange(10),rng.randrange(13),rng.randrange(22),samples)
    cases.append(case)
    cases.append((*case[:4],list(reversed(samples))))
text = ''.join(f'{r} {u} {t} {l} {len(s)}\n'+''.join(f'{m} {v} {w}\n' for m,v,w in s) for r,u,t,l,s in cases)
p = subprocess.run([sys.argv[1]],input=text,text=True,capture_output=True,timeout=30)
assert p.returncode == 0, (p.returncode,p.stderr[:2000])
rows = p.stdout.splitlines()
assert len(rows) == len(cases), (len(rows),len(cases))
for i,(case,row) in enumerate(zip(cases,rows)):
    actual = tuple(map(int,row.split()))
    assert actual == expected(case), (i,case,actual,expected(case))
print(f'{len(cases)} independently calculated cases; nearest/tie, interval bounds and terminal deadline matched')
