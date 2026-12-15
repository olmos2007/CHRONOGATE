"""Render static scenarios and their actual sensor-removal reruns offline."""
from pathlib import Path
import tempfile
import json

from lab_cases import CASES, fixture, experiment

ROOT = Path(__file__).resolve().parents[1]


def build():
    summary = json.loads((ROOT / "results/lab_summary.json").read_bytes())
    data = {}
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / "recording.csv"
        for name in CASES:
            data[name] = {}
            for meter in (0, 1):
                for check in (0, 1):
                    fixture(p, name, meter=meter, check=check)
                    data[name][f"{meter}{check}"] = experiment(p)
            if data[name]["11"] != summary["demo"][name]:
                # Convert tuples in history to their JSON representation.
                if json.loads(json.dumps(data[name]["11"])) != summary["demo"][name]:
                    raise ValueError("refresh lab_benchmark.py results before rendering")
    page = (ROOT / "tools/lab_template.html").read_text(encoding="utf-8")
    (ROOT / "lab.html").write_text(page.replace("__DATA__", json.dumps(data, allow_nan=False))
                                  .replace("__REPLAY__", json.dumps(summary["replay"])), encoding="utf-8")


if __name__ == "__main__":
    build()

