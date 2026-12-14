# Target pass of the hardening changes, 2026-12-14

QNX 8.0 x86_64 in QEMU 11.1 (software emulation, TCG), the same laptop and image as the earlier passes.
Built with QNX SDP 8.0 (qcc 12.2.0, no warnings). The target clock in the logs is behind the real time
(the guest was paused while the laptop slept).

| Path | What |
|---|---|
| `bo_run.log` | first pass: unit tests, `lost_candidate` ten times alternating with the BUSY backoff (`lc_backoff_N`) and with the old fixed pause (`lc_fixed_N`, `--retry-sleep-max-us 0`), then the six episodes. Built from the working tree that was committed as `9931cf0` (`core/`, `include/` and `qnx/` identical; the commit only added the build entries of `wire_fuzz`) |
| `hu_run.log`, `unit/` | final unit pass from `93c0ae8`: 20 of 20, with `wire_fuzz` and the timed `log` test; `93c0ae8` changed only tests and one comment of `cg_monitor.c` against `9931cf0` |
| `warn/lc_fixed_warning/` | `cg_replay` with the old fixed pause warns that its retries wait 20 ms against group timeout + tick (350 ms) |
| `ab/` | the ten `lost_candidate` runs: summaries, `windows.csv`, `ipc.csv` (every attempt) and receipts |
| `episodes/` | the six episodes: summaries, `windows.csv` and receipts (`events.csv` left out) |
| `host_checks.txt` | back on the host: receipts written and verified, `check_episode`, `analyze_run` |
| `busy_ab.txt` | `busy.py` over each `ab/*/ipc.csv`: BUSY requests, attempts per batch, longest waits |
| `log_drain_compare.md` | `compare_runs.py`: log drain totals against the catch-up pass (`../2026-12-14_catch_up/`) |

`check_episode` reports DIFFERS twice, both on counts that depend on timing under emulation: vibration
`AGE_EXCEEDED` (37,810, as in every QEMU pass) and `distributed_nodes` `WINDOW_ABORTED` (6 instead of 5:
one more window was still open when the node's restart arrived). The window verdicts of every episode
are those of the host.
