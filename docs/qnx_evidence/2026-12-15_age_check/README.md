# Age-consistency check on QNX, 2026-12-15

QNX 8.0 x86_64 in QEMU 11.1 (TCG), SDP 8.0.6. Code: branch `claude/cg-202-drift`, commit `bd3e8ba` (the core
change and the benchmark); described in [docs/age_check.md](../../age_check.md).

| Path | What |
|---|---|
| `build.log` | `make -C qnx clean all tests` (qcc, gcc_ntox86_64, `-Wall -Wextra -Wshadow`): no warnings, no errors. Local paths replaced by `<checkout>` / `<sdp>` |
| `unit_run1/` | `scripts/run_unit_qnx.sh`, first run: 21 of 22. `test_async_log` (not touched by this change) exited 1 and its captured output is empty; run alone right after, it passed ("async logging checks passed"). Kept as recorded |
| `unit_run2/` | the same suite again: **22 of 22** (`test_core` includes the new `test_age_consistency`) |
| `calib.conf`, `calibration.txt` | the held-out calibration (seed 43) that fixed B5's `age_band` per source before any trial ran with the check |
| `runs_b5/<trial>/` | `cg_host_sim` (built with qcc from `bd3e8ba`) on the ten benchmark recordings with `b5.conf` (corpus config + `age_band`); `cg_runcheck --host` accepted all ten |
| `bench.txt`, `bench.json` | `bench.py corpus/v1 --runs ../2026-12-15_temporal_baselines/runs --runs-b5 runs_b5`: B0-B5 |

**B4 with the new code is unchanged.** The same recordings run with the unchanged corpus config (check off) by the
binaries of `bd3e8ba` gave `windows.csv` and `events.csv` byte-identical to `../2026-12-15_temporal_baselines/runs`
(20 of 20 files), so B4 is scored from those runs.

The `source_rev` line of both unit summaries is the deploy directory's `SOURCE_REV` file (`68149533`, the other
binaries there); the test binaries themselves were built from `bd3e8ba` (`build.log`).

CI re-runs the benchmark with the Linux build and requires these B0-B5 scores (`temporal_baselines` test).
