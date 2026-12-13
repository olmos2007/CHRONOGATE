"""T48: compare two runs of the same config: event type counts and per-window status/reason."""
import csv
import sys
from collections import Counter
from pathlib import Path

a, b = Path(sys.argv[1]), Path(sys.argv[2])


def events(d):
    with open(d / "events.csv", newline="") as f:
        r = csv.DictReader(f)
        key = "event_type"
        return Counter(row[key] for row in r), key


def windows(d):
    with open(d / "windows.csv", newline="") as f:
        r = csv.DictReader(f)
        cols = ["group_id", "window_id", "status", "close_reason", "evidence", "verdict", "evidence_flags"]
        return {(row["group_id"], row["window_id"]): tuple(row[c] for c in cols) for row in r}, cols


ea, key = events(a)
eb, _ = events(b)
wa, cols = windows(a)
wb, _ = windows(b)
print(f"event column: {key}; window columns compared: {cols}")
diff_e = {k: (ea.get(k, 0), eb.get(k, 0)) for k in set(ea) | set(eb) if ea.get(k, 0) != eb.get(k, 0)}
print(f"event types {a.name}: {len(ea)}, {b.name}: {len(eb)}; differing counts: {diff_e or 'none'}")
diff_w = [k for k in set(wa) | set(wb) if wa.get(k) != wb.get(k)]
print(f"windows {a.name}: {len(wa)}, {b.name}: {len(wb)}; differing status/reason: {len(diff_w)}")
for k in sorted(diff_w)[:10]:
    print("  ", k, wa.get(k), wb.get(k))
print("T48:", "SAME" if not diff_e and not diff_w else "DIFFERENT")
