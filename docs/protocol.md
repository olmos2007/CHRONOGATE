# CHRONOGATE wire protocol (schema 1, protocol 3)

Same-host QNX message passing between `cg_replay` (client) and `cg_monitor` (server).

The message layouts are native C structs. `_Static_assert`s in `include/cg_protocol.h` pin their sizes and field offsets. They are **not** a file or network format: replay files are CSV. Byte order and alignment are those of the single target. `packed` is not used.

Protocol 3 (Swiss-clock review) is a layout change. A protocol-2 client gets `BAD_VERSION`, and a protocol-2 batch is refused with `EINVAL`. The changes:

* **P0-10.** HELLO and HELLO_ACK carry the canonical config digest. The server refuses a client with a different configuration before any data is sent.
* **P1-04.** FRAME_BATCH and BATCH_ACK carry `request_id` and `attempt`. The server refuses a request id that goes backwards, and refuses to commit the same request twice.
* **P0-04.** FLUSH_ACK counts are session totals by close reason.

## Discovery

* **Server.** `cg_monitor` calls `name_attach(NULL, service_name, 0)`, which creates `/dev/name/local/<service_name>`.
* **Client.** `cg_replay` calls `name_open(service_name, 0)` to get a `coid`. It retries only on `ENOENT`, 100 ms apart, and the retries are bounded by the run budget.
  * `name_open` itself is several kernel calls and is not covered by `TimerTimeout`. A monitor that never answers the connect is caught by the supervisor (target test T27).
* **Not authentication.** The service name is not authentication.
* **Channel.** `name_attach()` creates a public channel, which needs `PROCMGR_AID_PUBLIC_CHANNEL` (for example, running as root on the test target). The channel has `_NTO_CHF_UNBLOCK`, `_NTO_CHF_DISCONNECT` and `_NTO_CHF_COID_DISCONNECT` set.

## Messages

| Request | ID | Size (bytes) | header.frame_count / frame_bytes | Reply | ID | Size |
|---|---|---|---|---|---|---|
| HELLO | 0x4001 | 72 (24 + 48) | 0 / 0 | HELLO_ACK | 0x4101 | 64 |
| FRAME_BATCH | 0x4002 | 40 + n·48, n = 1..32 | n / 48 | BATCH_ACK | 0x4102 | 64 |
| GET_STATS | 0x4003 | 24 | 0 / 0 | STATS_REPLY | 0x4103 | 64 |
| FLUSH | 0x4004 | 24 | 0 / 0 | FLUSH_ACK | 0x4104 | 32 |
| SHUTDOWN | 0x4005 | 24 | 0 / 0 | SHUTDOWN_ACK | 0x4105 | 24 |

Common fields:

* **Request header** (24 B): `message_type u16, schema_version u16, magic u32 ("CGR1"), total_bytes u32, frame_count u32, frame_bytes u32, flags u32 (= 0)`.
* **Reply header** (16 B): `message_type u16, schema_version u16, status u32, total_bytes u32, reserved u32 (= 0)`.

Protocol-3 payloads:

