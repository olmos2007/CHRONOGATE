# Audit resolution — CHRONOGATE independent reviews

**R2 update:** the next local rework is documented in `docs/SWISS_CLOCK_R2_REWORK_RU.md`. The sections below are historical evidence for the earlier revisions, not new QNX results.

This file answers two independent reviews, newest first:

* **Part 2** — "CHRONOGATE — полный реестр слабостей, план исправлений и архитектура «швейцарских часов»" (base revision `8752375`).
* **Part 1** — "CHRONOGATE V2 — независимый технический аудит и ТЗ на исправления".

For each item it gives what changed (file:line), which test proves it, the actual result and what is still open.

---

# Part 2 — Swiss-clock review (base `8752375`, branch `swiss-clock`)

## Read this first

- **Base.** `CHRONOGATE_bundle_audit.py`, revision `8752375` (82 files, SHA-256 `66117b40…f71f71`, as on the review's title page), tagged `base-8752375`. The older v2 bundle was not used. Nothing was rebuilt from scratch: every change is a small commit naming the item it closes (`git log base-8752375..`).
- **Method.** For each defect the reviewer reproduced, a regression test was committed first while it failed. The failing output is kept in `docs/baseline/`:
  - `swiss_p0_before_fix.txt` — P0-01, P0-03, P0-04;
  - `swiss_p0_02_before_fix.txt` — reproduced on `8752375` in a git worktree;
  - `swiss_p0_07_before_fix.txt`.

  P0-06 and P0-10 have **static** evidence only (code lines of `8752375`), because the code involved is QNX-only or a missing field.
- **No QNX run.** There is no `qcc` and no QNX target here, so **every target gate is BLOCKED**, not passed:
  - the QNX programs were only syntax-checked against stub headers;
  - `qnx/Makefile tests` was built and run with the host gcc, which says nothing about QNX.

  The exact steps for the owner of the environment are in `docs/target_validation.md`. A stand-in program is never counted as a QNX result.
- **Status words:**
  - **FIXED-HOST**: changed, with a host test that failed before and passes now;
  - **PARTIAL**: part done, the rest listed;
  - **BLOCKED**: needs the QNX target;
  - **OPEN**: not done;
  - **LIMIT**: a documented limitation kept on purpose.
- **Not changed.**
  - The licence (MIT, `Copyright (c) 2026 CHRONOGATE contributors`): rights, contributors and the contest rules must be checked by the author before any change.
  - The hackathon category: by the official rules this observe-only tool fits *Developer Tooling & Host Tools* better than *Low-level Software*; the author decides.
  - No P2 feature was started.

## P0 — `ID | evidence before | fix | test | actual result | remaining risk`

| ID | Evidence before | Fix (file:line) | Test | Actual result | Remaining risk |
|---|---|---|---|---|---|
| P0-01 generations | CONFIRMED: generation 1 after 3 counted as a 4th restart, aborted the open window, purged samples; 0 after UINT64_MAX accepted as a new epoch (`swiss_p0_before_fix.txt`, 12 failed checks) | `source_boot_id` is a monotonic generation: smaller → STALE_EPOCH with no state change, greater → restart, no wrap (`core/cg_sequence.c:129`, `:133`; contract `include/cg_sequence.h:4`). Restart faults must raise `new_boot_id` (`core/cg_config.c:621`). Admission skips stale frames through the same tracker | `test_swiss`: `tracker_old_generation_is_stale`, `tracker_generation_repeat_and_exhaustion`, `core_old_generation_keeps_state`; `test_config` | FIXED-HOST | No adapter for sources with opaque boot UUIDs (needs a registration step, not in the MVP). The first frame of a session accepts any generation. At UINT64_MAX no further restart is possible in that session (explicit STALE_EPOCH) |
| P0-02 manifest not verified | CONFIRMED on `8752375`: an edited `age_ns` was accepted by `analyze_run`; a second `cg_runcheck` re-sealed the edited run as COMPLETE (`swiss_p0_02_before_fix.txt`) | `cg_runcheck` seals once and never rewrites (`tools/cg_runcheck.c:474`). `--verify` checks schema, status, mode, run_id, the exact file set, sizes, SHA-256 and rows, then all checks, writing nothing (`:387`). `analyze_run` reads every file once, hashes those bytes, parses them, and parses the config from them too (`tools/analyze_run.py:144`). Manifest schema 2. **Bug found by the new check:** `cg_sha256_file` reported the padded length, so every earlier manifest had wrong byte counts (`core/cg_sha256.c:117`) | `manifest_verify`: 13 damaged directories through **both** validators; `test_summary` `sha256_file_size` | FIXED-HOST | A hash is not a signature (no proof of who wrote the manifest). `cg_runcheck` hashes, then re-reads for the checks (the window is documented; Python reads once) |
| P0-03 BACKPRESSURE stall | CONFIRMED: with a member buffer full inside retention and no reference, 144 of 400 frames stayed BUSY for ever; a burst never recovered | A sample no open window needs (`core/cg_alignment.c:152`) that has waited the group timeout is reclaimable (`:170`). Under backpressure a full buffer evicts such samples oldest-first, one `SAMPLE_EVICTED` event each (`:187`). Admission credits exactly these, counting the windows the batch's own references will open (`core/cg_core.c:184`). Windows whose span may have lost samples get `pressure=1` (`core/cg_alignment.c:128`). The config rejects a rate × tolerance envelope the buffer cannot hold (`core/cg_config.c:571`). The client warns if its BUSY budget is below timeout + tick (`qnx/cg_replay/cg_replay.c:353`). Buffers were **not** enlarged | `test_swiss`: `member_without_reference_keeps_flowing` (0 BUSY, 144 counted evictions), `burst_busy_is_bounded_by_timeout`, `needed_samples_survive_pressure` (T22), `window_after_eviction_is_flagged`, `mixed_batch_is_all_or_nothing` (T20); `test_config` envelope | FIXED-HOST | Progress is bounded by timeout + tick only inside the envelope, which is checked only where `rate_hz` is declared. A batch whose own references protect every buffered sample stays BUSY until the client's budget ends (then INCOMPLETE). A reference delayed more than the group timeout behind its members may find its span evicted (`pressure=1`, INCOMPLETE). Late samples and restart purges are still counted conservatively. P1-03 is not fully covered |
| P0-04 close reason lost | CONFIRMED: an OK window closed by TIMEOUT counted `windows_timed_out = 0`; an OVERFLOW close emitted `WINDOW_FLUSHED`; aborted windows were missing from `windows_closed` | Separate status and close reason (`include/cg_types.h:64`, `:73`). One outcome event plus one record per window (`core/cg_alignment.c:281`), counted by status and by reason (`:253`); aborts are recorded too (`:516`). A disconnect closes with DISCONNECT (`core/cg_core.c:456`). New `windows.csv` (`core/cg_log.c:52`); `events.csv` gains `window_id`, `close_reason`; `MEMBER_NOT_READY` replaces `WINDOW_FLUSHED`. Ledger in `server_summary/2` (`core/cg_summary.c:139`), checked by `cg_runcheck` (`tools/cg_runcheck.c:242`) and `analyze_run` (`tools/analyze_run.py:301`) | `test_swiss`: `ok_window_closed_by_timeout_is_counted` (T11), `overflow_is_not_reported_as_flush` (T14), `closed_counts_every_terminal_window`, `disconnect_reason`, `ledger_invariants_under_mixed_traffic`; `runcheck_negative` (row missing, reason changed); `analyze_run` | FIXED-HOST | There is no RESOURCE_PRESSURE close reason, because no window is force-closed for pressure; the `pressure` flag covers that case. The log schema changed on purpose; old readers are refused, and the analyzer was migrated in the same commit |
| P0-05 REPLY blocking | TARGET: the documented QNX semantics of `_NTO_CHF_UNBLOCK` | No channel-flag change made blindly. The server's work between receive and reply is bounded and documented (`docs/protocol.md:110`), and so is the REPLY phase (`docs/protocol.md:173`). A hung monitor is ended by the supervisor (P0-07). The dispatcher/worker design is described, not built | Host: supervisor stand-ins only | BLOCKED (T25–T28) | The real behaviour of this project on QNX is unknown until T26 |
| P0-06 client deadlines | STATIC: `8752375` `qnx/cg_replay/cg_replay.c:369`/`:372` sleep before the deadline check; `:397`/`:399` ignore clock errors (RTT 0); `:438` BUSY pause and `:449` control requests not bounded by the run (`swiss_p0_06_static_evidence.txt`) | Portable budget: `min(run, phase, own limit)` (`core/cg_budget.c:29`); never sleep towards a target beyond the deadline (`:40`). `cg_replay`: sleep guard (`:421`), every attempt clipped (`:461`), control requests in one phase (`:218`), discovery bounded between attempts, a clock or sleep failure is `clock_errors` → ERROR, `ipc.csv` status -2 (`:474`) | `test_budget` (T24 decisions), `test_summary` (clock error → ERROR) | Decisions FIXED-HOST; the `cg_replay` integration is BLOCKED (syntax-checked only) | `name_open` is not covered by `TimerTimeout` (supervisor only, T27). A kernel or file-system stall cannot be cancelled in-process |
| P0-07 validator outside the watchdog | Reproduced with stand-ins: a hung `cg_runcheck` held the run 64 s and it was then marked COMPLETE; a second TERM during cleanup exited and left children running (`swiss_p0_07_before_fix.txt`) | Phases STARTUP, RUN, STOP, VALIDATE, FINALIZE, each limited inside a total budget (`scripts/run_qnx.sh:80`). VALIDATE is supervised (`:163`). Single cleanup that counts later signals and is not interrupted (`:143`, `:146`). Children stopped by PID: TERM, KILL, then reported (`:109`). One config snapshot for both processes (`:211`). `run_status.txt` records the end phase, signals and notes; exit 3 if it cannot be written | `test_run_qnx.sh` (8 cases: `runcheck_hangs` → TIMEOUT in 5 s, `double_signal` → INTERRUPTED with no child left, …) | FIXED-HOST (POSIX sh on Linux) | QNX `sh` wait and signal semantics are BLOCKED (T42, T43 on target) |
| P0-08 synchronous drain | STATIC: the drain runs after `MsgReply` on the server thread (`8752375` `qnx/cg_monitor/cg_monitor.c:107`), with only total/max recorded | `[monitor] drain_budget` (`core/cg_config.c:250`, part of the digest). Every drain feeds a 6-bucket histogram and `drain_over_budget` (`include/cg_summary.h:110`, `qnx/cg_monitor/cg_monitor.c:117`). A failed clock read is `clock_errors`, never 0. Reported by `analyze_run` and `plot_metrics`. **No writer thread**: `docs/adr/0001-log-writer.md` gives the reasons, the switch criteria and the design | `test_log` (T38: a full ring → INCOMPLETE; budget accounting) | PARTIAL: measured and budgeted on the host; the writer decision waits for target numbers (T39, T40 BLOCKED) | 5 ms is a placeholder. A stall inside `fwrite`/`fflush` is bounded only by the supervisor |
| P0-09 no QNX build | TARGET | Checklist rewritten with the T41–T48 mapping and a hackathon gate (`docs/target_validation.md`); the QNX Makefile builds the new modules and tests | `qnx/Makefile tests` with host gcc (15 tests, not a QNX result) | BLOCKED | Everything that depends on QNX |
| P0-10 config not agreed before data | STATIC: `8752375` `include/cg_protocol.h:88`: HELLO carries versions and capabilities only; configs were compared only after the run | Protocol 3 (`include/cg_protocol.h:20`). Canonical digest of the effective config (`core/cg_config.c:37`) in HELLO; the server answers CONFIG_MISMATCH and opens no session (`core/cg_dispatch.c:99`); the client checks HELLO_ACK's digest (`core/cg_client.c:31`). Digest in both summaries, checked against the snapshot (`tools/cg_runcheck.c:543`). The supervisor gives one snapshot to both | `test_dispatch` (`config_mismatch_refused_before_data`, `config_digest_is_canonical`), `test_client`, `runcheck_negative` (`digest_differs`) | FIXED-HOST | The digest covers the parsed config, not the binary version or build flags. Protocol-2 peers are refused (intended) |

## P1 and the other items

| ID | Result | What was done / why not |
|---|---|---|
| P1-01 nearest by nominal time | OPEN (rule documented and tested) | The rule is kept: nearest nominal sample, and the earlier one on a tie. `test_swiss` `ties_and_overlapping_windows` (T15). No comparison yet against a guaranteed-bound rule |
| P1-02 static clock mappings | LIMIT | Fixed mapping, or UNKNOWN. Versions and calibration are P2 |
| P1-03 retention vs overlapping windows | PARTIAL | A shared sample serves overlapping windows (tested). The full retention/watermark invariant set is not done |
| P1-04 correlation by timestamp | FIXED-HOST | `request_id`/`attempt` in protocol 3, `batches.csv` and `ipc.csv`; the analyzer joins by key and refuses ambiguity (`tools/analyze_run.py:281`). Test: `analyze_run` T36, with a **synthetic** qnx-format fixture (analyzer only) |
| P1-05 idempotent replay | PARTIAL / LIMIT | The client still aborts on an unknown outcome. The server refuses a second commit of a request id (`DUPLICATE`, `core/cg_dispatch.c:154`) and a backwards id (`:140`). No reply cache |
| P1-06 several sessions | FIXED-HOST (MVP rule) | One run, one session: `cg_runcheck` requires `sessions == 1`; documented in `docs/protocol.md` |
| P1-07 tick lag under load | BLOCKED | Measured (`tick_interval_max_ns`, `late_ticks`) and drawn next to the drain; the load test is on the target |
| P1-08 return values on target | BLOCKED | — |
| P1-09 permissions and SHUTDOWN | unchanged | Off by default; owner only (tested) |
| P1-10 counter semantics | FIXED-HOST | Counter dictionary and equalities in `docs/run_artifacts.md`, checked by `cg_runcheck` and the analyzer |
| P1-11 heuristic attribution | OPEN | Still provisional, on one labelled scenario |
| P1-12 lost plot and bench tools | FIXED-HOST; target run BLOCKED | `tools/plot_metrics.py` (charts only from verified runs), `scripts/run_qnx_bench.sh` and `tools/bench_summary.py` (every run recorded). Rebuilt on the current schema; the v2 files were never available. Tests: `plot_metrics`, `run_qnx_bench` (stand-ins), `analyze_run` |
| P1-13 parser limits | PARTIAL | New checks: restarts must raise the generation, and the capacity envelope. Existing: line and frame caps, strict numbers, duplicate ids |
| P1-14, P2-01…03 | not started | Excluded on purpose until the P0 target gates pass |

## Acceptance matrix T01–T48

`H` = host, `Q` = QNX target, `B` = both. "PASS (host)" covers only the host part of a `B` item.

| ID | Env | Host evidence | Result |
|---|---|---|---|
| T01 | B | `test_swiss` three generations | PASS (host); Q BLOCKED |
| T02 | B | `test_swiss` `core_old_generation_keeps_state` | PASS (host); Q BLOCKED |
| T03 | H | `test_swiss` repeat and exhaustion | PASS |
| T04 | B | `test_sequence` (8/16/32/64 wrap), `test_swiss` 8-bit wrap | PASS (host) |
| T05 | H | `test_swiss` generation exhaustion; `test_sequence` half range | PASS |
| T06 | H | `test_sequence`, `test_core` | PASS |
| T07 | B | e2e `p0_01_*`, `test_time`, `test_scenario` | PASS (host) |
| T08 | H | `test_p1` mismatch, `test_core` unknown clock | PASS |
| T09 | B | `test_dispatch` `config_mismatch_refused_before_data` | PASS (host); Q BLOCKED |
| T10 | B | `test_dispatch` BAD_VERSION, `test_client` limits | PASS (host) |
| T11 | B | `test_swiss` `ok_window_closed_by_timeout_is_counted` | PASS (host) |
| T12 | B | `test_p1` never-seen and timeout, `test_swiss` silent radar | PASS (host) |
| T13 | B | `test_p1` `timeout_without_traffic` | PASS (host); lag Q BLOCKED |
| T14 | H | `test_swiss` overflow, `test_p1` flush | PASS |
| T15 | H | `test_swiss` `ties_and_overlapping_windows` | PASS (rule documented; P1-01 open) |
| T16 | H | `test_p1` age and skew uncertainty | PASS |
| T17 | B | `test_p1` restarts, `test_swiss` old generation | PASS (host) |
| T18 | H | `test_swiss` `member_without_reference_keeps_flowing` | PASS |
| T19 | B | `test_swiss` `burst_busy_is_bounded_by_timeout` | PASS (host) |
| T20 | H | `test_swiss` `mixed_batch_is_all_or_nothing`, `test_core` | PASS |
| T21 | H | `test_p1` pending overflow, `test_core` drop_oldest | PASS |
| T22 | H | `test_swiss` `needed_samples_survive_pressure`, `window_after_eviction_is_flagged` | PASS |
| T23 | B | `test_summary` (dropped batch → INCOMPLETE), `test_client` BUSY 0/0 | PASS (host) |
| T24 | B | `test_budget` `sleep_target_beyond_deadline` | PASS (decision); replay BLOCKED |
| T25–T28 | Q | — (host: dispatch session/SHUTDOWN rules) | BLOCKED |
| T29 | B | `test_summary` clock error, `test_budget` | PASS (status rule); Q BLOCKED |
| T30–T33, T35 | H | `manifest_verify` | PASS |
| T34 | B | `runcheck_negative` `digest_differs`, `test_dispatch` | PASS (host) |
| T36 | H | `analyze_run` small batches (synthetic qnx format) | PASS |
| T37 | B | e2e `p0_06_io_failure_devfull` | PASS (host); Q BLOCKED |
| T38 | B | `test_log` | PASS (host) |
| T39 | B | no slow-disk harness on the host | OPEN (host), BLOCKED (Q) |
| T40 | Q | — (host: `test_dispatch` `finish_flush`) | BLOCKED |
| T41 | Q | `qnx/Makefile tests` with host gcc (not QNX) | BLOCKED |
| T42 | B | `test_run_qnx.sh` (stand-ins) | PASS (host sh); Q BLOCKED |
| T43 | H | `test_run_qnx.sh` `runcheck_hangs`, `double_signal` | PASS |
| T44 | Q | — (host: `test_summary` `timer_ok` rule) | BLOCKED |
| T45 | Q | host e2e normal/demo; bench runner with stand-ins | BLOCKED |
| T46, T47 | Q | — | BLOCKED |
| T48 | B | `determinism` (host); independent labelled scenarios not written | PARTIAL |

## Checks not executed (owner of a QNX SDP 8.0 environment)

1. **T41.** `make -C qnx clean all tests` with real `qcc`, and the 15 unit tests on the target. T47 is the same for aarch64, if available.
2. **T27.** The day-1 probe, and the decision on `ACCEPT_IO_CONNECT` from what is observed.
3. **T09, T10, T34 on QNX.** A config mismatch refused at HELLO.
4. **T45a/b and T48.** Normal and demo runs: COMPLETE, `--verify` VERIFIED, 7/7 faults, repeatable.
5. **T13 and T44.** No traffic after an open window; a build where the timer fails.
6. **T25 and T26.** SEND and REPLY timeouts. T26 decides whether the documented REPLY-phase limitation holds.
7. **T28, T42, T43.** Kill or signal each process in each phase, and a second signal during cleanup.
8. **T18 and T19 on QNX.** BUSY recovery and eviction under a real tick.
9. **T37–T40.** Full disk, ring overflow, slow disk, FLUSH during a slow drain. These decide on the ADR 0001 writer.
10. **T45 and T46.** The benchmark matrix (`run_qnx_bench.sh`) idle and under load, with QEMU and hardware apart, then 1 h and 6 h runs.

Exact commands and expected results: `docs/target_validation.md`.

## Host results at the end of Part 2

These are the results of `sh ci/host_ci.sh` at `1cbb020`; the full log is `docs/host_test_log.txt`:

* **ASan/UBSan build** (`halt_on_error=1`): 30/30 CTest.
* **Release and clang**: 28/28 each. The two `slow` script tests are excluded there.
* **Warnings**: none (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`).

The 30 tests:

* 15 unit tests (protocol, sequence, clock, alignment, core, dispatch, config, scenario, time, client, summary, p1, swiss, budget, log);
* 8 end-to-end runs;
* `runcheck_negative` and `determinism`;
* two script tests: `run_qnx_script` and `run_qnx_bench`;
* three tool tests: `analyze_run`, `manifest_verify` and `plot_metrics`.

The QNX programs pass a syntax check against stub headers only.

---

# Part 1 — V2 independent audit

This file answers the audit "CHRONOGATE V2 — независимый технический аудит и ТЗ на исправления",
item by item: what changed (file:line), which test proves it, and what is still open.

## Read this first

- **Base of the work.** The audit refers to `CHRONOGATE_bundle_v2(1).py` (48 files). That archive was
  not available here. The rework was done on the v1 repository (44 files, `CHRONOGATE_bundle.py`),
  tagged `v1-baseline` (commit `41005e4`) on branch `audit-rework`. Files the audit names that exist
  only in v2 (`scripts/run_qnx_bench.sh`, the v2 `tools/analyze_run.py`, the v2 summaries) were never
  seen. Their roles are covered by new files: `scripts/run_qnx.sh`, `tools/analyze_run.py`,
  `tools/cg_runcheck.c`, `server_summary.json` / `client_summary.json`. Line numbers quoted by the
  audit refer to v2 and do not match this tree; the line numbers below refer to this tree.
- **Method.** For every item a regression test was written first and committed while it failed
  (`62f867f` for P0; the P1 tests did not even build on the P0 code). The failing output is kept in
  `docs/baseline/regressions_before_fix.txt` and `docs/baseline/p1_regressions_before_fix.txt`.
  Then the smallest patch that makes the test pass.
- **No QNX run.** There is no QNX SDP 8.0 toolchain or target in this environment. The QNX programs
  were compiled only against stub headers (syntax check) and the QNX Makefile was exercised with the
  host compiler (`VARIANT=hostcheck`). Nothing below that depends on QNX kernel behaviour is claimed
  as verified. No QNX API was emulated and counted as a QNX result.
- **Status words.** *Fixed* — changed and proven by a host test. *Fixed in source, target-pending* —
  changed, the host-testable part is tested, the QNX-specific part needs the target run in
  `docs/target_validation.md`. *Partial* — part of the requested change is done, the rest is listed.

## Summary

| ID | Topic | Status |
|----|-------|--------|
| P0-01 | Signed/unsigned time overflow in host | Fixed |
| P0-02 | Batcher loses progress | Fixed |
| P0-03 | Unbounded QNX IPC | Fixed in source, target-pending |
| P0-04 | Timer failure invisible in final status | Fixed in source, target-pending |
| P0-05 | FLUSH/SHUTDOWN and protocol completeness | Fixed in source, target-pending |
| P0-06 | Logs on the same thread, no final reconciliation | Partial (reconciliation done; writer thread not done, drain measured) |
| P0-07 | CTest masks wrong exit code | Fixed |
| P1-01 | Source that never appears | Fixed |
| P1-02 | clock_domain vs mapping | Fixed (domain change forbidden; no mapping revisions) |
| P1-03 | Uncertainty in age/skew | Fixed |
| P1-04 | Boot/session and alignment | Fixed |
| P1-05 | Backpressure and bounded windows | Fixed (backpressure still conservative in two documented cases) |
| P1-06 | CSV and config strictness | Fixed |
| P1-07 | Measurements and report reliability | Fixed (fault attribution stays provisional) |

Host result at the end of the rework: 24/24 CTest under ASan/UBSan (`halt_on_error=1`), 23/23 in
Release and 23/23 with clang (the one `slow` test excluded there), no compiler warnings
(`-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`). Log: `docs/host_test_log.txt`.

---

## P0

### P0-01. Signed time overflow in host — Fixed

Changes:
- One set of checked helpers for all u64 time arithmetic: `cg_u64_add/sub/mul`,
  `cg_u64_add_signed` (core/cg_time.c:30), `cg_u64_round_up` (core/cg_time.c:38),
  `cg_rebase_signed` (core/cg_time.c:69), and `cg_scale_offset` for the replay speed factor.
  Every helper returns an error instead of wrapping.
- A scenario horizon: `max_horizon` in the config (default 24 h, hard limit 30 days,
  `CG_HORIZON_LIMIT_NS`).
- `cg_scenario_validate` (simulator/cg_scenario.c:203) checks every row before the run. Send and
  capture offsets must lie within ± the horizon, so `t0 + send` and `t0 + capture` are always
  representable. Sequences must fit the source's bit width. Fault labels must match a `[fault]` in
  the config.
- The host simulator validates before it opens any output (host/cg_host_sim.c:203). It shifts the
  virtual t0 so that a negative capture offset is a valid but anomalous timestamp
  (host/cg_host_sim.c:207), instead of wrapping below the epoch.
- Catch-up ticks are bounded (`MAX_CATCHUP_TICKS = 100000`, host/cg_host_sim.c:68).
- The QNX replay runs the same validation before it connects (qnx/cg_replay/cg_replay.c:292).

Malformed versus anomalous: a value that cannot be represented, or lies beyond the horizon, is a
scenario error (exit 2, no run). A representable but anomalous timestamp — capture before the
session epoch, or in the future — is replayed, and the monitor reports it as an event.

Tests:
- unit `time`: `test_add_sub_mul`, `test_add_signed_extremes`, `test_scale_and_rebase`.
- unit `scenario`: `test_validate`.
- e2e `p0_01_capture_int64_max`, `p0_01_capture_int64_min`, `p0_01_send_uint64_max`: must fail with
  a scenario error. Before the fix: UBSan for INT64_MAX; silent exit 0 for INT64_MIN and UINT64_MAX.
- e2e `p0_01_capture_before_epoch`: must complete.
- Fixtures: `tests/fixtures/p0_01_*.csv`.

### P0-02. Batcher loses progress — Fixed

Changes:
- `cg_u64_round_up` computes `t + (p - t % p)` with a checked add (core/cg_time.c:38).
- `cg_batcher_next` (replay/cg_batcher.c:17) returns one of three results:
  - `CG_BATCH_EOF`;
  - `CG_BATCH_READY`, which always carries n ≥ 1;
  - `CG_BATCH_RANGE_ERROR`.

  An empty FRAME_BATCH can no longer be produced, and the cursor cannot stall. Both host
  (host/cg_host_sim.c:280) and replay use this API.

Tests:
- unit `time` `test_round_up`.
- unit `scenario`: `test_batcher`, and `test_batcher_extremes` (`send_offset_ns = UINT64_MAX`,
  `period = 10`, the exact case from the audit).
- e2e `p0_01_send_uint64_max`.

### P0-03. Unbounded QNX IPC — Fixed in source, target-pending

Changes:
- `ipc_call` (qnx/cg_replay/cg_replay.c:161) is the only place the client calls `MsgSend`. Each call:
  - arms `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &ns, NULL)`;
  - zeroes the reply buffer;
  - checks the returned reply length.
- A timeout or a transport error is an *unknown outcome*: the client never resends that batch, and
  the run ends INCOMPLETE (qnx/cg_replay/cg_replay.c:411). No `request_id` idempotency in this MVP.
- Retries happen only after an explicit BUSY with `accepted == rejected == 0`, are bounded by a
  count and a deadline (qnx/cg_replay/cg_replay.c:396), and check the stop flag first.
- A run deadline covers the whole run (qnx/cg_replay/cg_replay.c:372).
- FLUSH/GET_STATS are sent only after a clean data phase (qnx/cg_replay/cg_replay.c:443). After an
  error or SIGINT they are skipped.
- `scripts/run_qnx.sh` has:
  - bounded waits for each process (scripts/run_qnx.sh:55);
  - a trap for INT/TERM that stops only its own children, TERM then KILL after 3 s
    (scripts/run_qnx.sh:108);
  - statuses TIMEOUT and INTERRUPTED.
- `_NTO_CHF_UNBLOCK` policy, documented at qnx/cg_replay/cg_replay.c:17 and
  qnx/cg_monitor/cg_monitor.c:134:
  - The monitor's channel gets `_NTO_CHF_UNBLOCK` from `name_attach`, so a timeout in the REPLY
    phase only sends the server an unblock pulse. The client stays blocked until the server replies.
  - The monitor never holds a reply: every request is answered before the next `MsgReceive`.
  - A stopped or hung monitor is therefore caught by the script watchdog, not by the client timeout.
  - This is an expectation from the documentation and must be confirmed on the target (T08b).

Host tests (logic only, no QNX):
- unit `client`: every ACK check.
- `run_qnx_script` with stand-in programs: complete, replay fails, runcheck fails, replay hangs →
  TIMEOUT, monitor ignores SIGINT → TIMEOUT, monitor fails at start-up.

Target tests still open: T08, T08b, T09, T13.

### P0-04. Timer failure invisible — Fixed in source, target-pending

Changes:
- Start-up is all-or-nothing:
  - steps checked: `sigaction` (qnx/cg_monitor/cg_monitor.c:225), clock read, `name_attach`, the
    self side-channel `ConnectAttach`, `timer_create` and `timer_settime`
    (qnx/cg_monitor/cg_monitor.c:241);
  - any failure ends the process non-zero through the single cleanup path
    (qnx/cg_monitor/cg_monitor.c:361) with an INCOMPLETE `server_summary.json` (`timer_unavailable`);
  - no receive-timeout fallback was added.
- A tick handler (qnx/cg_monitor/cg_monitor.c:141) reads the monotonic clock itself and does not
  count pulses. It records the scheduling lag (min/mean/max; `cg_tick_stats_update`,
  include/cg_summary.h:96).
- `timer_ok == 0` blocks COMPLETE (core/cg_summary.c:118).
- Test build switch `TEST_FAIL_TIMER=1` (qnx/Makefile) simulates a `timer_create` failure.

Host tests:
- unit `summary` `test_server_status`: `timer_ok = 0` gives INCOMPLETE.
- unit `p1` `test_timeout_without_traffic`: a reference frame, then only ticks, then the window
  closes by timeout. This is the core logic of T05; the QNX pulse path is not exercised.

Target tests still open: T04, T05.

### P0-05. FLUSH/SHUTDOWN and protocol completeness — Fixed in source, target-pending

Changes (protocol version 2, docs/protocol.md):
- **Reply-length contract** (include/cg_protocol.h:16):
  - the server passes the exact reply size as the `MsgReply` status;
  - the client takes `MsgSend`'s return value as the received length;
  - `cg_validate_reply(buf, received_len, type, size)` requires `received_len == size`
    (core/cg_dispatch.c:277);
  - capacity is never used as length; a violation is `EBADMSG`.
- **Field checks** (core/cg_client.c):
  - HELLO_ACK (:19): version, `max_batch`, `max_wire_bytes`, known capability bits;
  - BATCH_ACK (:32): status, and `accepted + rejected == frames sent` on OK; on BUSY both must be 0;
  - `queue_depth ≤ capacity`;
  - FLUSH_ACK (:66), STATS_REPLY, SHUTDOWN_ACK;
  - reserved fields must be zero; unknown state and capability bits are rejected (masks at
    include/cg_protocol.h:165).
- **FLUSH split.** FLUSH_ACK carries `flush_flags`:
  - `CORE_DONE` (0x1) — the core closed every window;
  - `LOGS_DRAINED` (0x2) — the monitor drained the log rings to stdio *before* replying
    (barrier: qnx/cg_monitor/cg_monitor.c:322; `cg_server_finish_flush`, core/cg_dispatch.c:243).

  Persistence and completeness are confirmed only by `server_summary.json` and the manifest, not by
  the ACK.
- **SHUTDOWN**:
  - compiled out by default (`DEMO_SHUTDOWN=0`);
  - when enabled, accepted only from the session owner (core/cg_dispatch.c:198), others get
    FORBIDDEN;
  - leads to the same single cleanup path.
- **MsgReply failure**: a failed `MsgReply` is counted (`reply_errors`,
  qnx/cg_monitor/cg_monitor.c:329), and any non-zero count makes the server status INCOMPLETE.
- **Frames sent vs validated.** The client's summary counts `frames_sent` and `frames_accepted`
  separately; a run with a transport violation cannot be COMPLETE (core/cg_summary.c:181).

Tests:
- unit `client`: `test_hello`, `test_batch`, `test_flush_stats_shutdown`.
- unit `dispatch`: `test_shutdown_policy`, `test_transport_errors`, `test_session_flow`.
- unit `protocol`, and unit `summary` `test_client_status`.

Target tests still open: T11, SHUT.

### P0-06. Logs and final reconciliation — Partial

Done:
- I/O errors are latched (core/cg_log.c:14). The monitor stops serving on an I/O error
  (qnx/cg_monitor/cg_monitor.c:293) and its status is INCOMPLETE with reason `io_error`, instead
  of looping on.
- On DISCONNECT the monitor runs the log barrier (core/cg_log.c:136) — a drain plus `fflush`,
  bounded by the ring sizes. `cg_log_close` (core/cg_log.c:157) reports the result of
  `fflush`/`fclose`, plus `fsync` with `--fsync`.
- `server_summary.json` is written atomically (tmp + rename, core/cg_summary.c:87). It carries
  session, run_id, processed and rejected frames, BUSY, dropped records and batches, `io_errno`,
  flush and close results, stop reason, tick lag and drain cost.
- After both processes have ended, `cg_runcheck` validates the run directory and writes
  `manifest.json` with the SHA-256 of each file. It checks:
  - every file must be a regular file (tools/cg_runcheck.c:249);
  - CSV header, column count, run_id on every row, final newline (tools/cg_runcheck.c:172);
  - counts reconciled between the CSVs and both summaries.

  The manifest is written at tools/cg_runcheck.c:329. `run_qnx.sh` reports COMPLETE only if all
  three — monitor, replay and runcheck — succeed.
- Cost measured. `drain_measured`, from qnx/cg_monitor/cg_monitor.c:107, records the time of the
  drain after each reply (count, mean, max) in the server summary.
- Durability wording. The docs (docs/run_artifacts.md) say that `fflush` hands data to the OS and
  does not survive power loss. `--fsync` is an explicit, separate mode.

Not done:
- **No writer thread.** The drain stays synchronous on the server thread. It runs after `MsgReply`,
  so it delays the next `MsgReceive` and timer pulses by the measured amount. The audit allowed
  "measure first"; a bounded-queue writer thread is a later step and was not attempted, to avoid
  moving the unsynchronised `cg_log_t` to another thread.

Tests:
- e2e `p0_06_io_failure_devfull`: the log goes to `/dev/full` and gives a real ENOSPC; the run must
  exit non-zero although it still prints the STATS line. Before the fix this exited 0.
- `runcheck_negative`: missing file, client INCOMPLETE, truncated events.csv, rows of a foreign run,
  config edited after the run, wrong anomaly count — every one must be rejected.
- unit `summary`.

Target test still open: T12 (full file system on the target).

### P0-07. CTest masks a wrong exit code — Fixed

Changes:
- No test uses `PASS_REGULAR_EXPRESSION` any more. End-to-end tests run through
  `tests/e2e/run_case.cmake` (registered by `cg_add_e2e`, CMakeLists.txt:64), which requires all of:
  - the expected exit code (0, or non-zero for `failure` cases);
  - no sanitizer report on stderr;
  - `cg_runcheck` accepting the run directory, which means valid JSON, complete CSVs, counts that
    reconcile, and the expected anomaly count.
- The sanitizer environment sets `halt_on_error=1` for ASan and UBSan (CMakeLists.txt:62).
- Negative tests prove the checks can fail:
  - `p0_06_io_failure_devfull` (CMakeLists.txt:102);
  - the three `p0_01` failure cases;
  - `runcheck_negative`.
- `ci/host_ci.sh` runs three builds:
  - ASan/UBSan Debug, all tests;
  - Release;
  - clang without sanitizers (no clang ASan runtime here).

Test: the whole suite. T20 is `p0_06_io_failure_devfull`.

---

## P1

### P1-01. Source that never appears — Fixed

- Source lifecycle: NEVER_SEEN → ACTIVE → SILENT → ACTIVE (`SOURCE_RECOVERED`) → DRAINED
  (core/cg_core.c:231).
- `cg_core_begin_session` records the session start (core/cg_core.c:44). The tick
  (core/cg_core.c:382) raises `SOURCE_NEVER_SEEN` once per source after `first_arrival_timeout`.
  That timeout defaults to `silence_timeout`; 0 disables it.
- After FLUSH all sources are DRAINED (core/cg_core.c:439), so waiting for the end of the run raises
  no false silence events.
- Tests (unit `p1`): `test_never_seen_and_recovered`, `test_drained_after_flush`.

### P1-02. clock_domain vs mapping — Fixed (contract: domain change is forbidden)

- A frame whose `clock_domain_id` differs from its source's configured domain is rejected
  (`CLOCK_DOMAIN_MISMATCH`, core/cg_core.c:213). The check runs before any sequence or alignment
  state changes.
- Mappings come only from the config: kind, scale, offset, uncertainty. The first arrival is never
  used as a calibration.
- An UNKNOWN domain disables age and skew for that source and gives no fictitious monotonic time
  (core/cg_clock.c:35).
- Not done: mapping *revisions* (re-calibration during a run). With the domain change forbidden,
  the MVP does not need them.
- Test: unit `p1` `test_domain_mismatch_rejected_before_sequence`; unit `core`
  `test_unknown_clock_and_source` (updated: mismatch is now a rejection).

### P1-03. Uncertainty in age/skew — Fixed

- Every sample carries `unc_ns`, its timestamp uncertainty plus the mapping uncertainty
  (include/cg_alignment.h:28).
- Age (core/cg_core.c:322): the interval is nominal ± uncertainty, against the limit.
  - Proven violation (lower bound > limit) → `AGE_EXCEEDED`.
  - Limit inside the interval → `AGE_UNCERTAIN`.
- Skew (core/cg_alignment.c:154, :209) uses a lower and an upper bound on the true skew; a skew
  that may or may not exceed the limit → `SKEW_UNCERTAIN`.
- Arithmetic saturates. Unknown time disables both checks.
- Tests (unit `p1`): `test_age_uncertainty`, `test_skew_uncertainty` (boundaries included).

### P1-04. Boot/session and alignment — Fixed

- A new `boot_id` starts a new epoch (core/cg_core.c:285 → `cg_align_source_restart`,
  core/cg_alignment.c:375):
  - reference restart: every pending window of the group closes as `WINDOW_ABORTED`;
  - member restart: that member's retained samples are purged.

  Old and new epochs are never mixed.
- A late packet of the previous boot is rejected as `STALE_EPOCH` (core/cg_core.c:223,
  core/cg_sequence.c:133). It does not roll the epoch back.
- Close reasons are now distinct (core/cg_alignment.c:182): READY, TIMEOUT (real expiry), FORCED
  (`WINDOW_FLUSHED` on FLUSH), OVERFLOW.
- Tests (unit `p1`):
  - `test_member_restart_purges_old_epoch`;
  - `test_reference_restart_aborts_windows`;
  - `test_old_boot_packet_is_stale_epoch`;
  - `test_flush_is_not_timeout`.

### P1-05. Backpressure and bounded windows — Fixed, with documented conservatism

- The dry-run check before a batch is admitted counts member slots and pending windows
  separately:
  - `frame_needs_slot` (core/cg_core.c:124) skips duplicates, stale-epoch frames, mismatched domains
    and frames that will be rejected;
  - `batch_fits` (core/cg_core.c:155) checks both limits.

  With `overflow_policy = backpressure` a batch that does not fit gets BUSY with no state change
  (all-or-nothing).
- Under `drop_oldest` a full window table closes the oldest window with the explicit reason
  OVERFLOW (core/cg_alignment.c:315); before, it was forced silently.
- `pending_windows` and `pending_capacity` are reported separately from member `queue_depth`
  (STATS_REPLY, batches.csv).
- Still conservative:
  - a late sample that will be dropped by retention still counts as needing a slot;
  - the slots freed by a restart purge inside the same batch are not credited.

  Both can only produce an unnecessary BUSY, never an overflow.
- Tests:
  - unit `p1`: `test_duplicates_do_not_need_slots`, `test_pending_window_overflow`;
  - unit `core`: `test_backpressure_is_atomic`, `test_drop_oldest_policy`.

### P1-06. CSV and config — Fixed

Config:
- `config_schema = 1` is required (core/cg_config.c:434).
- Numbers are decimal only (core/cg_config.c:60).
- Group and fault IDs must be unique (core/cg_config.c:486, :522).
- Value rules, each with checked arithmetic:
  - `timeout ≥ tick` (core/cg_config.c:490);
  - `retention ≥ tolerance + max_lateness` (core/cg_config.c:495);
  - `1 ms ≤ tick ≤ 10 s`;
  - `duration ≤ max_horizon ≤ 30 days`.
- `ferror` and `fclose` are checked on load (core/cg_config.c:394).

Scenario CSV:
- The header must match exactly (replay/cg_scenario_io.c:98).
- Strict digit parsing: no leading spaces, no sign on unsigned fields (replay/cg_scenario_io.c:54).
- Exactly 8 fields per row, no empty lines.
- A line limit (512 bytes) and a frame-count limit.
- Fault labels must be known, and must match a `[fault]` in the config.

Run directory:
- The config snapshot and the scenario are copied into the run directory and hashed in the manifest
  together with the run_id.
- `cg_prepare_run_dir` (core/cg_runio.c:53) refuses a non-empty run directory unless `--overwrite`
  is given, and `cg_check_new_file` (core/cg_runio.c:80) refuses to overwrite outputs, so an input
  CSV or an earlier run is never overwritten by default.
- `run_id` is restricted to `[A-Za-z0-9._-]{1,63}`.

Memory: the static memory figure is in the README (core ≈ 150 KB, log rings ≈ 2 MB, measured on the
host). The target figure must be measured on the device.

Tests:
- unit `config`: `test_strict_rules`, `test_errors_are_specific`.
- unit `scenario`: `test_csv_strict`, `test_csv_roundtrip`.

### P1-07. Measurements and report reliability — Fixed (attribution provisional)

`tools/analyze_run.py`, rewritten:
- Strict validation (tools/analyze_run.py:150):
  - `--mode qnx|host`;
  - required columns, numeric fields, a single run_id, status COMPLETE in both summaries and the
    manifest;
  - a host run is not accepted as a QNX run;
  - exit code 2 on any violation. `--allow-incomplete` analyses anyway and says so.
- Metrics (tools/analyze_run.py:199):
  - p50/p95/p99/max reported separately for core time on OK and on BUSY, handler time, IPC RTT on
    OK and on BUSY;
  - handler is `N/A` on host, not a copy of core time;
  - server and client rows are correlated through `server_receive_ns`;
  - the actual frames-per-batch distribution and age per source are reported, so `-b` without `-p`
    is visible.
- Scoring (tools/analyze_run.py:229):
  - an indexed, ordered list of primary event types per fault kind;
  - each consequence is assigned once, to the nearest fault (same source first);
  - window events are placed by `ref_ns`, so nothing is counted twice.

  Fault IDs are used only by the analyzer, never fed to the monitor.

Tests (`analyze_run`):
- demo: 7/7 faults matched, no unattributed anomaly, the unknown camera clock explained by config,
  every anomaly attributed exactly once;
- normal: 0/0;
- strict mode rejects a host run as QNX, rows of another run, a run without manifest, and a
  non-numeric field.

Open: attribution is a heuristic over one labelled scenario (`demo`). Independent labelled scenarios
(T19) are not written yet.

---

## Acceptance matrix T01–T20

| ID | Requirement | Host evidence | Target |
|----|-------------|---------------|--------|
| T01 | Original tests pass | the 8 original unit tests plus e2e normal and demo, inside 24/24 (ASan/UBSan) | open (target unit tests) |
| T02 | Signed capture extremes, negative epoch | `time`, `scenario` `test_validate`, e2e `p0_01_capture_*` | — |
| T03 | Batch offset/period rounding | `time` `test_round_up`, `scenario` `test_batcher_extremes`, e2e `p0_01_send_uint64_max` | — |
| T04 | Timer fails at start-up | `summary` `test_server_status` (status rule only) | **open** |
| T05 | No packets after reference | `p1` `test_timeout_without_traffic` (core logic) | **open** |
| T06 | Source never sends | `p1` `test_never_seen_and_recovered` | — |
| T07 | Client stops / disconnects | `dispatch` `test_unclean_disconnect_and_version`, `core` `test_duplicate_restart_and_disconnect` | **open** |
| T08 | Server does not answer | `run_qnx_script` (stand-ins: hang → TIMEOUT) | **open** (T08, T08b) |
| T09 | BUSY limit and recovery | `core` `test_backpressure_is_atomic`, `client` `test_batch` (BUSY must be 0/0) | **open** |
| T10 | Pending window overflow | `p1` `test_pending_window_overflow`, `core` `test_drop_oldest_policy` | — |
| T11 | Malformed ACK / FLUSH refusal | `client` (all), `dispatch` `test_transport_errors`, `summary` `test_client_status` | **open** |
| T12 | Write/flush/close failure | e2e `p0_06_io_failure_devfull`, `runcheck_negative` | **open** |
| T13 | SIGINT/SIGTERM in each phase | `run_qnx_script` (stand-ins) | **open** |
| T14 | boot_id / clock domain change | `p1` restart, stale-epoch and mismatch tests | — |
| T15 | Uncertainty crosses threshold | `p1` `test_age_uncertainty`, `test_skew_uncertainty` | — |
| T16 | Two identical replays | `determinism` (host: identical normalised event sets) | **open** |
| T17 | QNX native normal/demo | — | **open** |
| T18 | Analysis of an incomplete/mixed run | `analyze_run` strict cases, `runcheck_negative` | — |
| T19 | Independent labelled scenarios | `analyze_run` on demo only | partial |
| T20 | Host regression with I/O failure | e2e `p0_06_io_failure_devfull` | — |

## Unconfirmed target tests

Nothing in this list has been run. Each needs QNX SDP 8.0 and a target (or a QEMU image, recorded
as such). Exact commands and expected results are in `docs/target_validation.md`.

1. Build of `cg_monitor`, `cg_replay`, `cg_runcheck` and the unit tests with qcc. Clean rebuild when
   flags change (the build.flags stamp) and when headers change (`-MMD -MP`).
2. Day-1 probe: `name_attach`/`name_open`, HELLO, and what `_IO_CONNECT` actually needs. Choose
   `ACCEPT_IO_CONNECT` only from that observation.
3. All unit tests on the target (T01).
4. T17a/T17b: `run_qnx.sh` with normal and demo configs → COMPLETE, manifest, 1 anomaly / 7 of 7
   faults.
5. T16: the demo run repeated gives the same event types and counts.
6. T05: one reference frame, no traffic → `WINDOW_TIMEOUT` within timeout + tick + measured lag.
7. T04: a `TEST_FAIL_TIMER=1` build fails at start-up with an INCOMPLETE summary.
8. T07: `kill -KILL` of the replay mid-run → DISCONNECT handled, monitor keeps serving.
9. T08: the monitor is stopped (`SIGSTOP`) before HELLO → the client times out in the SEND phase.
10. T08b: the monitor is stopped while the client is REPLY-blocked → the client stays blocked
    (`_NTO_CHF_UNBLOCK`), the script watchdog ends the run as TIMEOUT. This confirms or refutes the
    documented limitation.
11. T09: small buffers, `-b 32 -x 0` → bounded BUSY retries, no partial commit.
12. T11: malformed FRAME_BATCH → `MsgError(EINVAL)`; the monitor keeps running.
13. T12: full log file system → `io_error`, both statuses and `run_status.txt` INCOMPLETE.
14. T13: SIGINT/SIGTERM to each process in each phase (start, data, FLUSH) → no hang, one cleanup.
15. SHUT: `DEMO_SHUTDOWN=1`; SHUTDOWN from the owner is accepted, from another client it is
    FORBIDDEN.
16. Measurements, only after 1–15 pass:
    - IPC RTT, handler time, core time, tick lag, drain cost, queue depth, CPU and RAM;
    - QEMU and hardware recorded separately;
    - no WCET or deadline claim from sampled percentiles.

## Remaining risks

- Behaviour of the QNX kernel, the timer and the file system is untested; see the list above.
- A REPLY-phase timeout cannot release the client under `_NTO_CHF_UNBLOCK`; the script watchdog is
  the safety net.
- The log drain is synchronous and measured, with no writer thread. `fflush` is not durability.
- No `request_id` idempotency: an unknown outcome ends the run instead of resending.
- Backpressure is conservative in two cases (late samples, restart purges).
- Fault attribution is provisional and checked against one labelled scenario.
