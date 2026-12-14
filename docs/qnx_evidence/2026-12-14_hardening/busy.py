"""BUSY episodes in ipc.csv: per request, attempts, frames, BUSY span; the dropped ones."""
import csv
import sys
from collections import defaultdict

rows = list(csv.DictReader(open(sys.argv[1], newline="")))
by = defaultdict(list)
for r in rows:
    by[int(r["request_id"])].append(r)
BUSY = "1"
status_names = sorted({r["status"] for r in rows})
print("statuses:", status_names)
episodes = []
for rid, rs in sorted(by.items()):
    busy = [r for r in rs if r["status"] != "0"]
    if not busy:
        continue
    ok = any(r["status"] == "0" for r in rs)
    t0 = int(rs[0]["server_receive_ns"])
    t1 = int(rs[-1]["server_receive_ns"])
    episodes.append((rid, len(rs), int(rs[0]["frames"]), ok, (t1 - t0) / 1e6, rs[0]["queue_depth"], rs[-1]["queue_depth"]))
print("requests with BUSY:", len(episodes))
hist = defaultdict(int)
for e in episodes:
    hist[(e[2], e[3])] += 1
print("(frames, finally OK) -> requests:", dict(sorted(hist.items())))
print("longest BUSY spans (rid, attempts, frames, ok, span ms, qd first, qd last):")
for e in sorted(episodes, key=lambda e: -e[4])[:8]:
    print("  ", e)
print("not OK:", [e for e in episodes if not e[3]])
att = defaultdict(int)
for e in episodes:
    att[e[1]] += 1
print("attempts per BUSY request:", dict(sorted(att.items())))
