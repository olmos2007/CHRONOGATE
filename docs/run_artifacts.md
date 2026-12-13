# Run artefacts, their schemas and the invariants between them

One run is one directory (`RUN_DIR`) and one session.

* **Creation.** `cg_monitor` creates the directory and refuses an existing non-empty one (`--overwrite` forces it). `cg_replay` refuses to replace its own files.
* **Status.** A run is COMPLETE only if `cg_runcheck` seals it. Exit codes and summaries are inputs to that check, not a substitute for it.
* **Sealing.** After sealing, the directory is treated as immutable. `cg_runcheck` never rewrites a manifest, and `cg_runcheck --verify` and `analyze_run.py` reject any later change (P0-02).

| File | Written by | Content |
|---|---|---|
| `config.conf` | monitor (host: host_sim) | copy of the configuration snapshot used by both processes |
| `scenario.csv` | replay (host: host_sim) | every frame the client planned to send (input CSV schema) |
| `events.csv` | monitor | one row per event |
| `windows.csv` | monitor | one row per terminally closed alignment window (P0-04) |
| `batches.csv` | monitor | one row per FRAME_BATCH attempt received (including BUSY and DUPLICATE) |
| `ipc.csv` | replay (QNX only) | one row per `MsgSend` attempt |
| `server_summary.json` | monitor | counters, ledger, stop reason, status |
| `client_summary.json` | replay | counters, status |
| `manifest.json` | `cg_runcheck` (once) | final status, reasons, size + SHA-256 (+ rows) of every expected file |
| `run_status.txt` | `scripts/run_qnx.sh` | status, end phase, exit codes, signals, notes |
| `monitor.out`, `replay.out`, `runcheck.out` | `scripts/run_qnx.sh` | stdout/stderr of each program (diagnostics, not sealed) |

All JSON files are written to `<name>.tmp` and then renamed, which is atomic on POSIX.

* **Durability.** `--fsync` adds `fsync()` before the rename and at log close. Without it, data is only handed to the OS, which does not survive power loss. Even `--fsync` is no proof against every storage failure.
* **Integrity.** Hashes prove consistency with the stored manifest. They do not prove who wrote the manifest: there is no signature.

## events.csv

`run_id,session_id,batch_id,event_type,source_id,group_id,clock_domain,boot_id,sequence,capture_raw,capture_ns,arrival_ns,map_valid,uncertainty_ns,age_ns,ref_ns,value,window_id,close_reason`

Optional columns:

* `capture_ns` is empty when the time is not comparable (`map_valid=0`).
* `age_ns` is empty when it is unknown.
* `ref_ns` is set only for alignment events (`group_id > 0`).
* `window_id` and `close_reason` are set on every event tied to a window.
  * **Outcome events.** `ALIGN_OK`, `SKEW_EXCEEDED`, `SKEW_UNCERTAIN`, `ALIGN_INCOMPLETE` and `WINDOW_ABORTED`: exactly one per window.
  * **Selection events (V3.3).** `WINDOW_MEMBER`: one per selected sample of a closing window, the reference first, then the selected members in group order, all before the outcome event. `capture_ns` and `uncertainty_ns` are the sample's, `sequence` and `boot_id` identify it, `value` is its distance to the reference (0 for the reference). An aborted window has none. Both validators re-measure the window's `skew_ns`, `skew_lower_ns` and `skew_upper_ns` from these events (C by running extremes, Python by brute force over all pairs) and reject a selection that is out of order, outside the group or its tolerance, or that does not reproduce the row. `tools/window_card.py` shows them.
  * **Member detail events.** `MISSING_SAMPLE`, `NO_MATCH_IN_WINDOW`, `WINDOW_TIMEOUT` (a member not ready when the full timeout ran out) and `MEMBER_NOT_READY` (a member not ready at an early close: FLUSH, OVERFLOW or DISCONNECT).

The meaning of `value` per event type is given in `include/cg_types.h`. `boot_id` is the source's generation (monotonic, P0-01).

