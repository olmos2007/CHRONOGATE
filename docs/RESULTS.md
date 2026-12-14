# CHRONOGATE test results

This page collects every result in one place, with the environment it came from and where its evidence is
stored. Each result has one of four statuses (as in [CLAIMS.md](CLAIMS.md)):

| Status | Meaning |
|---|---|
| **HOST** | automated tests on Linux (gcc with AddressSanitizer and UBSan, Release, clang) |
| **FORMAL** | also checked by an SMT model, an exact solver or an exhaustive / brute-force oracle |
| **QEMU** | run on QNX 8.0 x86_64 in QEMU with software emulation (TCG): functional results only, no real-time figures |
| **TARGET-PENDING** | the code exists, the QNX result does not |

A second, complete pass on host and target (clean rebuild, every run again, the avionics scenarios on QNX), with
an analysis of each difference and the risks a reviewer should know, is in [TEST_REPORT.md](TEST_REPORT.md).

Summary as of 13 December 2026:

| Area | Result | Status |
|---|---|---|
| Host CTest suite | 66/66 with gcc ASan+UBSan; 60/60 Release and 60/60 clang (6 slow tests run in the sanitizer pass only) | HOST |
| GitHub Actions on `main` | Linux regression and the monitor / Intelligence agreement workflow: both green | HOST |
| Formal checks | 7 areas, all passing (section 2) | FORMAL |
| QNX SDP 8.0 build | no errors, no warnings | QEMU |
| Unit tests on QNX 8.0 | 19/19 | QEMU |
| End-to-end gates on QNX 8.0 | T45a, T45b (7/7 faults), T48 (100/100 windows identical), day-1 probe | QEMU |
| Six scenarios on QNX 8.0 | 6/6 sealed and verified; window counts equal to the host; 5 exactly as expected, 1 with an emulator-caused extra event count | QEMU |
| Arbiter resource manager on QNX 8.0 | 317/317 checks; 30,001 frames byte-identical; 0 mismatches against the reference model | QEMU |
| Avionics scenarios on QNX 8.0 | QNX monitor runs with the host's verdict counts; QNX arbiter process gives every host figure | QEMU |
| Hardware, real-time timing, Qnet | not run | TARGET-PENDING |

## 1. Host test suite

**Run for this page.** `sh ci/host_ci.sh` on `main` at `f18df63` merged with the QNX run branch (pull request #4,
whose host-built sources are identical to its head `8483fd5`), 13 December 2026. Linux x86_64 cloud container,
4 CPUs, gcc 13.3.0, clang 18.1.3, CMake 3.28.3, Python 3.13 with `z3-solver` 5.5, `highspy`, `numpy`,
`cryptography` and `mcap` installed, so no formal test was skipped.

| Configuration | Tests | Result | Time |
|---|---|---|---|
| Debug, AddressSanitizer + UBSan (halt on first diagnostic, leak detection on) | all 66 | **66 passed, 0 failed** | 287 s, serial |
| Release, no sanitizers | 60 (the 6 tests labelled `slow` excluded) | **60 passed, 0 failed** | 116 s, serial |
| clang, Debug | 60 (`slow` excluded) | **60 passed, 0 failed** | 124 s, serial |

