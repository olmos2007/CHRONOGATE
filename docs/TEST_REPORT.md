# Full test pass and analysis (2026-12-13)

One pass over everything that can be run today: the Linux host matrix and the QNX 8.0 target in QEMU, all scenarios including the avionics demonstrations. This page says what passed, what did not, why, and what a reviewer should keep in mind. It does not replace `docs/CLAIMS.md`; every number here comes from a file in the evidence folder named below.

**Bottom line.** Nothing failed. Every host test passed in all three configurations, and on the QNX target every run completed, sealed and verified. All episodes, use cases and avionics checks gave the host's verdicts, with one documented exception: in the vibration use case the emulator cannot deliver 37,810 frames per second in time, so one event count (`AGE_EXCEEDED`) differs while every window verdict matches. All QNX results come from software emulation (QEMU TCG). None of them is a real-time or hardware result.

| Area | Where | Result |
|---|---|---|
| Host, Debug + ASan + UBSan, all tests including the slow ones | Linux CI | **66 of 66 pass** |
| Host, Release | Linux CI | **60 of 60 pass** |
| Host, clang | Linux CI | **60 of 60 pass** |
| Monitor and Intelligence stress agreement (`dual.yml`) | Linux CI | pass |
| QNX build (monitor, client, tools, tests, arbiter) | SDP 8.0, qcc 12.2.0 | **0 warnings, 0 errors** |
| QNX unit tests | QEMU target | **19 of 19 pass** |
| Arbiter unit test | QEMU target | **317 of 317 checks** |
| Arbiter resource manager vs line process vs reference model | QEMU target, host check | **30,001 frames, byte-identical, 0 mismatches** |
| Episodes and use cases (6 runs) | QEMU target, host check | all COMPLETE and sealed; **5 AS EXPECTED**; vibration: same verdicts, `AGE_EXCEEDED` count DIFFERS |
| T45a normal run | QEMU target, host check | VERIFIED; exactly one anomaly class (`CLOCK_DOMAIN_UNKNOWN`) |
| T45b fault runs d1, d2 | QEMU target, host check | VERIFIED; **7 of 7 faults** matched in each |
| T48 repeat (d1 vs d2) | host check | 100 of 100 windows identical; same 17 event types with the same counts |
| Avionics monitor runs (autopilot, twin) | QEMU target, host check | COMPLETE, VERIFIED; verdict counts **equal to the host reference** |
| Avionics end to end (QNX monitor verdicts + QNX arbiter process) | QEMU target + host physics | **AS EXPECTED, including the strict host counts**; every figure equal to the host's |

## 1. What was run

**Source.** Commit `8483fd5`, the head of PR 4. Its tree is identical to `main` at `8895097`, where PR 4 was merged: the avionics of PR 3, the use cases of PR 2 and the QNX fixes. The host-side tools used for the avionics end-to-end step are that commit plus the two small tool changes added with this report (section 6).

