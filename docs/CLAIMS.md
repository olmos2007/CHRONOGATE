# CHRONOGATE: what is claimed, and on what evidence

Every claim below names the test or log that backs it. "Host" means Linux (gcc ASan/UBSan, Release, clang). **QNX SDP 8.0: built (qcc 12.2.0, no warnings) and run on a QNX 8.0 x86_64 target in QEMU with software emulation (TCG) on 2026-12-13** (`docs/qnx_qemu_run.md`): 19/19 unit tests; all 6 episodes and use cases sealed with the host's window counts and every selected verdict as expected (vibration differs only in its `AGE_EXCEEDED` count, because the emulator cannot deliver 37,810 frames/s in time); `demo.conf` 7/7 faults; the avionics arbiter's resource manager answers 30,001 frames exactly like the host process and the reference model. Nothing has run on hardware or with hardware acceleration; QEMU timing is not real-time timing. The remaining gates are listed in `docs/target_validation.md` and are marked TARGET-PENDING here.

Status keys:
- **HOST**: verified by automated tests on Linux.
- **FORMAL**: also checked by an SMT model, an exact solver or an exhaustive/brute-force oracle.
- **QEMU**: verified on QNX 8.0 x86_64 in QEMU (software emulation); functional results only, no real-time figures.
- **TARGET-PENDING**: the code exists; the QNX result does not.

## What CHRONOGATE is

A temporal-integrity monitor for multi-sensor streams (observe-only), plus an offline analysis engine over its sealed run artefacts.

## What it does not claim

- It does not control hardware and is not certified.
- It does not prove causality; failure hypotheses are CONSISTENT / CONTRADICTED / UNKNOWN with the observations, never "the cause".
- It does not guarantee hard real-time behaviour.
- Linux timings say nothing about QNX timing, scheduling or IPC.

## Monitor core (C11, portable)

| # | Claim | Status | Evidence |
|---|---|---|---|
| M1 | The skew bound of a window is the exact upper bound U = max over i ≠ j of (h_i − l_j) | FORMAL | `skew_bounds`, `skew_bounds_smt` |
| M2 | One sample lifecycle rule (admission, commit, late arrival, retention, overflow); every unavoidable loss is in a bounded per-member ledger | FORMAL | `lifecycle`, `lifecycle_reference` (1000 cases vs an unbounded ideal model), `lifecycle_smt` (UNSAT up to 4 windows × 4 samples; the V3.2 rule is SAT, counterexample replayed in C) |
| M3 | A window without LOSS/CONTRACT flags equals the ideal result | FORMAL | `lifecycle_reference`, `split_fuzz` (3000 scenarios, 0 unexplained differences) |
| M4 | Each window carries evidence (COMPLETE / PARTIAL / UNKNOWN) and a verdict (PASS / FAIL / INDETERMINATE); a loss can never turn into a PASS | HOST | `lifecycle`, `strict_pressure`, `e2e_*` |
| M5 | `strict_backpressure` refuses to start when the retention envelope exceeds the 256-slot buffer | HOST | `resource_envelope` |
| M6 | Phase limits are explicit (UNLIMITED / LIMITED / EXPIRED); a request is never resent after an unknown outcome | HOST | `budget`, `client_fsm` (10 scenarios) |
| M7 | One portable client automaton shared by the host simulator and `cg_replay`; same history on two adapters | HOST, QEMU | `client_fsm`; since the first target run `cg_replay` drives the same automaton through QNX adapters (`docs/qnx_qemu_run.md`) |
| M8 | Clock calibration gives an interval that contains the true capture time when the declared bounds hold | FORMAL | `calib` (300 traces; exact LP within 4 ns). A module only, not yet in the mapping path |
| M9 | A boot UUID maps to a monotonic generation; a rollback is refused as STALE_EPOCH | HOST | `generation` |

## Evidence chain