* **HELLO payload** (48 B): `min_protocol_version u32, max_protocol_version u32, client_capabilities u32, reserved u32 (= 0), config_digest[32]`.
* **HELLO_ACK** (after the reply header): `negotiated_version u32, max_batch u32, max_wire_bytes u32 (= 1576), capabilities u32, config_digest[32]` (the server's).
* **FRAME_BATCH** (after the request header): `request_id u64 (>= 1), attempt u32 (>= 1), reserved u32 (= 0)`, then `n` frames of 48 B.
* **BATCH_ACK** (after the reply header): `accepted u32, rejected u32, queue_depth u32, queue_capacity u32, core_processing_ns u64, server_receive_ns u64, request_id u64, attempt u32, reserved u32`.

## Configuration identity (P0-10)

`cg_config_digest()` is the SHA-256 of a fixed-order text rendering of the **effective** parsed configuration:

* defaults are applied;
* doubles are rendered by their IEEE-754 bit pattern;
* comments, spacing, key order and number spelling do not matter;
* every value does, including the scenario-only fields.

Both processes compute the digest, and the check runs in three places:

* the client sends its digest in HELLO;
* the server answers `CONFIG_MISMATCH` (5) and opens **no session** if the digest differs from its own, so batches from that client get `FORBIDDEN`;
* on OK, HELLO_ACK carries the server's digest and the client checks that it equals its own.

After the run:

* both summaries record `config_digest`;
* `cg_runcheck` recomputes the digest from the `config.conf` snapshot in the run directory and requires all three to be equal;
* `scripts/run_qnx.sh` gives both processes the same snapshot file.

## Request identity (P1-04)

* **Request id.** `request_id` names one logical batch (the client numbers batches from 1). Every attempt of that batch after BUSY keeps the id and increments `attempt`. BATCH_ACK echoes both, and the client checks the echo.
* **Logs.** `batches.csv` and `ipc.csv` carry `(request_id, attempt)`. That pair is the correlation key; `server_receive_ns` is a measurement, not a key. Within a session the server refuses two cases:
  * **An id that goes backwards.** The server answers `MsgError(EINVAL)`, a protocol violation.
  * **The same id after it was accepted (or refused for any reason other than BUSY).** The server answers `DUPLICATE` (6), ingests nothing and counts it (`duplicate_requests`, which makes the run INCOMPLETE).

  So a batch whose outcome is unknown can never be committed twice. The client does not resend after an unknown outcome anyway (P1-05: abort on unknown). There is no reply cache, so this is not exactly-once delivery across process failures.

## Reply length contract

QNX `MsgSend()` returns the status that the server passed to `MsgReply()`. No client-side call reports how many reply bytes arrived. The protocol therefore defines:

* the server replies with `MsgReply(rcvid, reply_len, &reply, reply_len)`;
* the client zeroes its reply buffer before every `MsgSend()`;
* the client accepts a reply only if all of these hold (`cg_validate_reply()`):
  * the `MsgSend()` return value, `header.total_bytes` and the expected size of that reply type are equal;
  * the type and schema match;
  * the reserved field is zero;
* then the per-type checks below apply.

Transport errors still use `MsgError()`: `MsgSend()` returns -1 with errno set.

## Server receive order

1. **`rcvid == -1`.** An error. `EINTR` re-checks the stop flag; any other error stops the monitor (`receive_error`).
2. **`rcvid == 0`.** A pulse:
   * `_PULSE_CODE_DISCONNECT`: end the session (windows close with reason DISCONNECT or FLUSH), drain and fflush the log, `ConnectDetach`;
   * `_PULSE_CODE_UNBLOCK`: nothing is held, see "REPLY phase" below;
   * the tick pulse: timeouts and silence. It reads the clock rather than counting pulses, and records the observed interval.
3. **`msglen < 2`.** `MsgError(EINVAL)`.
4. **`type <= _IO_MAX`.** `MsgError(ENOSYS)`, as in the QNX SDP 8.0 `name_attach()` example.
   * The first 16 such messages are printed: this is the day-1 probe.
   * `ACCEPT_IO_CONNECT=1` answers `_IO_CONNECT` with `EOK`. Use it only if the probe shows it is needed.
5. **`cg_validate_request()`.** Nothing in `frames[]` is interpreted before this passes.
   * Length: under 24 bytes → `EINVAL`; over `CG_MAX_WIRE_BYTES` → `EMSGSIZE` (the receive buffer is one byte larger, so oversize is detectable).
   * Header: magic, schema, flags and `total_bytes == msglen` → else `EINVAL`.
   * Type: unknown → `ENOSYS`.
   * Size and fields, each → `EINVAL`:
     * exact size per type;
     * `frame_count` 1..32 and `frame_bytes == 48`;
     * `request_id >= 1` and `attempt >= 1`;
     * every reserved field is 0;
     * no unknown frame flag bits.
6. **Dispatch.** Then `MsgReply(reply_len, reply, reply_len)`. A failing `MsgReply()` is counted (`reply_errors`) and makes the run INCOMPLETE.

### Bounded work on the critical path (P0-05)

Between `MsgReceive()` and `MsgReply()` the server runs only bounded loops:

* validation: at most 32 frames;
* admission dry run: at most 32 frames × one tracker copy, plus `cg_align_reclaimable()` over at most 256 samples × a binary search over ≤ 32 windows;
* ingest: at most 32 frames, each with at most one 256-element insert;
* window polling: at most 32 windows × at most 7 members.

There is no allocation, no I/O and no lock. The log drain runs **after** `MsgReply()` and is measured against a budget (ADR 0001). Target timings: `docs/target_validation.md`.

## Status codes and client checks

| Status | Meaning |
|---|---|
| `OK` (0) | done |
| `BAD_VERSION` (1) | the HELLO range does not include protocol 3 |
| `BUSY` (2) | backpressure: **no** frame of the batch was accepted; the same logical batch may be resent with `attempt + 1` |
| `FORBIDDEN` (3) | no session, another client holds it, or SHUTDOWN is disabled or not sent by the session owner |
| `INTERNAL` (4) | FLUSH: the server could not drain or flush its log |
| `CONFIG_MISMATCH` (5) | HELLO: the client's config digest differs; no session |
| `DUPLICATE` (6) | FRAME_BATCH: this `request_id` was already committed; nothing ingested |

Client checks (`cg_check_*`, unit-tested in `tests/unit/test_client.c`):

* **HELLO_ACK OK.** `negotiated_version == 3`, `max_batch` 1..32, `max_wire_bytes == 1576`, no unknown capability bits, and `config_digest` equal to the client's own.
* **BATCH_ACK.**
  * Always: `request_id` and `attempt` equal what was sent, and `queue_depth <= queue_capacity`.
  * OK: `accepted + rejected == frames sent`.
  * BUSY, FORBIDDEN and DUPLICATE: `accepted == rejected == 0`.
  * Anything else is a protocol violation and ends the run.
* **STATS_REPLY.** OK status, `frames_rejected <= frames_received`, `queue_depth <= queue_capacity`, known flag bits.
* **FLUSH_ACK OK.** `CORE_DONE` set, `windows_timed_out <= windows_closed`, known flag bits.
* **SHUTDOWN_ACK.** OK with `STOPPING`, or FORBIDDEN with `RUNNING`.

`BATCH_ACK.rejected_frames` counts only semantically invalid frames: unknown source, sequence wider than configured, clock domain mismatch, and older generation (STALE_EPOCH). `queue_depth` counts buffered member samples. Open windows are reported in STATS_REPLY (`pending_windows`) and in `batches.csv`.

## FLUSH

`flush_flags`:

* `CORE_DONE` (0x1): every open window was closed with reason FLUSH, and pending gaps were confirmed in the core.
* `LOGS_DRAINED` (0x2): every event so far was written and `fflush()`ed **before** the ACK was sent.

`fflush()` hands data to the OS. It is not a durability guarantee; `--fsync` adds `fsync()` at close. If the drain or flush fails, the ACK becomes `INTERNAL` and the client does not report COMPLETE.

`windows_closed` and `windows_timed_out` are totals for the session, over all close reasons and for reason TIMEOUT respectively.

## Deadlines and timeouts (client, P0-06)

`cg_replay` has one absolute run deadline on `CLOCK_MONOTONIC`, plus a deadline per phase:

* connect;
* the BUSY retries of one batch (`--busy-deadline-ms`);
* the control requests (3 × `--ipc-timeout-ms`).

Before every sleep, `MsgSend()`, retry and control request it computes `min(run, phase, own limit) − now` (`core/cg_budget.c`), and starts nothing the budget cannot cover:

* **Pacing.** It never sleeps towards a send time that lies beyond the deadline (T24).
* **Clock and sleep failures.** A failed clock read or sleep is a `clock_error`: the run is ERROR, and `ipc.csv` status is -2. It is never recorded as a zero measurement.

Every `MsgSend()` is preceded by `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &budgeted, NULL)`.

### REPLY phase (P0-05, target-pending)

Because the channel has `_NTO_CHF_UNBLOCK`, a timeout while REPLY-blocked does not release the client. The kernel only sends the server an unblock pulse, and the client stays blocked until the server replies.

`cg_monitor` replies to every request before its next `MsgReceive()`, and its critical path is bounded (above). So in practice a timeout can end only a SEND-blocked call.

A monitor that hangs inside a handler (or is stopped) cannot read the pulse. That case is covered only by the supervisor: `scripts/run_qnx.sh` stops it, and the run is TIMEOUT. This is the documented QNX semantics; the behaviour of this project must still be confirmed on the target (T26).

A stronger design is not implemented: a dispatcher/worker split with an explicit outstanding-request owner and exactly one terminal reply per `rcvid`. The channel flags are not changed blindly.

### Unknown outcomes and BUSY

* **Unknown outcome.** Any timeout or transport error ends the run as INCOMPLETE, and the batch is **not** resent: its outcome is unknown.
* **BUSY.** Only an explicit BUSY is retried.
* **Retry budget.** Once sufficient unprotected samples become reclaimable, BUSY can clear within the group timeout plus tick. This is conditional: the batch may itself protect all candidate samples; then the client must terminate at its bounded retry deadline. A BUSY batch does not commit frame/sequence state, but time-driven expiry is allowed before admission. `cg_replay` warns if `--busy-deadline-ms` is shorter than that.

## Sessions

* **One client.** One replay client at a time.
* **Opening.** HELLO, with protocol 3 and a matching config digest, opens a session and resets runtime state: sequence trackers, clock state, windows, window ids and the request id.
* **Repeated HELLO.** A repeated HELLO from the session owner does not reset a live session. A HELLO from another client gets `FORBIDDEN`.
* **Ending.** The session ends on `_PULSE_CODE_DISCONNECT` from that client:
  * open windows close with reason DISCONNECT if frames arrived after the last FLUSH (a `CLIENT_DISCONNECTED` event is logged first), otherwise with reason FLUSH;
  * pending gaps are confirmed;
  * the log is drained and flushed.
* **One run, one session (P1-06).** `cg_runcheck` requires `sessions == 1` for COMPLETE. A new session needs a new run directory.
* **SHUTDOWN.** SHUTDOWN exists only in builds with `DEMO_SHUTDOWN=1`, and only the session owner may use it.

## Sample lifecycle (V3.3, N32-01)

Monitor-internal semantics; the wire protocol is unchanged. Notation for a group: c is the last
closed reference time, W_ref = (latest accepted reference of the current generation) minus the
reference source's `max_lateness` (the reference's delivery contract). A member sample with mapped
capture time t and match tolerance tol is classified by one function (`classify()` in
`core/cg_alignment.c`, exported as `cg_align_usefulness()`):