## windows.csv (P0-04; V3.3 schema /3)

`run_id,session_id,group_id,window_id,ref_source,ref_ns,ref_sequence,ref_boot_id,created_arrival_ns,closed_arrival_ns,status,close_reason,members,matched,skew_ns,skew_lower_ns,skew_upper_ns,pressure,evidence,verdict,evidence_flags`

Runs with schema /2 (V3.2) have the first 18 columns only; see "Legacy runs" below.

* **`status`.** One of `OK`, `SKEW_EXCEEDED`, `SKEW_UNCERTAIN`, `INCOMPLETE` or `ABORTED`. This is the quality of the result.
* **`close_reason`.** One of `READY`, `TIMEOUT`, `FLUSH`, `OVERFLOW`, `RESTART` or `DISCONNECT`. This is why the window ended, and it is independent of `status`: `OK/TIMEOUT` is legal.
* **Skew fields.** `skew_*` are empty unless every member matched. `skew_lower_ns` and `skew_upper_ns` are the conservative bounds given by the timestamp and mapping uncertainty.
* **`evidence`** (V3.3). `COMPLETE`, `PARTIAL` or `UNKNOWN` (ABORTED windows only): whether a recorded loss, a breach of the reference's lateness contract or an early close could have changed the selection. Rules: `docs/protocol.md` "Window evidence and verdict".
* **`evidence_flags`** (V3.3). Bit set: 1 LOSS (a significant retention/eviction/overflow loss), 2 CONTRACT (the window's reference broke its lateness contract and a contract-excluded sample near it was given up), 4 MERGED (decided on a widened ledger interval: conservative), 8 EARLY_CLOSE (OVERFLOW/DISCONNECT before a member's watermark passed). `COMPLETE` iff 0.
* **`verdict`** (V3.3). Contract `max_skew` of the window: `PASS` only for `OK`+`COMPLETE`, `FAIL` only for `SKEW_EXCEEDED`+`COMPLETE`, `INDETERMINATE` otherwise. A function of `status` and `evidence` only; both validators recompute it.
* **`pressure`.** Kept for compatibility: `1` iff `evidence_flags` has LOSS or CONTRACT. In V3.2 it was a heuristic over the last 32 losses that missed late samples dropped without record (N32-01).
* **Immutability.** A window's row is final: late data never changes it.

## batches.csv

`run_id,session_id,batch_id,request_id,attempt,frames,accepted,rejected,status,arrival_ns,core_ns,handler_ns,queue_depth,queue_capacity,pending_windows,pending_capacity`

* `batch_id` is the server's own counter.
* `(request_id, attempt)` is the client's key: the correlation key with `ipc.csv` (P1-04).
* `core_ns` is measured around the core call.
* `handler_ns` runs from receive to just before `MsgReply`. It exists on QNX only; in host mode it is `0` because there is no transport, and it must be reported as N/A.

## ipc.csv (QNX)

`run_id,request_id,frames,attempt,status,send_offset_ns,round_trip_ns,server_core_ns,server_receive_ns,accepted,rejected,queue_depth`

* **`status`.** The BATCH_ACK status; `-1` when no valid reply arrived; `-2` when the client's clock failed (the measurement is void, P0-06).
* **`round_trip_ns`.** Measured around `MsgSend()`. It includes the REPLY wait, so it is not the server's handler time.
* **Joining.** Join with `batches.csv` on `(request_id, attempt)`. A duplicate key is refused explicitly.
* **Reporting.** Report BUSY attempts and successful attempts separately.

## server_summary.json (`chronogate.server_summary/3`)

`status` is COMPLETE only if all of these hold:

* the stop reason is `signal`, `shutdown` or `end_of_run` (host);
* no log I/O error;
* logs closed cleanly;
* no dropped log record (events, batches or windows);
* no failed `MsgReply`;
* no duplicate request;
* no clock error;
* the timer was running;
* at least one session;
* the window ledger adds up: by-status and by-reason counts each equal `windows_closed`, and `log_windows_written + log_windows_dropped == windows_closed`.