| # | Claim | Status | Evidence |
|---|---|---|---|
| R1 | Both validators (C `cg_runcheck`, Python `analyze_run`) apply one written contract and reach the same verdict | HOST | `validator_parity` (47 mutations), `docs/validation_contract.md` |
| R2 | A run is sealed once (manifest of sizes and SHA-256); every file is read once and the hashed bytes are the parsed bytes | HOST | `manifest_verify`, `runcheck_negative` |
| R3 | The final receipt binds manifest, schemas, outcome and supervisor record, is published atomically outside the run directory and is never replaced | HOST | `run_receipt` (20 cases) |
| R4 | Long runs are verified in bounded memory with the same receipt as the exact reader; a budget stop is RESOURCE_LIMIT, never PASS or FAIL | HOST | `stream_verify` (600 s run: 18 MB vs 215 MB peak RSS) |
| R5 | Receipts can be signed (Ed25519) outside the core, with explicit trust statuses | HOST | `receipt_sign` (17 checks) |
| R6 | Legacy /2 runs are read only, with evidence UNKNOWN | HOST | `legacy_schema` |

## Intelligence engine (Python, offline)

| # | Claim | Status | Evidence |
|---|---|---|---|
| I1 | Temporal contracts (bounded MTL, Kleene logic) are exact over step signals; offline and online evaluation agree | FORMAL | `contracts` (3000 cases vs per-nanosecond brute force, prefix monotonicity) |
| I2 | One three-valued k-of-n rule for what-if, quorum, propagation and contracts | HOST | `tfpg`, `intelligence` |
| I3 | Failure hypotheses by interval relaxation are sound; an SMT model decides exactly | FORMAL | `tfpg` (400 random graphs) |
| I4 | The restoration plan (MILP) is optimal and confirmed by simulation | FORMAL | `tfpg` (equals exhaustive search; greedy compared) |

## Research (stage G): not product claims

Five isolated experiments in `research/` with their verdicts in `research/RESULTS.md`. Only two passed their criterion (CUSUM early warning, RC holdover estimator), both in simulation and neither wired into the monitor or its verdicts. TDA, the expert router, the mixture of experts and the diffusion generator did not beat simple baselines and are reported as negative results.