| Class | Condition (checked in this order) | Meaning |
|---|---|---|
| USEFUL | an open window, or a reference of the batch under admission that will open one, lies within tol of t | needed now |
| EXCLUDED | t + tol <= c | references <= c are refused, so no window can ever select it |
| CONTRACT_EXCLUDED | t + tol < W_ref | only a reference that breaks its lateness contract could select it |
| USEFUL | otherwise | an on-time future reference r in (max(c, W_ref), t + tol] could select it |

c and W_ref only grow within a generation, so EXCLUDED is final. The same decision is used for
admission (dry run), commit, late arrival, retention and overflow victims:

- arriving sample: EXCLUDED -> dropped silently; useful but older than `latest - retention` and not
  needed -> dropped with a RETENTION ledger entry; otherwise stored, **whether or not it is late and
  independently of batch boundaries** (V3.2 dropped late samples unless the reference was already
  known in the same batch: N32-01). A late arrival is still reported as `LATE_SAMPLE`;
- CONTRACT_EXCLUDED samples are kept while there is room; they are the first to give up a slot;
- victim order of a full buffer: EXCLUDED (silent), CONTRACT_EXCLUDED (CONTRACT), retention-late
  (RETENTION), reclaimable (adaptive `backpressure` only, EVICTED, `SAMPLE_EVICTED` event), oldest
  (`drop_oldest`, OVERFLOW, `QUEUE_OVERFLOW` event);