**Host.** GitHub Actions run [49148979239](https://github.com/olmos2007/CHRONOGATE/actions/runs/49148979239) (`chronogate.yml`, ubuntu-24.04, CMake 3.31.6), which runs `ci/host_ci.sh`: Debug with AddressSanitizer and UndefinedBehaviorSanitizer (halt on the first diagnostic) over all 66 tests including the 6 labelled slow; then Release and clang over the 60 others. z3 was installed, so the SMT tests (`arbiter_smt`, `lifecycle_smt`) ran rather than skipped. The compiler printed no warnings; the only warnings in the log are deprecation notices from the runner's own Node.js upload step. `dual.yml` (Monitor and Intelligence stress agreement) passed on the same branch.

**Target.** QNX 8.0 x86_64 (`QNX chronogate 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`) in QEMU 11.1.0 on Windows 11, software emulation (TCG), 2 vCPUs, 1 GiB. A clean build of `qnx/` and `qnx/cg_arbiter/` with SDP 8.0.6, then one script on the target ran, in order, the unit tests, the arbiter unit test and target check, the six episodes and use cases, the gate runs n1 (`normal.conf`), d1 and d2 (`demo.conf`), and the avionics monitor runs (`autopilot.conf`, `twin.conf`). The whole target pass took 3 min 45 s (18:48:50 to 18:52:35 UTC). Every run was then copied back, sealed with `tools/run_receipt.py`, and checked on the host with `check_episode.py`, `analyze_run.py`, `run_diff.py` and the avionics tools.

**Evidence.** [`qnx_evidence/2026-12-13_full_pass/`](qnx_evidence/2026-12-13_full_pass/): `full_run.log` (the target's log), `build.log`, `build_arbiter.log`, `unit/`, `arbiter/`, `episodes/`, `gate/`, `avionics/`, `avionics_sim/`, `host_checks.txt` and `host_ci/` (the full CI log). Stored byte for byte (`-text`), so the receipts verify after checkout. The arbiter's `host.out` and `rm.out` are not stored again: their SHA-256 (`96688890…aeceab`) is the same as the files of the first run in `qnx_evidence/2026-12-13_qemu_x86_64/arbiter/`.

## 2. Results on the QNX target

### Episodes and use cases

| Run | PASS / FAIL / INDET | Host reference | `AGE_EXCEEDED` | `check_episode` |
|---|---|---|---|---|
| `normal` | 100 / 0 / 0 | 100 / 0 / 0 | 0 | AS EXPECTED |
| `clock_offset` | 80 / 20 / 0 | 80 / 20 / 0 | 0 | AS EXPECTED |
| `lost_candidate` | 80 / 0 / 17 | 80 / 0 / 17 | 2,468 | AS EXPECTED |
| `distributed_nodes` | 119 / 0 / 41 | 119 / 0 / 41 | 0 | AS EXPECTED |
| `vibration` | 47 / 0 / 3 | 47 / 0 / 3 | 37,809 (host 128) | DIFFERS on that count only |
| `microgrid` | 70 / 10 / 40 | 70 / 10 / 40 | 0 | AS EXPECTED |

All six receipts were written and then verified as CONSISTENT, and each run has a self-contained HTML report.

### Gate runs

| Run | Result | IPC round trip p50 / p99 / max (emulated) |
|---|---|---|
| n1 `normal.conf` | VERIFIED, 100 PASS, only `CLOCK_DOMAIN_UNKNOWN` (the camera clock, explained by the configuration), no unattributed anomaly | 0.61 / 1.65 / 8.0 ms |
| d1 `demo.conf` | VERIFIED, 91 PASS / 1 FAIL / 8 INDET, 7 of 7 faults matched | 0.63 / 1.89 / 8.7 ms |
| d2 `demo.conf` | VERIFIED, 91 PASS / 1 FAIL / 8 INDET, 7 of 7 faults matched | 0.60 / 1.64 / 7.2 ms |

T48: all 100 windows of d1 and d2 have the same status, close reason, evidence, verdict and flags, and the 17 event types have the same counts. In the first QEMU run one timing-dependent count still differed (`AGE_EXCEEDED` 1 vs 3); here it is 1 and 1.

### Avionics

The two avionics scenarios ran through the real QNX monitor (`cg_monitor` + `cg_replay` over native message passing). Then `tools/avionics_sim.py --mode qnx` flew the autopilot mission and ran the engine twin on those sealed QNX runs. For each control frame it asked the **QNX build of the arbiter process, running on the target**, for a decision, in lock-step over ssh (`tools/arbiter_over_ssh.py`). The physics and the checks ran on the host.

| Check (`tools/check_avionics.py --strict-counts`) | QNX | Host reference |
|---|---|---|
| lane verdicts, autopilot | A: 999 PASS / 501 INDET; B: 1,450 PASS / 49 FAIL / 1 INDET | same |
| twin verdicts | 1,040 PASS / 160 INDET | same |
| with verdicts: max angle of attack, max load | 11.14°, 2.18 g (never above 12° or 2.5 g) | same |
| lane used only with a PASS verdict | 0 frames otherwise | same |
| lane B after the ADC_1 loss / fallback after the ADC_2 clock fault / lane A again after ADC_1 returns | 59 / 49 / 539 ms | same |
| without evidence (latest values called PASS) | 17.8°, 0.68 s above 15° | same |
| without arbiter | above 2.5 g at 3.175 s, above 15° at 3.385 s (during E1) | same |
| engine twin | latest-value twin false-alarms at 12.1 s; gated twin finds the degradation 4.55 s after onset, no false alarm | same |
| arbiter protocol errors | 0 | 0 |

The latencies in this table are in scenario time: they follow from which windows closed, when the closing sample arrived in the scenario, and with which verdict. They are equal to the host's because the verdicts are equal. They are not latency measurements of QNX.

### Arbiter resource manager

The arbiter's own unit test passed 317 of 317 checks on the target. `qnx/cg_arbiter/target_check.sh` fed the same 30,001 frames (572 of them malformed on purpose) to the line process and to the resource manager at `/dev/cg_arbiter_check` (devctl STEP). The two answers were byte for byte identical, and both match the independent Python reference model with 0 mismatches. The result is the same as in the first run. (The first attempt in this pass stopped at once because the pass script had exported `BIN` for the monitor binaries; with `BIN=.` it passed. The note is in `full_run.log`.)

## 3. What did not match, and why

1. **Vibration: 37,809 `AGE_EXCEEDED` events instead of 128.** The scenario sends 37,810 frames in one second, one IPC round trip each. Under emulation a round trip takes about 0.6 ms, so the run takes about 21 s for one second of data, and every frame arrives later than its 5 ms `max_age`. The monitor reports exactly that. Window verdicts are judged on capture times, so they equal the host's. `check_episode` pins this count for vibration and so reports DIFFERS, as it should. In an earlier run on a slower moment of the same emulator, the client hit its run deadline and the run was INCOMPLETE with no verdict (`qnx_evidence/2026-12-13_qemu_x86_64/first_attempts/`). It never turns into a false PASS. The loss ledger also moves a little with arrival timing: 28,275 RETENTION removals in this pass (the number documented for the host run), 28,226 in the first QEMU run. No window carries a LOSS flag in either. *Update 2026-12-14:* with catch-up batching (`qnx_qemu_run.md`, "Catch-up batching") the same 37,810 frames go in 1,186 messages instead of 37,810, the run is 9 s shorter and the frames arrive 2.5 times younger at the median, but the count stays 37,809: the monitor's log I/O, not the IPC, is now what emulation cannot carry.
2. **`lost_candidate`: 2,468 `AGE_EXCEEDED` events** (2,813 in the first run, 0 on the host). The cause is the same (10,601 frames). Its expected file does not pin that count, so it is AS EXPECTED. All window verdicts and flags match.
3. **`run_diff d1 d2` exits 1 ("92 differ").** The totals are equal. The differences are skew values that move by fractions of a microsecond, because each run is rebased on the target's own monotonic clock. `run_diff` reports any measured difference, and its cause field names the timing (IMPLEMENTATION, not CONFIGURATION or INPUT). The T48 comparison of statuses, reasons, verdicts and flags is identical.
4. **`analyze_run` on the autopilot run: "faults matched 1/2".** The unmatched fault is the 1 s clock skew on ADC_2, a group member. The monitor caught it: 49 windows are `SKEW_EXCEEDED` (FAIL), all in the fault's span, and the arbiter falls back within 49 ms. `analyze_run`'s provisional attribution keys a window event to the window's reference sample (here FCC_B), not to the member whose clock is wrong, so it lists the 49 events as secondary instead of primary. This is a limit of the offline attribution heuristic, and it does not depend on the platform. The same rule gives 7/7 on `demo.conf`, where the skewed source is the reference.
5. **Log drain over its 5 ms budget a few times** (once in d1, five times in the autopilot run, three times in the twin run, at most 20.9 ms). Under emulation the drain thread is starved now and then. Every case is counted in the server summary, and no log record was dropped (`log_events_dropped` and `log_batches_dropped` are 0 in every run).
6. **Update 2026-12-14: a dropped batch in `lost_candidate`.** A later pass with catch-up batching had one run INCOMPLETE: a batch was given up after its 20 BUSY retries, because 20 retries with a fixed 1 ms pause wait about 20 ms and the monitor frees space on its 50 ms tick. The retry pause now doubles up to the tick (`qnx_qemu_run.md`, "Hardening"), and ten alternating runs with and without it were all COMPLETE. The same pass saw `distributed_nodes` abort 6 windows at the node's restart instead of 5, a count that depends on how many windows are still open when the restart arrives; the window verdicts were unchanged.

## 4. Risks a reviewer should know about

* **No hardware, no real-time claim.** Every QNX number comes from QEMU with software emulation on a laptop. Round-trip and handler times show the emulator, not QNX. The project claims functional behaviour on QNX (same verdicts, sealed and verified runs), not timing. With KVM, WHPX or a board, the vibration count should match the host's, but that has not been run.
* **Run-to-run variance under emulation.** A slower host or a busy machine can make the vibration run INCOMPLETE (deadline) or change the `AGE_EXCEEDED` counts of the high-rate runs. A reviewer who reproduces this may see a different count. The monitor's answer stays honest: INCOMPLETE or AGE_EXCEEDED, never a false PASS.
* **Reproducing the QNX part needs a QNX SDP.** The SDP is licensed to one person and stays on that machine, and the QEMU image contains SDP binaries, so neither is in the repository. A reviewer needs their own SDP (QNX offers a free non-commercial licence) or must rely on the sealed runs and receipts here. The receipts are consistency receipts, not signatures: they show that the run directory has not changed since it was sealed. Signed receipts exist as a tool (`tools/receipt_sign.py`) but were not used here.
* **The arbiter is driven offline in the avionics demo.** The QNX arbiter process makes the decisions, but the closed loop is driven by the host simulator from a recorded run, one frame at a time over ssh, and the verdicts reach the arbiter through the request, not from the monitor directly (as `docs/avionics.md` says). The resource-manager path (`/dev/cg_arbiter`) is checked separately and is byte-identical. No WCET, no actuator path, no partitioning.
* **Synthetic data.** All scenarios, the corpus and the avionics physics are synthetic and marked so. Nothing here was recorded from real sensors, aircraft or engines.
* **Gaps in the target gates.** The day-1 probe step 3.4 (config digest refusal) and the multi-hour soak (`soak.yml`) were not run in this pass. Qnet is described, not claimed: every run is on one node.
* **Windows as the QNX build host.** Two host-side fixes were needed (`cmp` in the Makefile, directory fsync in `run_receipt.py`). The QNX build on a Linux host was not repeated in this pass.

## 5. Reproduce

Host: `sh ci/host_ci.sh` on Linux with CMake, gcc and clang (`python3 -m pip install z3-solver highspy numpy cryptography ripser mcap` for the optional tests), or run `chronogate.yml` from the Actions tab.

Target: build and boot as in `docs/qnx_qemu_run.md`. Copy `qnx/build/gcc_ntox86_64/`, `config/` and `scripts/` (LF line endings) to `/data/cg`, and the arbiter binaries with the bundle of `scripts/arbiter_target_bundle.sh` to `/data/cg/arb`. Then run `scripts/run_unit_qnx.sh`, `scripts/run_episodes_qnx.sh`, `scripts/run_qnx.sh` for n1, d1, d2, `autopilot` and `twin`, and `target_check.sh` in `arb/`. Back on the host, seal and check each run as `docs/episodes.md` describes. For the avionics end to end:

```sh
CG_SSH_TARGET=qnx python3 tools/avionics_sim.py autopilot RUNS/autopilot --mode qnx \
    --arbiter tools/arbiter_over_ssh.py --arbiter-config /data/cg/arb/arbiter.conf -o autopilot.json
python3 tools/avionics_sim.py twin RUNS/twin --mode qnx -o twin.json
python3 tools/check_avionics.py --autopilot autopilot.json --twin twin.json --lane-counts lane_counts.json --strict-counts
```

(`lane_counts.json` is built from `RUNS/autopilot/windows.csv` as in `scripts/avionics.sh`.)

## 6. Changes that come with this report

* `tools/avionics_sim.py`: `--mode host|qnx` (default `host`), so the demonstrations can read a run made on the target. Before, they could only read host runs.
* `tools/arbiter_over_ssh.py` (new): a stand-in for the arbiter process that runs the target's own `cg_arbiter_host` over ssh with the same lock-step protocol; `tools/arbiter_client.py` starts a `.py` arbiter with the current interpreter.
* `docs/qnx_evidence/2026-12-13_full_pass/`: the evidence of this pass.