No compiler warnings in any of the three builds. Full log: [results/host_ci_2026-12-13.log](results/host_ci_2026-12-13.log).
`main` alone (`f18df63`, 65 tests: everything above except `usecases`) passed 65/65 with gcc ASan+UBSan in the same
environment ([results/ctest_main_f18df63_2026-12-13.log](results/ctest_main_f18df63_2026-12-13.log)). GitHub Actions on `main` at `f18df63`:
[Linux regression](https://github.com/olmos2007/chronogate/actions/runs/49148289422) and
[monitor / Intelligence agreement](https://github.com/olmos2007/chronogate/actions/runs/49148289461), both passed.
Earlier logs from 13 December are in [evidence/host_2026-12-13/](evidence/host_2026-12-13/).

What the 66 tests cover:

| Group | Tests | What they check |
|---|---|---|
| C unit tests (19, also run on QNX) | `protocol`, `sequence`, `clock`, `alignment`, `core`, `dispatch`, `config`, `scenario`, `time`, `client`, `summary`, `p1`, `swiss`, `budget`, `log`, `lifecycle`, `client_fsm`, `generation`, `split_fuzz` | wire ABI, counter wrap-around and restarts, clock mapping, window selection, the sample lifecycle rule, request ids, the client automaton, phase limits, the log ring; `split_fuzz` runs 3,000 batch-split scenarios |
| Arbiter unit test | `arbiter` | 317 checks: every rule, the float boundary, invariants over 200,000 random frames |
| End to end | `e2e_normal`, `e2e_demo`, `e2e_demo_batched`, `e2e_p0_01_*` (4), `e2e_p0_06_io_failure_devfull` | whole scenarios through `cg_host_sim`, judged by exit code, sanitizers and `cg_runcheck`: baseline has exactly 1 anomaly, the fault scenario a fixed set; malformed timestamps and a full disk must fail |
| Validators and evidence | `runcheck_negative`, `manifest_verify`, `analyze_run`, `analysis_budget`, `validator_parity`, `legacy_schema`, `run_receipt`, `receipt_sign`, `stream_verify`, `determinism` | damaged runs are refused; C and Python agree on 47 mutations; receipts are atomic and never overwritten; long runs verify in bounded memory (600 s run: 18 MB vs 215 MB peak RSS); identical inputs give identical runs |
| Supervisor scripts | `run_qnx_script`, `run_qnx_bench` | phases, timeouts, signals and PID-based cleanup of `scripts/run_qnx.sh` with stand-in programs |
| Core properties | `skew_bounds`, `alignment_oracle`, `lifecycle_reference`, `strict_pressure`, `resource_envelope`, `calib` | exact skew bounds, selection against an oracle, the ideal-model comparison, refusal under pressure, the retention envelope, interval calibration |
| Formal (SMT) | `skew_bounds_smt`, `lifecycle_smt`, `arbiter_smt` | section 2 |
| Intelligence | `intelligence`, `contracts`, `tfpg`, `early_warning`, `holdover` | contracts against brute force, failure propagation and restoration, early warning and holdover on synthetic data |
| Scenarios and demos | `episodes`, `usecases`, `avionics`, `arbiter_diff`, `arbiter_stream`, `corpus`, `run_diff`, `mcap_import`, `overhead`, `plot_metrics` | each scenario against results written in advance; arbiter against its reference model; synthetic corpus; ROS 2 / MCAP import |
| Research | `research_programs`, `research_g` | reduced smoke versions of the research experiments |

## 2. Formal checks

| Property | Method | Result | Test |
|---|---|---|---|
| The window skew upper bound `U = max over i≠j of (h_i − l_j)` is exact for the interval model | independent enumeration and a Z3 model | equal on every case | `skew_bounds`, `skew_bounds_smt` |
| One sample lifecycle rule; every unavoidable loss lands in the bounded ledger | SMT model of the drop rule; ideal reference model with unbounded memory | UNSAT (no counterexample) up to 4 windows × 4 samples under any closing schedule; the older V3.2 rule is SAT and its counterexample replays in C; 1,000 random cases equal the ideal model | `lifecycle_smt`, `lifecycle_reference` |
| A window without LOSS / CONTRACT flags equals the ideal result | reference model + batch-split fuzzing | 0 unexplained differences in 3,000 scenarios | `lifecycle_reference`, `split_fuzz` |
| Clock calibration interval contains the true capture time when the declared bounds hold | exact linear programme | sound on 300 traces, within 4 ns of the exact LP | `calib` |
| Temporal contracts (bounded MTL, Kleene logic) are exact; offline and online evaluation agree | per-nanosecond brute force, prefix monotonicity | 3,000 cases agree | `contracts` |
| Failure hypotheses: interval relaxation is sound, SMT decides exactly; restoration plan (MILP) is optimal | random graphs, exhaustive search | 400 random graphs; MILP equals exhaustive search | `tfpg` |
| Command arbiter: box, fallback, trust, non-interference, AoA / speed / bank / exposure / rate rules, dwells | Z3 over every state satisfying the invariant and every input in the C types' ranges, 5 envelopes, vacuity checks | **92 of 92 properties proved** | `arbiter_smt` |

The arbiter proofs are about its reference model (`tools/arbiter_model.py`). The C code is tied to that model by
differential tests (`arbiter_diff`: 60,000 frames from 200 seeded sequences; `arbiter_stream`: 30,001 frames),
with 0 mismatches. They are not a proof of the C code itself.

## 3. QNX 8.0 target run (QEMU)

Full record: [qnx_qemu_run.md](qnx_qemu_run.md). Evidence: [`qnx_evidence/2026-12-13_qemu_x86_64/`](qnx_evidence/2026-12-13_qemu_x86_64/).

| Item | Value |
|---|---|
| SDP | QNX Software Development Platform 8.0.6, non-commercial licence, Windows 11 build host |
| Compiler | `qcc -Vgcc_ntox86_64`, GCC 12.2.0 |
| Target | `QNX chronogate 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64`, image built with `mkqnximage --type=qemu --arch=x86_64` |
| Emulator | QEMU 11.1.0, `-accel tcg,thread=multi -smp 2 -cpu max -m 1G` (no hardware acceleration) |
| Source | `d3d7710` for the monitor run, `64659d1` for the arbiter |

| Step ([target_validation.md](target_validation.md)) | Result | Evidence |
|---|---|---|
| Build (T41) | `make -C qnx clean all tests`: no errors, **no warnings** | `build.log` |
| Unit tests on the target (T41) | **19 of 19 pass** | `unit/summary.txt` |
| Day-1 probe (T27) | `name_attach` works as root without extra abilities; `name_open` connects; no `_IO_CONNECT` probe line, so `ACCEPT_IO_CONNECT` stays 0 | `gate/n1/monitor.out`, `final_run.log` |
| T45a `normal.conf` | COMPLETE, `cg_runcheck --verify` VERIFIED, exactly **1** anomaly (the camera on an unknown clock, as designed) | `gate/n1/` |
| T45b `demo.conf` | COMPLETE, VERIFIED, **7 of 7** injected faults found | `gate/d1/` |
| T48 repeat of `demo.conf` | **100 of 100** windows with the same status, close reason, evidence, verdict and flags; the same 17 event types; one timing-dependent count differs (`AGE_EXCEEDED` 1 vs 3) | `gate/run_diff_d1_d2.txt` |
| Arbiter unit test on the target | **317 of 317** checks | `arbiter/test_arbiter.out` |
| Arbiter as `/dev/cg_arbiter_check` vs line process | 30,001 frames (572 malformed on purpose): outputs **byte-identical**, and both have **0 mismatches** against the independent reference model | `arbiter/summary.txt` |

### Scenarios on the target

Run with `scripts/run_episodes_qnx.sh` on the target, then sealed and checked on the host with
`tools/run_receipt.py` (receipt written and verified: CONSISTENT), `tools/check_episode.py` and `tools/run_report.py`.
Each run has a receipt and a self-contained HTML report next to it in `qnx_evidence/.../episodes/`.

| Scenario | What goes wrong | Run | PASS / FAIL / INDETERMINATE on QNX | Host reference | Check |
|---|---|---|---|---|---|
| `normal` | nothing | COMPLETE | 100 / 0 / 0 | 100 / 0 / 0 | AS EXPECTED |
| `clock_offset` | GPS (the reference) stamps frames 20–39 25 ms late, a clock error the configuration does not know | COMPLETE | 80 / 20 / 0 | 80 / 20 / 0 | AS EXPECTED |
| `lost_candidate` | 1 kHz IMU against a 256-slot buffer; GPS frames 30–49 held 400 ms in transport | COMPLETE | 80 / 0 / 17 | 80 / 0 / 17 | AS EXPECTED |
| `distributed_nodes` | three nodes on their own clocks; one leaves for 2 s and returns rebooted (generation 2) | COMPLETE | 119 / 0 / 41 | 119 / 0 / 41 | AS EXPECTED |
| `vibration` | 25.6 kHz accelerometer and 12.8 kHz acoustic sensor, one frame per sample; 640-sample burst loss, 128 late samples | COMPLETE | 47 / 0 / 3 | 47 / 0 / 3 | DIFFERS: `AGE_EXCEEDED` 37,809, expected 128 |
| `microgrid` | grid loss at 2 s; the PV inverter loses time sync for 1 s | COMPLETE | 70 / 10 / 40 | 70 / 10 / 40 | AS EXPECTED |

**Why vibration differs.** (Since 2026-12-14 the client batches adaptively when it is late: 1,186 messages instead of 37,810 and frames 2.5 times younger, with the same count, because the monitor's log I/O is now the bottleneck under emulation; `docs/qnx_qemu_run.md`, "Catch-up batching".) The scenario sends 37,810 frames in one second with one IPC round trip per frame. Under
QEMU software emulation a round trip takes about 0.6 ms at the median, so the producer falls behind. It still
delivered every frame (in 19 s instead of 1 s), and the monitor correctly reported every frame as older than its
5 ms `max_age`. The window verdicts are judged on capture times, so they equal the host's. In an earlier, slower
attempt the producer hit its run deadline after 27,433 frames, and that run was INCOMPLETE with no verdict. In
neither case did a run that could not keep up turn into a clean PASS. A faithful run needs QEMU with KVM / WHPX
or a board.

### Defects found by the first target run (fixed)

1. `scripts/run_qnx.sh` never started the client: with `set -u`, QNX 8.0 `ksh` treats an empty `"$@"` as an unset
   parameter. Fixed with `${1+"$@"}`.
2. `cg_replay` still had its own send loop instead of the portable client automaton, so both validators refused
   every QNX run. It now runs `cg_client_run` through QNX adapters (`name_open`, `MsgSend` under `TimerTimeout`,
   `CLOCK_MONOTONIC`), the same automaton as the host simulator.
3. Windows build-host tools: no `cmp` in the SDP's host tools, and no directory `fsync` on Windows. Both handled.

The host tests could not catch the first two. That is why target runs are listed separately and never inferred
from host results.

### Timing under emulation (not QNX performance)

| Run | IPC round trip p50 / p99 / max | handler p50 / p99 | log drain max (budget 5 ms) |
|---|---|---|---|
| n1 `normal.conf` | 0.56 / 2.6 / 8.6 ms | 85 / 487 µs | 5.1 ms |
| d1 `demo.conf` | 0.61 / 3.3 / 12.2 ms | 91 / 836 µs | 6.9 ms |
| d2 `demo.conf` | 0.63 / 1.9 / 4.0 ms | 94 / 479 µs | 6.2 ms |

These come from software emulation on a loaded Windows PC. They show that the monitor measures and reports its
own overruns. They say nothing about QNX timing on hardware.

## 4. Scenario and demonstration results on the host

### Use cases (host, virtual time)

| Use case | What it shows |
|---|---|
| Distributed nodes | while node C is gone its windows are INDETERMINATE (36 incomplete, 5 aborted by the restart), never PASS; they PASS again on its new generation without restarting the monitor |
| Vibration | burst loss and late samples are located to the window, sensor and exact count; the memory bound is verified before the run; 47 windows PASS within 50 µs; host throughput 247,000 frames/s, 14.7 MB peak RSS |
| Microgrid | the lost grid feed makes every grid-sync window INDETERMINATE (missing PMU) while island balance stays decided; the inverter's loss of time sync is 10 proven FAILs naming `PV_INVERTER`, then PASS again |

### Avionics demonstrations (host, synthetic models)

| Configuration | Max angle of attack | Time above 15° | Max nz | Min airspeed |
|---|---|---|---|---|
| no arbiter | 25° (model limit) | from 3.385 s | 4.0 g | model leaves its valid range at 4.75 s |
| arbiter fed latest values, always called PASS | 17.8° | 0.68 s | 2.18 g | 34.0 m/s |
| arbiter fed CHRONOGATE verdicts | **11.14°** | **0 s** | 2.18 g | 39.3 m/s |

Lane reconfiguration in the gated run: lane B 59 ms after ADC_1 was lost, FALLBACK 49 ms after the ADC_2 clock
fault began, lane A again 539 ms after ADC_1 returned. A lane was used only when its verdict was PASS (0
exceptions in 1,500 frames). The blind fallback let airspeed drop below the 45 m/s protection line for 4.44 s;
a real system would need a better reversionary law.

Engine twin: a latest-value twin false-alarms at 12.1 s on a 500 ms transport delay; a twin fed only PASS windows
(1,040 of 1,200) has no false alarm and finds the real 4 % efficiency loss 4.55 s after onset.

On QNX 8.0 in QEMU the two avionics scenarios ran through the QNX monitor, and the arbiter decisions came from the
QNX build of the arbiter process on the target. Every figure above was the same, in scenario time
([TEST_REPORT.md](TEST_REPORT.md), section 2). Details and limits: [avionics.md](avionics.md).

### Research experiments (stage G)

Five isolated experiments with written criteria, fixed seeds, held-out data and significance tests
([research/RESULTS.md](../research/RESULTS.md)). Kept: mean + variance CUSUM early warning (finds a 0.5σ step under
spiky noise in 97 % of traces vs 69 % for the best baseline) and an RC thermal holdover estimator (median
maximum error 132 µs vs 394 µs). Not kept, reported as negative results: topological data analysis, an expert
router / mixture of experts, and a diffusion generator. None of them feeds the monitor's verdicts.

## 5. Linux performance figures (not QNX)

| Measurement | Result | Source |
|---|---|---|
| Ingest + tick per batch of 3 frames, 1,000,000 samples after 20,000 warm-up batches (GitHub runner, Release, 3 trials) | p50 511–521 ns, p99 0.84–1.19 µs, p99.9 1.15–2.0 µs, max 31 µs – 3.1 ms | [Actions run on `f18df63`](https://github.com/olmos2007/chronogate/actions/runs/49148289461) |
| Five-second soak, whole-process peak RSS | about 2 MB | same run |
| Endurance, 5.5 hours, one process, synthetic aligned input (core as of `f363690`, 10 December) | PASS: 19,800 s, 194,922,295,296 frames, 64,974,098,432 windows, largest gap between checkpoints 12.7 ms | [Actions run](https://github.com/olmos2007/chronogate/actions/runs/48587587589) |
| Recording overhead in the measured path (cloud container) | p50 unchanged within noise; p99 about 1 µs → 2 µs with the ring copy; no record lost when the ring is drained at least every 2,048 batches | [overhead_host.md](overhead_host.md) |

The endurance run predates the V3.3 core changes, so it is historical evidence for the design, not for the
current binary. Linux percentiles on a shared runner are not a worst-case bound, and they do not predict QNX.

## 6. Not yet done

| Gate | Status |
|---|---|
| Any run on QNX hardware, or in QEMU with hardware acceleration | TARGET-PENDING |
| Real-time figures: IPC latency, worst-case handler time, priority behaviour under load | TARGET-PENDING |
| Config-digest refusal on the target (step 3.4), fault-injection target gates | TARGET-PENDING ([target_validation.md](target_validation.md)) |
| Qnet: producers on other nodes | not implemented; the monitor attaches a local name |
| Arbiter reading verdicts straight from the monitor, owning the actuator path | not implemented |
| Certification of any kind | not claimed |
