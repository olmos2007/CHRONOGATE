# Temporal baselines on QNX, 2026-12-15 (CG-201, reduced)

QNX 8.0 x86_64 in QEMU 11.1 (TCG), SDP 8.0.6. `cg_host_sim` and `cg_runcheck` built from `main` at `eb35014` with
`qcc -Vgcc_ntox86_64 -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra` (the cg_core sources of
CMakeLists.txt; no warnings). Recordings from `benchmarks/temporal_baselines/bench.py corpus/v1 --emit`;
the five corpus trials are identical to `tools/corpus.py apply` (base: SHA-256 as in the manifest).

| Path | What |
|---|---|
| `runs/<trial>/` | the QNX run of each recording: `windows.csv`, `events.csv`, `server_summary.json`, `manifest.json`; `cg_runcheck --host` accepted all ten |
| `bench.txt`, `bench.json` | `bench.py corpus/v1 --runs runs`: B0–B3 computed on the host, B4 from these runs |

Results and their limits: [benchmarks/temporal_baselines/README.md](../../../benchmarks/temporal_baselines/README.md).
CI re-runs the benchmark with the Linux build of `cg_host_sim` and requires the same scores (`temporal_baselines` test).