- admission plan, built under every policy: only references that will open a window (not <= c, not
  already open, not repeated in the batch) are planned and protect samples; a member frame needs a
  slot iff commit would store it; room = free slots + samples the rule would give up + (adaptive)
  reclaimable samples. Under `strict_backpressure` and `backpressure` a batch that does not fit is
  refused whole (BUSY); `drop_oldest` never refuses.

Restarts: a member's new generation purges its samples and ledger (its windows are ABORTED); a new
reference generation resets c and W_ref. A new session resets everything except statistics.

### Loss ledger

Each member keeps 32 entries {t_lo, t_hi, count, reason, merged}, reason in RETENTION, EVICTED,
OVERFLOW, CONTRACT. A loss inside an entry of the same reason is absorbed; a full ledger merges the
same-reason pair (the new point included) with the smallest combined span. Merging only widens
intervals: it can make a window PARTIAL needlessly, never COMPLETE falsely. Per-reason counters
(`samples_lost[]`) and `ledger_merges` stay exact. An entry is pruned when t_hi + tol <= c and no open
window lies within [t_lo - tol, t_hi + tol].

## Window evidence and verdict (V3.3)

The window status (OK, SKEW_EXCEEDED, SKEW_UNCERTAIN, INCOMPLETE, ABORTED) measures the selected
samples. Evidence says whether something that could have changed the selection is missing:

