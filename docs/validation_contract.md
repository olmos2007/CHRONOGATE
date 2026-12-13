# Validation contract (V3.3, B4)

Two independent validators read the same run directory:

* `tools/cg_runcheck.c` (C, also runs on the target) seals a run (`manifest.json`, status COMPLETE or INCOMPLETE) or verifies a sealed one (`--verify`);
* `tools/analyze_run.py` (Python, offline) reads only files whose size and SHA-256 match the manifest.

They share no code. This document is the single rule set both implement; `tests/tools/test_validator_parity.py` (CTest `validator_parity`) checks that they reach the same verdict on every mutation of its corpus, and `tests/tools/test_manifest_verify.py` covers integrity and window semantics.

## J1. JSON literals

A JSON literal in a summary or manifest is `true`, `false`, `null`, a string, an array, or a **canonical unsigned integer**: `0` or a digit string without a leading zero, at most 2^64 − 1. Fractions (`1.0`), exponents (`1e3`), signs (`-1`, `-0`), leading zeros (`01`) and `NaN`/`Infinity` make the whole file invalid. Duplicate keys are invalid.

## J2. Required fields and their JSON types

Identity fields must be JSON strings when present: `schema`, `run_id`, `mode`, `status`, `config_sha256`, `config_digest` (both summaries), `capacity_envelope` (server), `scenario_sha256` and `outcome` (client).

Required counters must be present and be JSON integers (a string `"1"`, `null` or `true` is invalid):

| summary | counters |
|---|---|
| server | `sessions, batches, busy_batches, frames_received, frames_accepted, frames_rejected, events_total, anomalies_total, log_events_written, log_batches_written, log_events_dropped, log_batches_dropped, log_windows_written, log_windows_dropped, windows_closed, samples_evicted` |
| server (/3 only) | `ledger_merges, ref_contract_violations, samples_lost_RETENTION, samples_lost_EVICTED, samples_lost_OVERFLOW, samples_lost_CONTRACT` |
| client (/3) | `frames_planned, frames_sent, frames_accepted, frames_rejected, batches, batch_attempts, busy_replies, retry_attempts, dropped_batches, skipped_operations, failed_operations` (legacy /2: `busy_retries` instead of the two) |

The per-status / reason / evidence / verdict window counters are required through the ledger check (they must equal the counts in `windows.csv`).

## C1. Typed CSV columns

Every cell is checked against its column type. Codes:

| code | meaning |
|---|---|
| `r` | `run_id` (must equal the summaries' run_id) |
| `t` | text (checked by the semantic rules) |
| `u` | canonical unsigned 64-bit integer: `0\|[1-9][0-9]*`, ≤ 2^64 − 1 |
| `U` | `u` or empty |
| `i` | canonical signed 64-bit integer: `0\|-?[1-9][0-9]*`, in [−2^63, 2^63 − 1] (`-0`, `+1`, `-01` are invalid) |
| `I` | `i` or empty |
| `b` | `0` or `1` |
| `E` | a known event type name |
| `C` | empty or a known close reason |

| file | types (one per column, in header order) |
|---|---|
| `events.csv` | `ruuEuuuuuuUubuIUuUC` (signed: `age_ns`; optional: `capture_ns, age_ns, ref_ns, window_id`) |
| `windows.csv` (/3) | `ruuuuuuuuuttuuUUUbttu` (/2: the first 18) |
| `batches.csv` | `r` + 15 × `u` |
| `ipc.csv` (QNX) | `ruuuiuuuuuuu` (signed: `status`) |
| `scenario.csv` | `uuuuiutu` (signed: `capture_offset_ns`; no run_id column) |

Spaces, signs on unsigned columns, decimal points and out-of-range values are rejected; nothing is trimmed or coerced.

## C2. Correlation key

`(request_id, attempt)` is unique in `batches.csv` and in `ipc.csv`, and both values are ≥ 1. Timestamps are measurements, never keys.

## S32-02. Window status against the sealed configuration

A window row is checked against the group of the sealed `config.conf` (the same bytes as `config_sha256`):

* the group exists, `ref_source` equals its `reference`, and `members` equals its member count;
* with `limit` = the group's `max_skew` (0 when absent) and the row's bounds `[skew_lower_ns, skew_upper_ns]`:
  * `OK` ⇔ `upper ≤ limit`,
  * `SKEW_EXCEEDED` ⇔ `lower > limit`,
  * `SKEW_UNCERTAIN` ⇔ `lower ≤ limit < upper`,
  * `INCOMPLETE` / `ABORTED` carry no bounds (checked by the outcome-field rules);
* the window's outcome event in `events.csv` carries `value` = `skew_ns`, or `members − matched` for `INCOMPLETE` (no value check for `ABORTED`).

A row whose status is consistent with its own bounds but not with the configuration (for example `OK` with a 400 ms skew under `max_skew = 20ms`) is rejected by both validators.

## R32-02. Client attempts

`retry_attempts <= busy_replies`, `retry_attempts <= batch_attempts`, `batch_attempts - retry_attempts <= batches`; when the client status is COMPLETE, `busy_replies = retry_attempts + dropped_batches`, `skipped_operations = failed_operations = 0` and `outcome` (the client automaton's) is `COMPLETE`; on QNX, the number of `ipc.csv` rows with status 2 (BUSY) equals `busy_replies`.

## S32-01. Retention envelope

`server_summary.capacity_envelope` (schema /3) must equal the status computed from the sealed `config.conf`: for every group member, `need = ceil(rate_hz × (retention + tolerance) / 1 s) + 2` (retention default 2 s); `EXCEEDED` if any need exceeds 256, else `UNDECLARED` if any member has no positive `rate_hz`, else `VERIFIED`.

## S32-06. Configuration errors are validation errors

`analyze_run.py` parses each `[group N]` once (`reference`, `members`, `max_skew`) and rejects a group without them as `StrictError`; fault scoring and the intelligence graph use the parsed values and can no longer fail with `KeyError`.
