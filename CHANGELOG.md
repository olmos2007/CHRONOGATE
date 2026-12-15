# V3.3 (in progress) — Verified Core

- B1 (S32-04): exact upper skew bound U = max over i != j of (h_i - l_j); independent enumeration and Z3 oracles. Windows with non-zero uncertainty may move from SKEW_UNCERTAIN to OK; proven SKEW_EXCEEDED unchanged.
- B2 (N32-01): one sample lifecycle rule (USEFUL / CONTRACT_EXCLUDED / EXCLUDED) for admission, commit, late arrival, retention and overflow. Late but useful member samples are kept independently of batch boundaries; unavoidable removals go to a bounded per-member loss ledger (RETENTION / EVICTED / OVERFLOW / CONTRACT, exact counters, conservative merges). Admission plans only references that will open a window, under all three policies (drop_oldest included); `strict_backpressure` may give up samples the rule no longer needs.
- Windows carry evidence (COMPLETE / PARTIAL / UNKNOWN, flags LOSS / CONTRACT / MERGED / EARLY_CLOSE) and a verdict (PASS / FAIL / INDETERMINATE); `pressure` now means a significant loss or a reference contract breach. Written to the artefacts in B3 (below).
- B3 (schema /3): `windows.csv` gains `evidence,verdict,evidence_flags`; `chronogate.server_summary/3` adds `windows_evidence_*`, `windows_verdict_*`, `samples_lost_*`, `ledger_merges`, `ref_contract_violations`. `cg_runcheck` and `analyze_run.py` independently recompute the verdict and check flags, pressure and counters (6 new negative cases each). Intelligence derives the group skew contract from window verdicts (`observed_violations` kept apart from proven ones); plots outline PARTIAL windows; bench summary adds `windows_partial`, `windows_fail`.
- Legacy /2 runs are read only (evidence UNKNOWN); `tools/rerun_legacy.py` regenerates a host run under /3 with a fidelity check. Test `legacy_schema` on a sealed V3.2 fixture.
- B4 (S32-02, S32-03, S32-06): one validation contract for both validators, written down in `docs/validation_contract.md`: canonical JSON integers (J1), typed required counters and string identity fields (J2), typed CSV columns with canonical signed/unsigned integers (C1), unique positive `(request_id, attempt)` in batches and ipc (C2). A window status is now checked against the sealed group contract (reference, member count, `max_skew`) and its outcome event value; a group without reference/members is a `StrictError`, not a `KeyError`. New test `validator_parity`: 43 mutations, C and Python reach the same verdict on each.
- B5: ideal reference model of the lifecycle for several windows (`tests/tools/lifecycle_reference.py`, unbounded memory, no shared code) and a trace driver for the Alignment API. `lifecycle_reference`: 1000 random cases in five profiles; windows always equal the model's, and every window without LOSS/CONTRACT equals the ideal result (restoring the V3.2 drop rule fails it). `lifecycle_smt`: bounded SMT model of the drop rule, SAT under V3.2 (counterexample replayed on C), UNSAT under the new rule for up to 4 windows x 4 samples under any closing schedule; the counterexample is the C test `test_smt_counterexample_v32` (fails on master).
- C1 (S32-01): retention envelope `ceil(rate_hz × (retention + tolerance)) + 2` per group member against the 256-slot buffer (`cg_config_envelope`). `strict_backpressure` refuses to start with `RETENTION_ENVELOPE` when a member's envelope is exceeded or its rate undeclared; the other policies warn before the start. New server summary field `capacity_envelope` (VERIFIED / UNDECLARED / EXCEEDED), recomputed by both validators. Test `resource_envelope`: the roadmap's acceptance case (IMU 200 Hz, retention 2 s, GPS blackout 2 s: strict refused, 403 of 256; backpressure and drop_oldest complete with recorded EVICTED / OVERFLOW losses) and the paired 100 Hz case (all three policies complete, no pressure loss, every window COMPLETE). Unit test configurations now declare `rate_hz`.
- C2 (R32-01, R32-02): phase limits are explicit (`cg_limit_t`: UNLIMITED or LIMITED, where LIMITED 0 has expired) with one meaning in `cg_budget_set_phase` and `cg_budget_on_busy`; `cg_budget_state()` reports UNLIMITED / LIMITED / EXPIRED. `cg_replay --busy-deadline-ms` takes N > 0 or `none` and refuses 0. Client summary schema /3: `busy_replies` and `retry_attempts` replace `busy_retries`, counted in the host simulator and `cg_replay` alike; both validators check their relations (and the BUSY rows of `ipc.csv` on QNX). New parity cases; `strict_pressure` adds an adaptive run with BUSY replies and successful retries, sealed and verified.
- C3 (K-02): one portable client automaton (`core/cg_client_fsm.c`: CONNECTING, HELLO, SCHEDULE, SEND, BUSY_RETRY, FLUSH, STATS, DONE, ABORT, UNKNOWN_OUTCOME) with platform adapters for clock, sleep, connect, call, batch source, attempt log and stop request. Every decision (deadlines, retries, never resending after an unknown outcome, skipped vs failed control requests, a clock that goes backwards) is taken in one place. `test_client_fsm`: fake clock + scripted transport, 10 scenarios (first-send timeout, BUSY budget 0, zero pause, exact deadline, clock failure and regression, FLUSH failed vs skipped, connect retries, protocol error, stop request, same history on two adapters). The host simulator runs on it (demo / normal `events.csv`, `windows.csv`, `scenario.csv` byte-identical to before); client summary gains `outcome`, `skipped_operations`, `failed_operations`, checked by both validators. `cg_replay` keeps its own loop until it can be built and tested on QNX (target-pending).
- D1 (S-08): final receipt `chronogate.receipt/1` (`tools/run_receipt.py --write / --verify`, same schema as the receipt on `main`): binds the exact manifest bytes, run ID, summary schemas and statuses, client outcome, and the supervisor record (SHA-256 of `run_status.txt` plus status, end phase, exit codes, signals) read in one strict validation, with `terminal_status` (COMPLETE / COMPLETE_UNSUPERVISED / INCOMPLETE / UNVERIFIED). Kept outside the run directory (no manifest/receipt cycle), digests of the parsed bytes only (no second read), fsync + hard link (atomic, never replaced). Reports carry it; a diagnostic report is always UNVERIFIED. Test `run_receipt`: 20 cases (later supervisor record, edited record, TIMEOUT, contradictory exits, edited receipt, changed artefact, receipt in the run dir, symlink, overwrite).
- D2: temporal contracts (`tools/cg_contracts.py`, `docs/contracts.md`, example `config/contracts/demo.contracts`): bounded MTL with always / eventually over [a, b], Kleene and / or / not / ->, k-of-n, atoms for events, freshness, maximum gap and window close / verdict / evidence, plus bounded response and completeness ratio. PASS / FAIL / UNKNOWN, exact over step signals; UNKNOWN only from missing knowledge (INDETERMINATE windows, unmapped clocks, a bounded range past the end of the run). Offline interval algebra and online transducers (final as soon as decided, bounded buffers, `--quota` gives RESOURCE_LIMIT). Test `contracts`: 3000 random cases against a per-nanosecond brute force, prefix monotonicity, quota, demo and normal runs.
- D3: streaming verifier `tools/stream_verify.py` for runs beyond the exact reader's budget. Files are hashed while copied into private spooled snapshots (no second read); summaries, hashes, supervisor record and receipt go through the exact reader's own `validate_head`; CSV rows are checked one at a time, with bounded merge joins (windows ↔ outcome events, server batches ↔ IPC attempts, BUSY/OK history per request). VERIFIED gives the exact reader's receipt byte for byte; a look-ahead or byte quota gives RESOURCE_LIMIT, never PASS or FAIL. `analyze_run` now labels its own budget stop RESOURCE_LIMIT. Test `stream_verify` (label slow): demo, normal, overflow, dense and the legacy fixture give identical receipts and counts; a 600 s run (102,003 events) is verified at 18 MB peak RSS against 215 MB for the exact reader with its budget lifted; reordering and byte quotas are RESOURCE_LIMIT; tampering is REJECTED. The 47 `validator_parity` mutations also run through it.
- E (Intelligence, S32-05): one three-valued k-of-n rule (`tools/cg_logic.py`) for the what-if, the consumer quorum (new `quorum`: HELD / LOST / UNKNOWN), the propagation gates and the contract language. Timed failure propagation graph (`tools/cg_tfpg.py`, `docs/intelligence_tfpg.md`): typed nodes, per-edge delay intervals, AND / OR / k-of-n gates, common-cause nodes (shared clock domains automatically, others declared). Single-root hypotheses CONSISTENT / CONTRADICTED / UNKNOWN by interval relaxation and an exact SMT model; minimal cut sets, dominators, λ₂; restoration plan by MILP (HiGHS) with an independent k-of-n check, exhaustive and greedy comparison and a discrete-event simulation. In the Intelligence report as `tfpg`. Test `tfpg`. CI installs z3, HiGHS and numpy.
- F: interval clock calibration (`core/cg_calib.c`: a convex polygon of drift/offset, outward-only simplification, UNCALIBRATED / TRACKING / HOLDOVER / INVALID; sound on 300 traces, within 4 ns of an exact LP, median half-width 661 µs → 42 µs from 2 to 100 samples; core module, not yet in the mapping path), UUID → monotonic generation adapter (`core/cg_generation.c`, FIRST / SAME / NEW / NEW_UNVERIFIED / STALE / INVALID), Ed25519 signed receipts outside the core (`tools/receipt_sign.py`, trust statuses). `qnx/Makefile` builds all core sources and the lifecycle, client_fsm, generation and split_fuzz tests. See `docs/advanced_f.md`. Tests `calib`, `generation`, `receipt_sign`.
- G (research, `research/`, `research/RESULTS.md`): five isolated experiments with written criteria, fixed seeds, held-out data and significance tests; nothing enters the monitor or its verdicts. Kept: mean + variance CUSUM as early warning on the monitor's age signal (degradations far below `max_age` that the hard rule never sees; under spiky noise a 0.5σ step is found in 97 % of traces vs 69 % for the best baseline) and a one-pole RC thermal model as a holdover estimator (median max error 132 µs vs 394 µs, simulation only, not a bound). Not kept: TDA (the periodogram is better or equal), the expert router and MoE (logistic regression is enough), the diffusion generator (block bootstrap is as good and keeps the tail). Test `research_g` (smoke run).
- Explainable windows and one-command reproduction: the monitor writes its selection (`WINDOW_MEMBER` events: reference and every selected sample, before the outcome), and both validators re-measure skew, L and U from it (C by running extremes, Python by brute force; 4 new parity cases). `tools/window_card.py` explains a verdict with numbers read from the run; `tools/run_report.py` writes a self-contained HTML report (provenance, input digests, receipt, skew bounds against max_skew, cards) and JUnit XML (FAIL = failure, INDETERMINATE = skipped); `scripts/reproduce.sh` goes from a clean checkout to a verified run, an external receipt and the report path. Three episodes with expected verdicts written in advance (`config/episodes/`, `docs/episodes.md`): normal (all PASS), clock_offset (20 proven FAIL), lost_candidate (INDETERMINATE with LOSS); `scripts/run_episodes_qnx.sh` prepares the QNX run. Test `episodes`.
- G1 and G3 moved into tools (experimental, outside the monitor): `tools/early_warning.py` (mean + spread CUSUM on age_ns, calibrated on a normal run by block bootstrap with a Lorden floor; in the Intelligence report with `--calibration` and in the run report). Test `early_warning`: 8 normal runs without alarm; a +300 µs IMU step found in 0.15 s; a ramp found at 100 µs, while `max_age` (20 ms) never fires. `tools/holdover_forecast.py`: F1 over the last 30 s plus the declared drift gives the guaranteed holdover interval (60 s at first; research program 2 found the truth outside on 4 of 200 traces with 60 s, 0 of 1000 with 30 s); the RC thermal forecast sits beside it and never narrows it. Test `holdover` (34 synthetic traces, the 4 regressions included): truth inside the interval at 10234 of 10234 points, median max error 322 µs (forecast) vs 1000 µs (linear); F1 over the whole history correctly reports INVALID on a thermally wandering crystal. `docs/early_warning_holdover.md`.
- Run comparison and observation overhead: `tools/run_diff.py` matches windows by their reference event (group, source, generation, sequence), not by window id, and names the cause from the sealed inputs (CONFIGURATION / INPUT / IMPLEMENTATION). Test `run_diff`: a tie-break mutant (`cg_host_sim_tie_later`, test build) changes the selection of exactly two windows (skew 5 → 8 ms) while all 100 verdicts and totals stay equal; one reference removed from the scenario changes only that window. `ci/overhead.c` + `scripts/overhead.sh`: recording costs ≈1 µs at p99 in the measured path on this host, draining stays outside it, and the 16,384-record ring loses records only when drained less often than ≈2000 batches (counted). Table in `docs/overhead_host.md`; QNX/QEMU figures pending. Test `overhead`.
- ROS 2 / MCAP: `tools/mcap_import.py` imports two topics whose messages start with `std_msgs/Header` (CDR), keeping header stamp, log time, publish time, topic and the declared clock source and uncertainty per message, and turns them into a scenario for the monitor; recorder losses known only as totals stay aggregate, never attributed to frames. `compare` puts header-only pairing (simplified two-topic ApproximateTime) beside the window verdicts. Test `mcap_import` on a SYNTHETIC recording: with the camera's true 8 ms stamp uncertainty all 297 header pairs are INDETERMINATE for CHRONOGATE (clock data insufficient); declared as 1 ms, 283 PASS and 14 camera stamps are refused as FUTURE_TIMESTAMP, which header pairing does not notice. `docs/ros2_mcap.md`.
- Corpus v1 (`corpus/v1`, `tools/corpus.py`, `docs/corpus.md`; SYNTHETIC, marked in the manifest and on every run): one base recording in scenario.csv format, five transforms (clock shift, transport delay, lost candidate, restart with clock reset, weak observability), an injection log that only the checker reads (the recording's fault columns stay empty), provenance, licence and SHA-256 in a versioned manifest, expected results written before the runs. Affected windows are derived from the log and the base run's selection. Host: all five AS EXPECTED, both validators accept every trial run. Test `corpus`.
- Research programs 1–3 (`docs/research_programs.md`, `research/programs/`, test `research_programs`): host scaffolds on SYNTHETIC data, the rest marked PROPOSED. 1: decision delay localised to the link of the closing frame (reference, member, two links with one masked; off-path delay changes nothing), 80 of 80 later decisions correct in exact virtual time. 2: coverage and usefulness of the holdover interval together; found that a 60 s F1 window misses the truth on 4 of 200 thermal traces (up to 46.6 µs), default now 30 s (0 of 1000), regression seeds in test `holdover` (now registered in CTest; it was missing). 3: camera/IMU stamp offset by motion correlation with a bootstrap interval and abstention: rich motion 0.09 ms median error, still and constant-rate episodes never decided.
- Use case 1, distributed nodes (`config/usecases/distributed_nodes.conf`, `docs/usecases.md`): three nodes on their own clocks, one leaves for 2 s and returns rebooted. Windows needing it are INDETERMINATE (36 incomplete, 5 aborted by the restart), never PASS; PASS again on its new generation. `scripts/reproduce.sh usecases`, `tools/check_episode.py` checks exact event counts, test `usecases`. Qnet is described, not claimed: the monitor attaches a local name.
- Use case 2, high-rate vibration (`config/usecases/vibration.conf`): keyphasor 50 Hz, 25.6 kHz accelerometer, 12.8 kHz acoustic sensor, one frame per sample, strict_backpressure with a verified retention envelope. A 640-sample burst loss and 128 late acoustic samples make exactly 3 windows INDETERMINATE with the sensor and reason; losses counted exactly; 47 windows PASS within 50 µs; no BUSY, eviction or overflow. Host: 247,000 frames/s, 14.7 MB peak RSS.
- Use case 3, microgrid (`config/usecases/microgrid.conf`): island-balance group (POI meter, PV inverter, battery BMS, critical load) and grid-sync group (grid-side sensor, utility PMU). Grid loss at 2 s makes every grid-sync window INDETERMINATE (missing PMU) while island balance stays decided; the inverter's 1 s loss of time sync is 10 proven FAILs naming PV_INVERTER, then PASS again.
- First QNX target run (`docs/qnx_qemu_run.md`, evidence in `docs/qnx_evidence/2026-12-13_qemu_x86_64/`): built with QNX SDP 8.0 (qcc 12.2.0, no warnings) and run on QNX 8.0 x86_64 in QEMU (TCG). 19 of 19 unit tests (`scripts/run_unit_qnx.sh`, new); all six episodes COMPLETE and sealed, five AS EXPECTED with the host's counts, vibration with the host's window counts but 37,809 AGE_EXCEEDED events instead of 128 (emulated clock); T45a, T45b (7 of 7 faults) and T48 (100 of 100 windows identical). The avionics arbiter's resource manager (`qnx/cg_arbiter`, new `tests` target) answers 30,001 frames byte for byte like the line process and the reference model; `test_arbiter` 317 of 317 on the target. Fixed on the way: `run_qnx.sh` passed `"$@"` under `set -u`, which QNX ksh refuses with no arguments; `cg_replay` now runs the client automaton (C3) instead of its own loop, so its summary carries `outcome` and `cg_runcheck` accepts it. Windows host: `qnx/Makefile` no longer needs `cmp`, `run_receipt.py` skips the directory fsync it cannot do there. Not yet on hardware.
- Catch-up batching in `cg_replay` (`docs/qnx_qemu_run.md`, "Catch-up batching"; evidence in `docs/qnx_evidence/2026-12-14_catch_up/`): a client behind its schedule sends every frame already due in one message (never before its own send instant, same order and content; on time identical to the plain schedule), with an AIMD window that a BUSY reply closes. `--no-catch-up` keeps the old behaviour. On QEMU: vibration in 1,186 messages instead of 37,810 with the same verdicts; `lost_candidate` 0 dropped batches. Unit tests `test_batcher_catch_up`, `test_catch_up_window`.
- Hardening (`docs/qnx_qemu_run.md`, "Hardening"; evidence in `docs/qnx_evidence/2026-12-14_hardening/`): BUSY retries back off (the pause doubles up to the configuration's tick, `cg_replay --retry-sleep-max-us`, 0 = fixed), so 20 retries wait 763 ms instead of 20 ms, and `cg_replay` warns when its retries cannot cover group timeout + tick; found by a `lost_candidate` run that dropped a batch. Log rows are built with a bounded appender instead of `fprintf` (byte-identical, about 6 times cheaper per row on the target, a row that does not fit is refused). New unit test `wire_fuzz` (100,000 seeded requests through the dispatcher and the client checks). Unit tests `test_busy_backoff` (budget, client_fsm), `test_row_format_matches_printf`, `test_row_overflow_is_refused`.
- Offline log advisor (`tools/log_advisor.py`, `docs/log_advisor.md`; experimental, outside the monitor and the arbiter; Python + numpy):
  - **What it tracks:** seven run-level quantities per time bin, the "seven foundations": CPU per frame, skew, throughput, accepted share, decided share, age-budget use, verdict latency.
  - **Model:** an RLS state model with forgetting. The squared Mahalanobis distance is taken over the observed quantities with `solve`. A gate means anomalies are not learned and the return to normal is predicted.
  - **Regimes:** a persistent change is accepted as a regime with the level re-anchored; the return to the calibrated baseline is RECOVERED.
  - **Advisor:** explicit goals; consistent dynamics and goal axes; reasons by share of d².
  - **Calibration:** from a normal run, or from the run's first bins.
  - **Heuristics, stated as such:** clipping of P's eigenvalues and flooring of S.
  - **Results on the committed QEMU runs:** 0 incidents over 30 normal pairs; all 19 injected faults outside `vibration` found in three passes; `lost_candidate` backpressure flagged 0.4–0.5 s before the first INDETERMINATE window.
  - **Test:** `tests/tools/test_log_advisor.py`, run by the Linux workflow as its own step and not registered in CTest, so the 66-test figures backed by CI logs stay as they are.
- Log advisor, answering its review (`docs/log_advisor.md`):
  - **Physics, honestly:** without telemetry the physics foundation is labelled a proxy (monitor CPU time per frame; no energy is measured). `--physical` reads measured telemetry (`power_w`, `energy_j`, `temp_*`, other columns); physics becomes measured power, the CPU proxy moves to `compute`.
  - **No silent new normal:** after a regime shift the state is SHIFTED (an alarm) until a baseline fits again; a slow change the adaptive model follows is caught by a level watch (BASELINE_DRIFT). New baselines only from `--operating-mode RUN` (declared modes, MODE_CHANGE) or the operator's `--accept-regime-at`.
  - **Calibration guard:** refused on FAIL or INDETERMINATE windows, BUSY, integrity events or a non-stationary calibration run; `--allow-unclean-calibration` forces it and the report says FORCED.
  - **Cause hypotheses** per incident: operating mode change, gradual drift or ageing (step against ramp), fault, data corruption, one sensor or its link, environment; each CONSISTENT, NOT_SUPPORTED or UNKNOWN with its evidence.
  - **Results:** unchanged on normal runs (0 incidents in 30 pairs) and on the 19 faults; `vibration`'s growing frame age, learned as normal before, is now one drift incident to the end of the run. Telemetry is tested with synthetic CSVs beside real QNX runs (no committed run has a power meter).
- Optional QNX transport (`docs/shm_ring.md`; evidence in `docs/qnx_evidence/2026-12-14_shm_ring/`): `cg_monitor --shm-ring` and `cg_replay --transport ring` move FRAME_BATCH through an anonymous, sealed shared-memory ring (8 slots) that only the session owner's pid can open, with a pulse as the doorbell each way; control requests stay on `MsgSend`, and the owner's ring is drained before any of its messages. Portable ring in `core/cg_ring.c` with private cursors, a private copy of every request and EPROTO on impossible peer values; unit test `ring` (hostile peers, 200,000 pipelined requests). On QEMU every run COMPLETE with the verdicts of `MsgSend`, but not faster: between equal and a third slower per request. `MsgSend` stays the default; `TRANSPORT=ring scripts/run_qnx.sh ...` switches one run to the ring (`TRANSPORT=msg`, the default, keeps `MsgSend`; any other value is refused), and `MONITOR_ARGS` passes further options to the monitor.
- One line of development: `main` (V3.3 preview and its 32 follow-up commits of 10.12) merged with B1–D1. Kept from `main`: GitHub Actions (`chronogate.yml`, `dual.yml`, `soak.yml`), `ci/profile.c`, `ci/soak.c`, `docs/CHRONOGATE.html`, the host IPC model test, `test_skew_bounds` (now checking window verdicts), streaming CSV snapshots through bounded spools, complete retry histories and IPC pairs (`check_attempts`, `check_ipc_pairs`, extended to batches dropped after BUSY), P99.9, the drop_oldest reservation regression, and the shared post-attempt transition `cg_after_attempt` — now taking an explicit `cg_limit_t` and used by both the client automaton and `cg_replay`. One receipt (`chronogate.receipt/1`, D1 extends `main`'s with schemas, outcome and `terminal_status`). `dual.yml` recomputes /3 window verdicts.
- New tests: `lifecycle` (N32-01 in 3 policies x 3 layouts fails on V3.2/master, passes here; ledger merge, retention, late reference contract, BUSY without partial acceptance, restart, exact deadline, early close) and `split_fuzz` (3000 split/batch scenarios with automatic classification; 0 unexplained differences). demo/normal windows and events unchanged. Evidence: `docs/evidence/host_2026-12-13/`.
- Avionics demonstrations (`docs/avionics.md`; synthetic, no certification or flight-safety claim; outside the monitor, whose verdicts are unchanged). Command arbiter for an untrusted ("AI") controller: `arbiter/cg_arbiter.c` (integer decision path, envelope in `config/avionics/arbiter.conf`, validated; ACCEPT / CLAMP / FALLBACK with reason bits; trust only from fresh PASS verdicts; box per mode, AoA ramp and cap, low-speed, bank, bounded exposure, rate limits, re-engage and lane-return dwells), process `cg_arbiter_host` (line protocol, summary `chronogate.arbiter_summary/1`), shared frame records `include/cg_arbiter_wire.h`. Independent reference `tools/arbiter_model.py`; tests `arbiter` (317 checks), `arbiter_diff` (60,000 frames, 0 mismatches), `arbiter_stream` (30,001 frames), `arbiter_smt` (92 properties on 5 envelopes). Scenarios `config/avionics/autopilot.conf` (two lanes, ADC_1 loss, ADC_2 clock fault; reconfiguration A → B → FALLBACK → A; AoA max 11.14° with verdicts vs 17.8° with latest values) and `config/avionics/twin.conf` (engine twin: no false alarm on a 500 ms delay, degradation found 4.55 s after onset), `tools/avionics_sim.py`, `tools/avionics_report.py`, `tools/check_avionics.py`, `scripts/avionics.sh`, test `avionics`. QNX resource manager `qnx/cg_arbiter/` (`/dev/cg_arbiter`, devctl STEP / STATUS / RESET, own Makefile, target check script): TARGET-PENDING. The generator of isolated services is not implemented.

# V3.2 Dual Engine — verified-core increment

- Fixed same-batch late member reservation; regression fails on V3.1, passes here.
- Define a deterministic secondary tie-break for distinct samples with the same nominal time (lowest declared uncertainty). Small-case differential oracle: 4,244 cases, conservative interval bounds and exclusive deadlines.
- New `strict_backpressure` policy: no pressure eviction, bounded retry then controlled stop; Linux test, QNX source pending. Default policy unchanged.
- Both validators enforce window row semantics, terminal outcome consistency, and window event references; shared negative cases.
- Intelligence supports explicit k-of-n dependency requirements; legacy lists mean AND. Structural availability what-if only, not measured recovery.
- See `docs/V3_2_REWORK_RU.md`. Wire protocol unchanged, not a QNX-qualified release.

# V3.1 Dual Engine — host hardening

- Shared portable IPC/retry budget decisions; QNX integration edited but not target-tested.
- Configuration digest serialization preserves complete bounded fields. Missing declared rate warns; runtime rate enforcement remains open.
- C/Python validator checks aligned for mixed host artifacts, handler time and several summary checks; full parity is still open.
- Disabled age check now remains disabled in Intelligence.
- See `docs/V3_1_HARDENING_RU.md` for scope, remaining risks, compatibility and test results.

# Changelog

## Swiss Clock R2 — local repair of revision 892ebed

- Protect open-window samples from retention and protect later references in the same batch.
- Close expired windows before ingest; deadline is exclusive. Mark potentially relevant retention losses.
- Monotonic shell-supervisor timing via `cg_monotime`; bounded Python benchmark analysis.
- Bound aggregate analyzer input; separate supervisor outcome, evidence integrity and temporal anomalies.
- See `docs/SWISS_CLOCK_R2_REWORK_RU.md` for independent host tests and pending target gates.


## 3.0.0-swiss — "Swiss clock" review rework (branch `swiss-clock`, base `8752375`)

Item-by-item resolution, with the `ID | evidence before | fix | test | actual result | remaining risk` table and the T01–T48 matrix: `docs/history/AUDIT_RESOLUTION.md`, Part 2. Nothing in this release has been run on QNX; every target gate is BLOCKED.

### Incompatible changes

- **Protocol 3** (`docs/protocol.md`):
  - HELLO (72 B) and HELLO_ACK (64 B) carry the canonical config digest; new status `CONFIG_MISMATCH` (5);
  - FRAME_BATCH carries `request_id` and `attempt` (40 + n·48 B); BATCH_ACK (64 B) echoes them; new status `DUPLICATE` (6);
  - FLUSH_ACK counts are session totals.
- **Log schema:**
  - `events.csv` gains `window_id` and `close_reason`;
  - new `windows.csv`;
  - `batches.csv` gains `request_id` and `attempt`;
  - in `ipc.csv`, `client_batch` is renamed `request_id`;
  - `WINDOW_FLUSHED` is replaced by `MEMBER_NOT_READY`; new event `SAMPLE_EVICTED`.
- **Summary schemas:** `server_summary/2` and `client_summary/2`; the manifest is `run_manifest/2`.
- **Generations:** `source_boot_id` is a monotonic generation number. An older generation is always STALE_EPOCH.

### Fixes

- **P0-01:** generation contract; restart faults must raise the generation.
- **P0-02:**
  - `cg_runcheck` seals once and adds `--verify`;
  - `analyze_run` verifies size and SHA-256 before parsing and reads every file once;
  - bug fix: manifest byte counts were the padded SHA-256 length.
- **P0-03:** BACKPRESSURE progress:
  - reclaim of samples no window needs after the group timeout (`SAMPLE_EVICTED`);
  - admission credits exactly those;
  - `pressure` flag on windows;
  - capacity-envelope check in the config.
- **P0-04:** one outcome per window: a status and an independent close reason (READY, TIMEOUT, FLUSH, OVERFLOW, RESTART, DISCONNECT), a ledger checked by `cg_runcheck` and the analyzer, and aborted windows counted.
- **P0-06:** `core/cg_budget.c`. One run deadline plus phase deadlines for every sleep, send, retry and control request. Clock and sleep failures are errors, never zero measurements.
- **P0-07:** `run_qnx.sh`:
  - phases with their own limits inside a total budget;
  - validation under a watchdog;
  - a cleanup that later signals cannot interrupt;
  - children stopped by PID only, never waited on for ever;
  - one config snapshot for both processes.
- **P0-08:** drain budget, histogram and over-budget count; ADR 0001 (no writer thread until the target numbers require one).
- **P0-10:** configuration identity agreed at HELLO, before any data.
- **P1-04:** correlation by `(request_id, attempt)`. **P1-05:** a request committed twice is refused. **P1-10:** counter dictionary. **P1-12:** `tools/plot_metrics.py`, `scripts/run_qnx_bench.sh`, `tools/bench_summary.py`.

### Tests

- **New unit tests:** `swiss` (generations, progress, window ledger, ties, mixed batches), `budget`, `log`.
- **New host tests:** `manifest_verify` (both validators), `plot_metrics`, `run_qnx_bench`.
- **Updated:** `test_run_qnx.sh` (+ hung validator, double signal), `runcheck_negative` (+ digest, ledger), `analyze_run` (+ T36, bench summary), `dispatch`, `client`, `protocol`, `config`.
- **Failing evidence before each fix:** `docs/baseline/swiss_*`.

### Documentation

`docs/protocol.md` (protocol 3, bounded critical path, REPLY phase), `docs/run_artifacts.md` (windows.csv, schema 2, counter dictionary), `docs/target_validation.md` (T41–T48, the benchmark matrix, the hackathon gate), `docs/adr/0001-log-writer.md`, README.

## 2.0.0-audit — audit rework (branch `audit-rework`)

Base: v1 (tag `v1-baseline`, 44 files). Item-by-item status, file:line references and tests are in
`docs/history/AUDIT_RESOLUTION.md`. Nothing in this release has been run on QNX.

### Protocol (version 2, `docs/protocol.md`) — incompatible with v1

- The reply length is the `MsgReply` status. The client checks that the received length equals
  the expected size of the reply type; capacity is never used as length.
- FLUSH_ACK carries `flush_flags`: `CORE_DONE` (0x1), `LOGS_DRAINED` (0x2).
- STATS_REPLY and BATCH_ACK carry `pending_windows` next to the member queue depth.
- SHUTDOWN is compiled out by default; when enabled it is accepted only from the session owner.
- Masks for known state and capability bits; reserved fields must be zero.

### Run artefacts (`docs/run_artifacts.md`)

- `server_summary.json` and `client_summary.json` are written atomically, with an optional `fsync`.
- Each summary carries a status — COMPLETE, INCOMPLETE, INTERRUPTED, TIMEOUT or ERROR — and the list
  of reasons.
- New tool `cg_runcheck` validates a run directory and writes `manifest.json` with the SHA-256 of
  every file.
- Run directories are not overwritten without `--overwrite`. A `run_id` is limited to
  `[A-Za-z0-9._-]{1,63}`.
- `scripts/run_qnx.sh` (replaces the v2 bench script the audit refers to):
  - bounded waits, a trap, stopping only its own children;
  - writes `run_status.txt`;
  - exits 0 only for COMPLETE.

### Time model

- Checked u64 arithmetic everywhere (`core/cg_time.c`).
- A scenario horizon (`max_horizon`, default 24 h, hard limit 30 days).
- The whole scenario is validated before the run.
- Host catch-up ticks are bounded.
- `cg_batcher_next` never returns an empty batch.

### QNX programs

- `cg_replay`:
  - every `MsgSend` is bounded by `TimerTimeout` (SEND and REPLY phases);
  - a timeout is an unknown outcome and ends the run, with no resend;
  - retries only after a clean BUSY;
  - a run deadline;
  - FLUSH/STATS only after a clean data phase;
  - `ipc.csv` has one row per attempt, with `server_receive_ns`.
- `cg_monitor`:
  - start-up is all-or-nothing (the timer is mandatory);
  - tick lag and drain cost are measured;
  - the log barrier runs before the FLUSH reply;
  - `MsgReply` failures are counted;
  - stops on an I/O error;
  - one cleanup path.
- QNX Makefile:
  - header dependencies (`-MMD -MP`) and a build-flags stamp;
  - switches `DEMO_SHUTDOWN`, `ACCEPT_IO_CONNECT`, `TEST_FAIL_TIMER`;
  - builds `cg_runcheck`.

### Core model

- Source lifecycle NEVER_SEEN / ACTIVE / SILENT / DRAINED, and a `first_arrival_timeout`.
- A frame whose clock domain differs from its source's is rejected before any state changes.
- Age and skew are checked against uncertainty bounds; borderline cases give `*_UNCERTAIN` events.
- A new `boot_id` starts a new epoch:
  - a reference restart aborts the group's pending windows;
  - a member restart purges that member's samples;
  - a packet of the previous boot is `STALE_EPOCH`.
- Window close reasons READY / TIMEOUT / FORCED (FLUSH) / OVERFLOW.
- Backpressure counts member slots and pending windows separately. Duplicates and frames that will
  be rejected need no slot.
- New events: `SOURCE_NEVER_SEEN`, `SOURCE_RECOVERED`, `CLOCK_DOMAIN_MISMATCH`, `AGE_UNCERTAIN`,
  `SKEW_UNCERTAIN`, `STALE_EPOCH`, `WINDOW_ABORTED`, `WINDOW_FLUSHED`.

### Input strictness

- Config:
  - `config_schema = 1` is required;
  - numbers are decimal only;
  - group and fault IDs must be unique;
  - `timeout >= tick`, `retention >= tolerance + max_lateness`, `1 ms <= tick <= 10 s`;
  - I/O errors are checked on load.
- Scenario CSV: exact header, strict digits, 8 fields per row, no empty lines, and fault labels that
  must match a config `[fault]`.
- `config/demo.conf` and `config/normal.conf` were updated for schema 1.

### Logging

- I/O errors are latched; drain, barrier and close return a status.
- `batches.csv` gained `pending_windows` and `pending_capacity`.
- `ref_ns` is printed only for window events.

### Analysis

`tools/analyze_run.py` is rewritten:
- strict mode with `--mode qnx|host` (exit 2 on any violation) and `--allow-incomplete`;
- metrics split by mode and by OK/BUSY;
- `handler` is N/A on the host;
- the actual frames-per-batch distribution;
- indexed, single-assignment, provisional fault attribution.

### Tests and CI

- Every e2e test now judges by exit code, sanitizer output and `cg_runcheck`, never by stdout text.
- Sanitizers run with `halt_on_error=1`.
- New tests:
  - unit tests `time`, `client`, `summary`, `p1`;
  - P0-01 fixtures (`tests/fixtures/`);
  - a real ENOSPC test via `/dev/full`;
  - `runcheck_negative`, `determinism`;
  - `run_qnx_script` (stand-in programs);
  - `analyze_run`.
- `ci/host_ci.sh` runs three builds: ASan/UBSan, Release, clang.
- Logs:
  - the failing regressions before the fixes: `docs/baseline/`;
  - the final host run: `docs/host_test_log.txt`.

### Documentation

- README: status, time model, events, configuration, the QNX run, limitations.
- New: `docs/protocol.md` (rewritten), `docs/run_artifacts.md`, `docs/target_validation.md`,
  `docs/examples/` (a full manifest and both summaries from a host run).

### Known limitations

- No QNX build or run yet.
- A REPLY-phase timeout cannot release the client under `_NTO_CHF_UNBLOCK`; the script watchdog
  covers it.
- The log drain is synchronous and measured; there is no writer thread.
- `fflush` is not durability.
- No `request_id` idempotency.
- Backpressure is conservative for late samples and restart purges.
- Fault attribution is provisional.

## 1.0.0 — initial version

44 files: the core, a host simulator, two QNX programs (`cg_monitor`, `cg_replay`), 8 unit tests and
2 end-to-end tests.
