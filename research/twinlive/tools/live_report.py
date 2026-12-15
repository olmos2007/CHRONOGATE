"""Render a file-only viewer from actually captured decisions and field metrics."""
from pathlib import Path
import json
import html
from collections import Counter

ROOT = Path(__file__).resolve().parents[1]


def load(path):
    return json.loads((ROOT / path).read_bytes())


def main():
    live = load("results/live_summary.json")
    six = load("results/six.json")["cases"]
    ground = load("field/additional/results.json")["engines"]
    forecast = load("field/causal.json")["engines"]
    timelines = {k: v["evaluated"] for k,v in live["captured"].items()}
    template = (ROOT/"tools/live_view.html").read_text(encoding="utf-8")
    def row(*items):
        return "<tr>"+"".join("<td>"+html.escape(str(v))+"</td>" for v in items)+"</tr>"
    stats = []
    for k, v in live["captured"].items():
        stats.append(row("Потеря 4%" if k=="loss" else "Сбой трёх каналов",
                         v["rows"], v["p99_compute_ms"], v["max_compute_ms"], v["host_compute_over_50ms"]))
    vals = []
    for metric in ("synthetic_reference","frozen_local_ridge","previous_available"):
        label = {"synthetic_reference":"Симулятор", "frozen_local_ridge":"Регрессия по N1 и N2",
                 "previous_available":"Последний отсчёт"}[metric]
        vals.append(row(label, *(v[metric][key] for v in ground
                                for key in ("flow_mae_kg_h","egt_mae_c"))))
    total = sum(x["evaluated"] for x in forecast)
    status = {"no_inventory":"Нет второго измерения", "separate":"Отдельное измерение",
              "shared_default":"Общая ошибка, без доверия",
              "shared_trusted":"Общая ошибка, доверие включено ошибочно"}
    stress = []
    for k, label in status.items():
        cases = [x for x in live["stress"] if x["scenario"]==k]
        counts = Counter(x["final"] for x in cases)
        stress.append(row(label,len(cases),sum(x["first_supported"] is not None for x in cases),
                          ", ".join(counts)))
    page = template.replace("__TIMELINES__",json.dumps(timelines, allow_nan=False))
    for k,v in {"__STATS__":"".join(stats),"__FIELD__":"".join(vals),"__STRESS__":"".join(stress),
                "__PAIRS__":total,"__WITHHELD__":len(six["loss"]["withheld"]),
                "__PASS__":six["loss"]["by_verdict"]["PASS"]}.items():
        page = page.replace(k,str(v))
    (ROOT/"live.html").write_text(page, encoding="utf8")


if __name__ == "__main__":
    main()

