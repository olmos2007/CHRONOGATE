# Target pass with catch-up batching, 2026-12-14

QNX 8.0 x86_64 in QEMU 11.1 (software emulation, TCG, 2 vCPUs), on the same Windows laptop and image as
`../2026-12-13_qemu_x86_64/`. Built with QNX SDP 8.0 (qcc 12.2.0, no warnings) from commit `901d1ab`;
the branch was then rebased on `main` without any change to the sources that run on the target
(`git diff 901d1ab e75a1d1 -- core include qnx replay simulator scripts config` is empty).
The target clock in the logs is behind the real time (the guest was paused while the laptop slept).

| Path | What |
|---|---|
| `full_run.log` | the pass: unit tests, the vibration A/B run without catch-up, arbiter unit test and target check, six episodes, n1/d1/d2, autopilot, twin |
| `host_checks.txt` | back on the host: receipts written and verified, `check_episode`, `analyze_run`, `run_diff`, T48 compare, arbiter output against the reference model |
| `unit/` | the 19 target unit tests (`test_scenario` with the new catch-up and window tests) |
| `episodes/` | the six episode run directories, complete and sealed, with their receipts |
| `ab/vibration_no_catch_up/` | the same vibration scenario with `--no-catch-up` in the same pass (INCOMPLETE at its run deadline while the host was busy); `events.csv` and `scenario.csv` left out (12 MB) |
| `gate/` | n1, d1, d2: complete run directories, receipts, `cg_runcheck --verify` output |
| `avionics/` | autopilot and twin: summaries, windows and verify output only (the full directories behave as in `../2026-12-13_full_pass/`) |
| `arbiter/` | `test_arbiter` (317 of 317) and `target_check.sh` (30,001 frames, line process and resource manager identical) |
| `compare_runs.py` | the comparison table of `docs/qnx_qemu_run.md`, "Catch-up batching": `py -3 compare_runs.py LABEL=RUN_DIR ...` |

The first pass with catch-up and without the backpressure window (`lost_candidate` INCOMPLETE: 534 BUSY
32-frame batches, 6 dropped) is described in `docs/qnx_qemu_run.md`; it is not kept here.