`research/twinlive/` is a later and separate research package: an engine digital twin that analyses QNX streams live. It is outside the monitor and CTest. Claim A9 rests only on its six-source monitor run (the verdicts and the twin's input); the twin's own analysis stays research. Its QNX generator and that run were reproduced on QNX (`RELEASE_EVIDENCE.md` E12); see `research/twinlive/INTEGRATION.md`.

## Integration tools (host, outside the monitor's verdicts)

| ID | Claim | Level | Evidence |
|---|---|---|---|
| T1 | Each window shows the samples it selected; both validators re-measure skew, L and U from them | HOST | `validator_parity`, `episodes` |
| T2 | One command reproduces an episode from a clean checkout and reports the expected verdicts | HOST | `episodes`; clean clone of the branch |
| T3 | Corpus v1: five transforms of one SYNTHETIC recording give their stated results; the injection log is not in the monitor's input | HOST | `corpus` |
| T4 | The holdover interval holds the truth on synthetic thermal crystals with the 30 s F1 window | HOST (synthetic) | `holdover`, `research_programs` |
| T5 | Run comparison keys windows by reference event and names the cause | HOST | `run_diff` |
| U1 | Distributed nodes: while a node is gone its windows are INDETERMINATE, never PASS; trust returns with its new generation without a monitor restart | HOST | `usecases` (distributed_nodes); Qnet transport not implemented or tested |
| U2 | High-rate stream (25.6 kHz, one frame per sample): lost and late samples located to window, sensor and exact count, memory bound verified before the run, no silent drop | HOST | `usecases` (vibration); host throughput only |
| U3 | Microgrid: a lost grid feed is INDETERMINATE, not guessed; a source's loss of time sync is a proven FAIL naming the source, for exactly the affected instants | HOST | `usecases` (microgrid) |

Research programs 1–3 (`docs/research_programs.md`) are scaffolds on synthetic data; their hardware parts are PROPOSED and claim nothing.

## Avionics demonstrations (host, outside the monitor; `docs/avionics.md`)

No certification or flight-safety claim. Synthetic aircraft and engine models; the "AI autopilot" is a scripted command generator.

| ID | Claim | Level | Evidence |
|---|---|---|---|
| A1 | The command arbiter keeps every output in the mode's box, falls back when no lane is trusted, never uses an untrusted lane, ignores the command's values in FALLBACK, and enforces the AoA, low-speed, bank, exposure and rate rules and the re-engage and lane-return dwells | FORMAL (reference model) | `arbiter_smt`: 92 of 92 properties on 5 envelopes, vacuity checks; for the model, not a proof of the C |
| A2 | The C arbiter decides exactly like the independent reference model, malformed and non-finite input included | HOST | `arbiter_diff` (60,000 frames, 200 sequences), `arbiter_stream` (30,001 frames, one state), `arbiter` (317 checks); 0 mismatches |
| A3 | Autopilot scenario: with CHRONOGATE verdicts the arbiter keeps AoA below 12° (max 11.14°) through six injected controller misbehaviours; fed with latest values called PASS it reaches 17.8°, without it 25° | HOST (synthetic), QEMU | `avionics` (`scripts/avionics.sh`, sealed run, receipt); on QNX in QEMU with the QNX monitor and arbiter, same figures (`docs/TEST_REPORT.md`) |
| A4 | Reconfiguration on lane loss: lane B within 59 ms of the ADC_1 loss, FALLBACK within 49 ms of the ADC_2 clock fault, lane A again 539 ms after ADC_1 returns; a lane is used only with a PASS verdict | HOST (synthetic), QEMU | `avionics`; QEMU: same figures, in scenario time (`docs/TEST_REPORT.md`) |
| A5 | Engine twin: degradation found 4.55 s after onset without false alarm when only PASS windows are used; a latest-value twin false-alarms at 12.1 s on a 500 ms transport delay | HOST (synthetic), QEMU | `avionics`; QEMU: same figures (`docs/TEST_REPORT.md`). These are the original detector's figures; the current detector with calibration checks warns at 4.65 s and confirms on two channels at 4.70 s (`docs/engine_logging.md`, not yet bound to an evidence directory: `docs/RELEASE_EVIDENCE.md`) |
| A6 | The arbiter as a QNX resource manager (`/dev/cg_arbiter`, devctl STEP / STATUS / RESET) decides exactly like the host process | QEMU | `qnx/cg_arbiter/target_check.sh` on QNX 8.0 x86_64: 30,001 frames, resource manager and line process byte-identical, 0 mismatches against the reference model; `test_arbiter` 317/317 on the target (`docs/qnx_evidence/2026-12-13_qemu_x86_64/arbiter/`). No timing claim |
| A7 | Against stronger baselines than latest-value (nearest stamp, a watermark/timeout matcher, an interval matcher) on 1,000 windows of the corpus with hidden true times: CHRONOGATE has no false FAIL, reports no transport loss as a timing fault, and rejects the most windows with bad clocks (213 vs 187/121/111), at a cost of 30 undecided windows. It is **not** safer overall: 66 unsafe PASS against 65 for nearest-stamp, all from clock drift without a new mapping | HOST, QEMU (synthetic) | `benchmarks/temporal_baselines/` (B4 runs on QNX: `qnx_evidence/2026-12-15_temporal_baselines/`; CI requires the same scores on Linux). One synthetic corpus, no confidence intervals |
| A8 | With the opt-in age-consistency check (`age_band` per source: each stamp is checked against the monitor's arrival clock), the same 1,000 windows give 0 unsafe PASS instead of 66, with no new false FAIL and no new undecided window on truly consistent data. The last 3 are excluded by member selection: an age below the floor proves the reference's stamp ran ahead, and a positive deviation is never used against a member. Off by default, and then byte-identical to before | HOST, QEMU (synthetic) | `docs/age_check.md`, `benchmarks/temporal_baselines/` (B5; runs on QNX: `qnx_evidence/2026-12-15_age_selection/`, before the selection step `qnx_evidence/2026-12-15_age_check/`; CI requires the same scores on Linux). The latency band is a declared, calibrated contract; drift during learning is not covered |
| A9 | Six-source engine monitoring on QNX (synthetic values, 20 Hz, 20 s; `research/twinlive`): the monitor passes 396 of 401 windows and holds back exactly the 5 in which the independent fuel-inventory counter was dropped, so the twin is given values only for PASS windows. Run again on our QNX VM with the monitor of `120a47d`, all 401 verdicts are the same and the twin's input is byte-identical | QEMU (synthetic) | [`qnx_evidence/2026-12-15_twinlive/`](qnx_evidence/2026-12-15_twinlive/README.md) (`RELEASE_EVIDENCE.md` E12); `test_six_repro` in CI |

Not claimed: hard real-time behaviour or WCET of the arbiter, a hypervisor or onboard deployment of the twin, actuator or process isolation, the generator of isolated services (idea not implemented), and the arbiter reading verdicts directly from the monitor (the demo driver passes them in the request).

## QNX transport (`cg_replay`, `docs/qnx_qemu_run.md`)

| ID | Claim | Status | Evidence |
|---|---|---|---|
| Q1 | Catch-up batching only regroups frames: a late client sends every frame already due in one message, never a frame before its own send instant, in the same order and with the same content; on time the batches are exactly the plain schedule's | HOST, QEMU | `scenario` (`test_batcher_catch_up`); on QEMU the same verdicts in every run, vibration's 37,810 frames in 1,186 messages instead of 37,810 (`qnx_evidence/2026-12-14_catch_up/`) |
| Q2 | Backpressure controls catch-up (AIMD window): a BUSY reply returns the client to the plain schedule, so a larger batch never keeps failing where single frames fit | HOST, QEMU | `scenario` (`test_catch_up_window`); `lost_candidate` on QEMU: 125 BUSY replies, 0 batches dropped, COMPLETE (without the window: 534 BUSY 32-frame batches, 6 dropped, INCOMPLETE) |

| Q3 | BUSY retries cover the time the monitor needs to free buffer space: the pause doubles after every BUSY reply of a batch up to the configuration's tick, so 20 retries wait 763 ms instead of 20 ms; `cg_replay` warns when its retries cannot cover group timeout + tick | HOST, QEMU | `budget` (`test_busy_backoff`), `client_fsm` (`test_busy_backoff`); on QEMU `lost_candidate` 10 runs alternating with and without, all COMPLETE, a fifth fewer BUSY retries (`qnx_evidence/2026-12-14_hardening/`) |
| Q4 | The monitor's log rows are byte for byte those of the former `fprintf` formats, at a sixth of the cost per row on the target; a row that does not fit is refused, never cut | HOST, QEMU | `log` (`test_row_format_matches_printf`, 30,000 extreme and random rows; `test_row_overflow_is_refused`) |
| Q5 | The dispatcher and the client's reply checks keep their invariants under seeded fuzzing: valid, mutated and random requests, intruding clients, misaligned buffers, damaged replies | HOST, QEMU | `wire_fuzz` (100,000 requests, 0 failures, also under ASan/UBSan) |

| Q6 | Optional transport through a shared-memory ring with pulses (`--shm-ring`, `--transport ring`): the same dispatcher, verdicts and sealed runs as `MsgSend`; the ring is anonymous, sealed and opened only by the session owner's pid; a peer that writes impossible values loses the ring, the monitor keeps serving | HOST, QEMU | `ring` (`test_ring`, hostile producer and consumer, 200,000 pipelined requests); on QEMU msg and ring interleaved, every run COMPLETE with the same verdicts, three negative runs (`docs/shm_ring.md`) |

| Q7 | With `--async-log`, a log writer blocked in I/O cannot hang the monitor: every wait for it is bounded (`--log-wait-budget`, default 10 s); the run then ends INCOMPLETE with stop reason `log_timeout`, the blocked writer's streams are not touched and the process exits | HOST, QEMU | `async_log` (a writer blocked on a pipe: the producer gives up within its budget, nothing handed over or lost silently, stop returns HUNG); `tests/qnx/log_hang.sh` on QEMU: before the change the monitor never ended, after it ended in 7 s with `log_timeout` (`qnx_evidence/2026-12-15_log_budget/`). The synchronous default has no such bound |

| Q8 | A supervised run whose producer or monitor is killed (SIGKILL) or frozen (SIGSTOP) mid-run is never COMPLETE, ends within the supervisor's limits and leaves no process alive; after a producer loss the monitor logs `CLIENT_DISCONNECTED` and closes no window PASS after it | QEMU | `tests/qnx/fault_campaign.sh` + the independent `tests/qnx/fault_oracle.py`: 50 runs, 0 failures (`docs/fault_campaign.md`, `qnx_evidence/2026-12-15_fault_campaign/`); the oracle itself is tested in CI (`test_fault_oracle`). Process faults only; 10 repetitions per case |

Not claimed: that the ring is faster than `MsgSend`. Under emulation it is not (between equal and a third slower per request, about equal for 32-frame batches; `docs/shm_ring.md`).

Not claimed: that catch-up removes the vibration `AGE_EXCEEDED` count under emulation. It does not; the monitor's log I/O is the bottleneck there.

## Where QNX is used

| File | QNX functions | Role |
|---|---|---|
| `qnx/cg_monitor/cg_monitor.c` | `name_attach`, `MsgReceive`, `MsgReply`, `MsgError`, `ConnectAttach`, `MsgSend`, pulses (`_PULSE_CODE_DISCONNECT`, `_PULSE_CODE_UNBLOCK`), `timer_create(CLOCK_MONOTONIC)` with `SIGEV_PULSE_INIT` (tick pulse), `name_detach` | Monitor server: native message passing, tick pulses, client disconnect handling |
| `qnx/cg_replay/cg_replay.c` | `name_open`, `MsgSend`, `name_close` | Replay client: HELLO with config digest, FRAME_BATCH with request id and attempt, BUSY retries, FLUSH, STATS |
| `qnx/common/cg_qnx_util.h` | `clock_gettime(CLOCK_MONOTONIC)`, `clock_nanosleep(TIMER_ABSTIME)` | Monotonic time and absolute sleeps |
| `cg_monitor.c`, `cg_replay.c` with `--shm-ring` / `--transport ring` | `shm_open(SHM_ANON)`, `shm_ctl(SHMCTL_ANON \| SHMCTL_SEAL)`, `mmap`, `shm_create_handle`, `shm_open_handle`, `MsgSendPulse`, `MsgRegisterEvent`, `MsgDeliverEvent`, `ChannelCreate(_NTO_CHF_PRIVATE)`, `MsgReceivePulse`, `TimerTimeout` | Optional transport: FRAME_BATCH through a shared-memory ring with pulses (`docs/shm_ring.md`) |
| `qnx/Makefile` | `qcc -Vgcc_ntox86_64` (or `gcc_ntoaarch64le`) | Builds the two programs, the core and the unit tests for QNX |
| `scripts/run_qnx.sh`, `scripts/run_qnx_bench.sh` | — | Supervised runs on the target |
| `qnx/cg_arbiter/cg_arbiter_rm.c`, `cg_arbiter_client.c` | `resmgr_attach`, `iofunc_func_init`, `iofunc_attr_init`, `iofunc_open_default`, `iofunc_devctl_default`, `resmgr_msgget`, `dispatch_block` / `dispatch_handler`, `devctl` (`__DIOTF`, `__DIOF`, `__DION`), `pthread_setschedparam(SCHED_FIFO)` | Command arbiter as a resource manager (separate `qnx/cg_arbiter/Makefile`, not part of the monitor build) |

Status: QEMU. Built with SDP 8.0 and run on QNX 8.0 x86_64 in QEMU (software emulation) on 2026-12-13: the build, the 19 target unit tests, the day-1 probe, the episodes and T45a/T45b are recorded in `docs/qnx_qemu_run.md` and `docs/target_validation.md`. Hardware, real-time figures and the fault-injection gates remain TARGET-PENDING.