- a ledger entry of member m is significant for the window at r if dist(r, [t_lo, t_hi]) <=
  min(tol, d_sel), d_sel being the distance of m's selected sample (tol if none); equality counts.
  RETENTION/EVICTED/OVERFLOW entries set flag LOSS (1); CONTRACT entries count only when the window's
  own reference broke the contract (r < W_ref when it arrived) and set CONTRACT (2); a significant
  merged entry adds MERGED (4);
- a window closed by OVERFLOW or DISCONNECT before some member's watermark passed r + tol gets
  EARLY_CLOSE (8). TIMEOUT and FLUSH do not: the deadline and the end of data are the contract;
- evidence = COMPLETE if no flag, PARTIAL otherwise, UNKNOWN for ABORTED windows;
- `pressure` (legacy) = LOSS or CONTRACT.

Window verdict against the group's `max_skew` (`cg_window_verdict()`, one rule for C, validators and
oracles):

| Status | COMPLETE | PARTIAL | UNKNOWN |
|---|---|---|---|
| OK | PASS | INDETERMINATE | INDETERMINATE |
| SKEW_UNCERTAIN | INDETERMINATE | INDETERMINATE | INDETERMINATE |
| SKEW_EXCEEDED | FAIL | INDETERMINATE (the observed violation stays in the status) | INDETERMINATE |
| INCOMPLETE / ABORTED | INDETERMINATE (completeness is its own contract) | INDETERMINATE | INDETERMINATE |

Finality: a closed window never changes. A member sample that arrives after its window closed READY
broke its own source's lateness contract (the watermark had passed); it is reported as `LATE_SAMPLE`
and stays available to later windows, but the closed window's evidence is not revised.

Since B3 evidence, verdict and the new counters are written to `windows.csv` and `server_summary.json`
(schema /3, `docs/run_artifacts.md`); schema /2 runs are read only.

### What COMPLETE guarantees, and how it is checked (V3.3, B5)

Claim: the C core produces the same windows (ids, references, close reasons, close times) as an
ideal monitor with unbounded memory and no retention, and every window without the LOSS or CONTRACT
flag has exactly the ideal result (status, matched, skew and its bounds). A window may differ from
the ideal only when its evidence says so.

- `tests/tools/lifecycle_reference.py` is that ideal monitor, written from this document only (no
  shared code). `tests/tools/test_lifecycle_reference.py` (CTest `lifecycle_reference`) replays 1000
  random multi-window cases through `lifecycle_trace_driver` (the Alignment API, driven per batch as
  `cg_core` does) in five profiles: out-of-order delivery, short retention, a member buffer over
  capacity, late references under buffer pressure, and the N32-01 shape (late member samples between
  two windows). Restoring the V3.2 drop rule makes it fail.
- `tests/tools/test_lifecycle_smt.py` (CTest `lifecycle_smt`) is a bounded SMT model of the drop
  rule. Under the V3.2 rule a silently dropped sample can be the nearest one for a later window
  (SAT, a concrete counterexample that is replayed on the C core); under the EXCLUDED rule there is
  no such sample for up to 4 windows and 4 samples under any closing schedule (UNSAT). The
  counterexample is pinned as the C test `test_smt_counterexample_v32` (fails on master).
