"""Independent exhaustive integer-time checks. No native binary required."""
from itertools import combinations_with_replacement, product
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))
import analyze_run as ar

def streaming(intervals):
    low, high = intervals[0]
    upper = 0
    for left, right in intervals[1:]:
        upper = max(upper, right-low, high-left)
        low, high = min(low,left), max(high,right)
    return max(0,max(a for a,b in intervals)-min(b for a,b in intervals)),upper

def main():
    intervals = list(combinations_with_replacement(range(5),2))
    count = 0
    for n in (1,2,3,4):
        for group in product(intervals,repeat=n):
            spans = [max(p)-min(p) for p in product(*(range(a,b+1) for a,b in group))]
            assert streaming(group) == (min(spans),max(spans)),group
            count += 1
    # V3.3: the local assessment is the window verdict (status x evidence), see docs/protocol.md
    cases = 0
    for status in ar.WINDOW_STATUSES:
        for evidence in ("COMPLETE", "PARTIAL", "UNKNOWN"):
            result = ar.window_verdict(status, evidence)
            expected = "INDETERMINATE" if evidence != "COMPLETE" else {
                "OK": "PASS", "SKEW_EXCEEDED": "FAIL"}.get(status, "INDETERMINATE")
            assert result == expected
            cases += 1
    print(count, "interval groups and", cases, "verdict cases passed (Python only)")

if __name__ == "__main__":
    main()