Other fields:

* **Identity and stop:** `stop_reason`, `config_sha256` (file bytes), `config_digest` (canonical, P0-10), `config_mismatches`, `duplicate_requests`, `sessions`.
* **Retention envelope (V3.3, S32-01):** `capacity_envelope` = `VERIFIED` (every group member's `ceil(rate_hz × (retention + tolerance)) + 2` fits its 256 slots), `UNDECLARED` (some member has no `rate_hz`) or `EXCEEDED`. Both validators recompute it from the sealed `config.conf`. `strict_backpressure` refuses to start unless it is `VERIFIED` (`RETENTION_ENVELOPE`); the other policies print a warning before the start and record their losses in the ledger. It is a declared design envelope, not a measured rate.
* **Traffic and events:** `batches`, `busy_batches`, `frames_received/accepted/rejected`, `events_total`, `anomalies_total`.
* **Log:** `log_events_written`, `log_batches_written`, `log_windows_written`, `log_*_dropped`, `io_errno`, `log_close_ok`, `fsync`.
* **Windows:**
  * `windows_closed`;
  * `windows_status_<OK|SKEW_EXCEEDED|SKEW_UNCERTAIN|INCOMPLETE|ABORTED>`;
  * `windows_reason_<READY|TIMEOUT|FLUSH|OVERFLOW|RESTART|DISCONNECT>`;
  * `windows_evidence_<COMPLETE|PARTIAL|UNKNOWN>`, `windows_verdict_<PASS|FAIL|INDETERMINATE>` (V3.3; each sums to `windows_closed`);
  * `samples_evicted` (P0-03);
  * `samples_lost_<RETENTION|EVICTED|OVERFLOW|CONTRACT>` (V3.3, exact per reason), `ledger_merges`, `ref_contract_violations`.
* **Transport:** `reply_errors`, `system_messages`.
* **Timer:** `timer_ok`, `ticks`, `late_ticks` (an interval longer than 2 periods), `tick_interval_max_ns`, `ticks_compressed` (host only).
* **Log drain (P0-08):**
  * `drain_count`, `drain_ns_total`, `drain_ns_max`;
  * `drain_budget_ns`, `drain_over_budget`;
  * `drain_le_10us`, `drain_le_100us`, `drain_le_1ms`, `drain_le_10ms`, `drain_le_100ms`, `drain_gt_100ms`;
  * `clock_errors`.
* **Memory and windows:** `pending_windows_max`, `core_static_bytes`, `log_static_bytes`.

## client_summary.json (`chronogate.client_summary/3`)

`status` takes one of five values:

* `COMPLETE`;
* `INCOMPLETE`;
* `INTERRUPTED` (SIGINT/SIGTERM);
* `TIMEOUT` (run deadline);
* `ERROR` (could not start, connect or say HELLO, including a config mismatch, or a clock error).

COMPLETE requires all of these:

* every planned frame sent in an OK batch;
* `accepted + rejected == sent`;
* no IPC timeout or error, no protocol violation, no dropped batch;
* FLUSH OK with `LOGS_DRAINED`;
* GET_STATS OK;
* the client log written.

Fields:

* **Frames:** `frames_planned/sent/accepted/rejected`.
* **Client automaton (V3.3, `core/cg_client_fsm.c`):** `outcome` (COMPLETE, INCOMPLETE, STRICT_STOP, DEADLINE, CLOCK_ERROR, UNKNOWN_OUTCOME, PROTOCOL_ERROR, INTERRUPTED, CONNECT_FAILED, HELLO_FAILED, SOURCE_ERROR), `skipped_operations` (FLUSH / STATS not started: the data phase did not end cleanly, or no budget was left), `failed_operations` (started without success).
* **Batches:** `batches` (logical, = the last `request_id`), `batch_attempts`, `busy_replies` (BUSY replies received), `retry_attempts` (attempts after the first of a batch, counted when sent), `dropped_batches`. Schema /3 (V3.3, R32-02) replaces `busy_retries`, which in V3.2 counted BUSY replies under a retry's name. Both validators check `retry_attempts <= busy_replies`, `batch_attempts - retry_attempts <= batches`, on a COMPLETE client `busy_replies = retry_attempts + dropped_batches`, and on QNX that `ipc.csv` has `busy_replies` rows with status BUSY (2). A schema /2 client summary is read only together with a /2 server summary.
* **Errors:** `ipc_timeouts`, `ipc_errors`, `protocol_errors`, `clock_errors`.
* **Control requests:** `flush_ok`, `flush_logs_drained`, `flush_windows_closed`, `stats_ok`, `stats_frames_received`, `stats_anomalies`.
* **Log and identity:** `ipc_log_ok`, `config_sha256`, `config_digest`, `scenario_sha256`.

## Supervisor outcome (separate from the manifest)

`run_status.txt` is generated after validation, not sealed in the existing manifest schema. Python analysis checks it when present, including run_id, FINALIZE and zero exits/signals for COMPLETE. Manual runs without it are labelled NOT_RECORDED. `execution_status`, `integrity` and `temporal_quality` are distinct: a COMPLETE run may have anomalies. This cross-check is not a signature or an authenticated final envelope.

### Long runs: streaming verifier (V3.3 stage D3)

`analyze_run.py` holds every parsed row and stops at 128 MiB / 250,000 rows with RESOURCE_LIMIT. `tools/stream_verify.py RUN --mode host|qnx [--quota ROWS] [--max-bytes N] [--json OUT]` applies the same contract in one pass with bounded memory and answers VERIFIED (with the exact reader's receipt, byte for byte), REJECTED or RESOURCE_LIMIT (a quota or an order that would need a full-file join; nothing is claimed). A monitor-written run holds one window and one IPC attempt in its joins. Percentiles are exact up to `--quota` kept values. Spooled snapshots use temporary disk beyond 1 MiB per file.

### Final receipt (V3.3 stage D1, S-08)

`tools/run_receipt.py RUN --mode host|qnx --write PATH` publishes `chronogate.receipt/1` after one strict validation; `--verify PATH` re-validates the run and compares field by field. The receipt holds the run ID, mode, the SHA-256 of the exact manifest bytes and of its canonical form, the manifest, server and client statuses and schemas, the client automaton outcome, the SHA-256 and parsed fields of `run_status.txt` (status, end phase, every exit code and signal count), `execution`, `validation` (VERIFIED/UNVERIFIED), `terminal_status` and its own canonical SHA-256.

| `terminal_status` | meaning |
|---|---|
| `COMPLETE` | evidence VERIFIED and supervisor COMPLETE (FINALIZE, all exits 0) |
| `COMPLETE_UNSUPERVISED` | evidence VERIFIED, no `run_status.txt` (manual host run); refused in qnx mode |
| `INCOMPLETE` | evidence VERIFIED, supervisor INCOMPLETE/TIMEOUT/INTERRUPTED/ERROR |
| `UNVERIFIED` | diagnostic read (`--allow-incomplete`) or failed checks |

Rules: the receipt must be outside the run directory, so the manifest never covers it and there is no cycle; every digest is of the bytes the validator parsed, not of a second read; it is written and fsynced to a temporary file in the target directory and hard-linked into place, so it appears complete or not at all and an existing receipt is never replaced. It is a consistency receipt, not a signature: it detects later changes only if it is kept where the writer of the run directory cannot replace it.

## manifest.json (`chronogate.run_manifest/2`)

**Sealing.** `cg_runcheck RUN_DIR [--host] [--expect-anomalies N]` seals the run. It refuses to run if `manifest.json` already exists. It writes the manifest with status COMPLETE or INCOMPLETE plus reasons.

**Verifying.** `cg_runcheck --verify RUN_DIR [--host] [--expect-anomalies N]` verifies a sealed run and writes nothing (exit 0 = VERIFIED, 1 = REJECTED). It requires:

* a manifest of this schema with status COMPLETE, the same `run_id` and mode;
* an entry for every expected file and no other entry;
* every size, SHA-256 and row count equal to the manifest;

and then repeats every check of sealing. `analyze_run.py` applies the same rules in Python, reading each file **once** and hashing those bytes before parsing them. `tests/tools/test_manifest_verify.py` runs one set of damaged directories through both validators, so the two rule sets cannot drift apart.

The checks of sealing:

* **Summaries.** Both present, with the right schema and mode, both COMPLETE, the same `run_id`.
* **Hashes and digests.** The config and scenario hashes match the summaries. The config digest of both summaries equals the digest of the `config.conf` snapshot.
* **CSV shape.** Every CSV has the exact header, the right column count in every row, the `run_id` in every row and a final newline.
* **Counts.** Row counts equal the written counters (`ipc.csv` rows = `batch_attempts`). Server received = client sent. Accepted and rejected counts agree. One `ACCEPT` row per accepted frame. Exactly one session.
* **Window ledger.** Unique `(session, group, window_id)`. Status and reason counts equal the summary's. Exactly one outcome event per window, with the same reason and a type matching the status.

C validator: only regular files are read (≤ 4 GiB each). Python analysis/plotting additionally reject above 128 MiB aggregate, 250,000 total CSV rows or a 1 MiB manifest; these input limits do not establish an RSS guarantee. Keys are flat: `file.<name>.bytes`, `file.<name>.sha256` and `file.<name>.rows`. Examples from a host run of `config/normal.conf`: `docs/examples/manifest_normal_host.json`, both summaries, and the first rows of `windows.csv` (`windows_head_normal_host.csv`).

## Counter dictionary and invariants (P1-10)

| Counter | Meaning | Must equal |
|---|---|---|
| client `frames_planned` | frames in `scenario.csv` | `frames_sent` for COMPLETE |
| client `frames_sent` | frames in batches that got an OK BATCH_ACK | server `frames_received` |
| `frames_accepted + frames_rejected` | per OK batch: the ACK counts | `frames_sent` (BUSY/DUPLICATE are 0/0) |
| client `batches` | logical batches (`request_id`s) | ≥ server OK batches |
| client `batch_attempts` | `MsgSend` attempts | `ipc.csv` rows |
| server `batches` | requests that reached the core (OK + BUSY) | rows of `batches.csv` minus DUPLICATE/FORBIDDEN answers |
| `ACCEPT` events | accepted frames | server `frames_accepted` |
| `windows_closed` | terminal windows (ABORTED included) | Σ by status = Σ by reason = `windows.csv` rows = outcome events |
| `samples_evicted` | samples given up under backpressure | `SAMPLE_EVICTED` events |
| `windows_evidence_*`, `windows_verdict_*` | windows by evidence / by verdict (V3.3) | Σ = `windows_closed`; per value = `windows.csv` rows |
| `anomalies_total` | events whose type is an anomaly | non-`ACCEPT`/`ALIGN_OK`/`SOURCE_RECOVERED` rows |

A COMPLETE run means **complete and consistent evidence**. It says nothing about sensor quality: a run full of anomalies can be COMPLETE.

## Legacy runs (schema /2, V3.2)

V3.2 recorded no loss ledger, so whether a window's selection was complete cannot be decided from
its artefacts, and its `pressure` flag missed the N32-01 losses. Such runs are **read only**:

* `analyze_run.py` (and the tools built on `load_run`) still verifies the manifest and reads them,
  with every window `evidence=UNKNOWN`, `verdict=INDETERMINATE`, and says so in the report;
* `cg_runcheck --verify` refuses them under the current schema and names the remedy;
* host runs are deterministic, so `tools/rerun_legacy.py OLD_RUN NEW_DIR` regenerates one under /3:
  same stored config and scenario, a new run_id (`<old>_v33`) and its own manifest, plus a fidelity
  check (frames, acceptance, batch boundaries; pass `-p`/`-b` if the original used other batching).
  The old directory is never modified. QNX runs cannot be regenerated (their arrivals came from
  real IPC) and stay UNKNOWN.
