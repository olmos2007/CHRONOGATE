# TwinLive research package reproduced on QNX, 2026-12-15

QNX 8.0.0 x86_64 in QEMU (TCG), SDP 8.0. What was checked is the package in
[research/twinlive](../../../research/twinlive/INTEGRATION.md). It is an engine digital twin with live analysis of
QNX streams, built in a separate workstream. It is experimental and outside CTest, and no product claim rests on it.

## 1. The package's QNX generator

`research/twinlive/native/twin_source.c` was built here with the SDP:

```text
qcc -Vgcc_ntox86_64 -D_QNX_SOURCE -std=c11 -O2 -Wall -Wextra -Werror -Wshadow twin_source.c -o <results>/twin_source -lm
```

The build gave no warnings.

| | SHA-256 | Delivered |
|---|---|---|
| `twin_source.c` | `c58dce15fd44157967eae349f849efac065cc9d3385dbc51f4cda2976c6009ea` | same |
| `twin_source` (QNX ELF, not committed) | `72ad2526e10e1de47803f81b48028e25d1e7b497b38a9143b13afba1594e0757` | same: the delivered binary is reproduced bit for bit |

On the target, `sh native/collect.sh runs ./twin_source` exited 0. This produced 12 CSV streams and 13 logs (hashes in
`native_runs.sha256`). They were compared with the delivered QNX record `research/twinlive/example/qnx_live`:

- All 12 CSV files are byte-identical.
- Every log is identical except `paced.log`, the one real-time run. It differs only in its measured start
  lateness: `max_start_late_ns=2278304` here against `16305743` delivered. Both have `late_frames_50ms=0`.

`python research/twinlive/native/verify_native.py <results>/runs --strict` reported
`OK runs=12 rows=4427 summaries=12 matched_pairs=6`.

## 2. The six-source CHRONOGATE run

The delivered run `research/twinlive/example/six` was repeated with the monitor of this repository. The scenario is
`native/six.conf`: six sources at 20 Hz on one clock for 20 s. The command was the package's own:

```text
RUNS=/data/cg/twinlive/runs_six MONITOR_ARGS='--coalesce-log --profile' sh scripts/run_qnx.sh six_repro twinlive/six.conf
```

The binaries are `cg_monitor`, `cg_replay` and `cg_runcheck` (`monitor_binaries.sha256`). They were built from main
`120a47d`: a rebuild with `make -C qnx clean all tests` gave the same three hashes.

| | Delivered (`example/six`) | Here (`six_repro/`) |
|---|---|---|
| status | COMPLETE; replay, monitor and runcheck exit 0 | the same |
| `scenario.csv`, `config.conf` | | byte-identical to the delivered ones |
| frames accepted / rejected | 2,401 / 0 | 2,401 / 0 |
| anomalies (monitor) | 13 | 13 |
| windows | 396 PASS, 5 INDETERMINATE | **396 PASS, 5 INDETERMINATE** |
| the 5 INDETERMINATE: windows 300-304, where the scenario drops source 6 (`[fault 1]`) | 3 close on TIMEOUT, 2 as READY | 4 TIMEOUT, 1 READY |
| `tools/analyze_run.py --mode qnx` | | VERIFIED (`analyze_run.txt`) |

The verdicts are the same. Two things differ, and both depend on timing under emulation. One is whether those
five windows close on TIMEOUT or as READY. The other is the batching: 2,038 batches here, 1,212 delivered. Neither
changes a verdict.
