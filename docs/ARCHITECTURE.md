# CHRONOGATE architecture

This document describes how CHRONOGATE is built: the processes, the portable core, how a window gets its
verdict, how a run becomes evidence, and what runs where. The wire format is in [protocol.md](protocol.md),
and the run files are in [run_artifacts.md](run_artifacts.md). Every claim and its status is in
[CLAIMS.md](CLAIMS.md).

## 1. Design principles

| Principle | What it means in the code |
|---|---|
| Observe-only | The monitor receives timing records and returns verdicts. It never blocks, delays or rewrites the data or commands of the observed system. Anything that acts on verdicts (the arbiter) is a separate process. |
| Evidence before verdict | A window is PASS only if its samples are provably within `max_skew` **and** nothing that could have changed the selection was lost. Every other case is FAIL (proven) or INDETERMINATE (with a reason). |
| One core, two platforms | The temporal logic is portable C11 (`core/`, `include/`) with no QNX calls, no allocation and no I/O. `cg_monitor` on QNX and `cg_host_sim` on a host link the same object files. |
| Bounded memory | Fixed sample buffers (256 slots per source), a 32-entry loss ledger per member, a fixed log ring. A configuration whose retention envelope exceeds the buffer is refused before the start under `strict_backpressure`. |
| Never resend an unknown outcome | A request that timed out or failed in transport may have been executed. The client automaton ends the run as INCOMPLETE instead of resending it. Only an explicit `BUSY` is retried. |
| Sealed, independently checked runs | A run is COMPLETE only when `cg_runcheck` (C) seals it. `analyze_run.py` (Python) is written independently against the same written contract and must reach the same verdict. |
| Honest status | Every claim is HOST, FORMAL, QEMU or TARGET-PENDING. Nothing measured under emulation is reported as a real-time figure. |

## 2. Components

```mermaid
flowchart TB
    subgraph qnx["QNX 8.0 processes (qnx/)"]
        REP["cg_replay<br/>QNX adapters: name_open, MsgSend + TimerTimeout"]
        MON["cg_monitor<br/>name_attach, MsgReceive loop, pulses"]
        RM["cg_arbiter_rm<br/>resource manager /dev/cg_arbiter"]
    end
    subgraph core["portable C11 core (core/, include/)"]
        FSM["cg_client_fsm + cg_budget<br/>client automaton, phase limits"]
        DISP["cg_dispatch<br/>request validation, sessions, request ids"]
        CORE["cg_core: sequence, clock, alignment,<br/>loss ledger, evidence, verdict"]
        LOG["cg_log<br/>event ring, drained outside the measured path"]
        CFG["cg_config<br/>parse, envelope check, SHA-256 digest"]
    end
    subgraph host["host (host/, tools/)"]
        SIM["cg_host_sim<br/>same dispatch + core in virtual time"]
        RC["cg_runcheck (C)<br/>seal and verify"]
        PY["analyze_run.py (Python)<br/>independent validator"]
        INT["Intelligence<br/>cg_contracts, cg_tfpg, reports"]
    end
    ARB["arbiter/cg_arbiter.c<br/>integer decision path"]
    REP --> FSM
    SIM --> FSM
    MON --> DISP --> CORE
    SIM --> DISP
    CORE --> LOG
    MON --> CFG
    SIM --> CFG
    RM --> ARB
    LOG --> RC --> PY --> INT
```

| Component | Files | Role |
|---|---|---|
| Wire ABI | `include/cg_protocol.h` | Request and reply layouts as native C structs. `_Static_assert` pins every size and offset. |
| Sequence integrity | `core/cg_sequence.c` | Modular comparison for 8, 16, 32 and 64-bit counters; a 64-position reorder window; generations (a greater generation is a confirmed restart, a smaller one is refused as `STALE_EPOCH`). |
| Clock domains | `core/cg_clock.c`, `core/cg_calib.c` | `MONOTONIC` (same clock as the monitor), `LINEAR` (`raw × num / den + offset`, with a mapping uncertainty) or `UNKNOWN` (age and skew never computed). `cg_calib` is an interval calibration module, tested but not yet in the mapping path. |
| Alignment | `core/cg_alignment.c` | One reference source opens a window per sample; each member contributes its nearest sample within tolerance, matched by **event time**. Arrival time only drives timeouts. |
| Core | `core/cg_core.c` | Source lifecycle (NEVER_SEEN, ACTIVE, SILENT, DRAINED), age checks, the sample lifecycle rule, the loss ledger, window outcomes, statistics. |
| Dispatch | `core/cg_dispatch.c` | Everything after the QNX message header: validation, HELLO and the config digest, request-id discipline, BUSY, DUPLICATE, FLUSH, STATS. Unit-tested on the host. |
| Client automaton | `core/cg_client_fsm.c`, `core/cg_budget.c` | CONNECTING → HELLO → SCHEDULE → SEND [→ BUSY_RETRY]* → FLUSH → STATS → DONE, or ABORT / UNKNOWN_OUTCOME. Used by `cg_replay` on QNX and by `cg_host_sim`. |
| Log | `core/cg_log.c` | The event sink copies a fixed-size record into a ring. Formatting and writing happen after `MsgReply`, so the producer is already unblocked. |
| Validators | `tools/cg_runcheck.c`, `tools/analyze_run.py` | Seal, verify and independently re-derive every window verdict and counter ([validation_contract.md](validation_contract.md)). |
| Evidence tools | `tools/run_receipt.py`, `tools/stream_verify.py`, `tools/receipt_sign.py` | Receipts bound to the exact manifest bytes, bounded-memory verification of long runs, optional Ed25519 signatures. |
| Intelligence | `tools/cg_contracts.py`, `tools/cg_tfpg.py`, `tools/intelligence_run.py` | Offline: temporal contracts, timed failure propagation, hypothesis ranking, restoration plans. |
| Arbiter | `arbiter/`, `qnx/cg_arbiter/` | Separate demo: supervises an untrusted controller using window verdicts ([avionics.md](avionics.md)). |

## 3. Process model on QNX

```mermaid
sequenceDiagram
    participant S as run_qnx.sh (supervisor)
    participant R as cg_replay
    participant M as cg_monitor
    participant V as cg_runcheck
    S->>M: start (config snapshot)
    Note over M: name_attach() creates /dev/name/local/chronogate<br/>timer_create(CLOCK_MONOTONIC) sends tick pulses
    S->>R: start (same config snapshot)
    R->>M: name_open()
    R->>M: MsgSend HELLO (config SHA-256)
    M-->>R: MsgReply HELLO_ACK (server digest) or CONFIG_MISMATCH
    loop each batch, paced with clock_nanosleep(TIMER_ABSTIME)
        R->>M: MsgSend FRAME_BATCH (request_id, attempt, 1..32 frames)<br/>bounded by TimerTimeout(SEND | REPLY)
        M-->>R: MsgReply BATCH_ACK, or BUSY (nothing accepted)
        Note over M: after the reply: drain the log ring
    end
    R->>M: FLUSH, then GET_STATS
    M-->>R: FLUSH_ACK (window totals by close reason)
    S->>M: TERM (by PID), then KILL if needed
    S->>V: cg_runcheck RUN_DIR (under a watchdog)
    V-->>S: COMPLETE only if replay, monitor and runcheck all succeeded
```

The monitor's receive loop follows the SDP 8.0 `name_attach()` example:

* `rcvid == 0` is a pulse: `_PULSE_CODE_DISCONNECT` (the client is gone: its windows close, as `DISCONNECT` if
  unclean, and the server connection is detached), `_PULSE_CODE_UNBLOCK`, or the monitor's own timer tick. The
  tick only says "look at the clock". Timeouts are computed from `CLOCK_MONOTONIC`, never from a pulse count.
* `type <= _IO_MAX` is a system message and gets `MsgError(ENOSYS)`. The first 16 are printed (the day-1 probe;
  on QNX 8.0 in QEMU no `_IO_CONNECT` arrived, so `ACCEPT_IO_CONNECT` stays 0).
* Everything else goes to `cg_dispatch`, and the reply is `MsgReply(rcvid, len, &reply, len)`. QNX `MsgSend`
  returns the status but not the number of reply bytes, so the protocol requires the return value, the
  header's `total_bytes` and the expected size of that reply type to be equal (`cg_validate_reply()`).

Why synchronous message passing fits a monitor:

* The producer is blocked until the monitor has decided on its batch. There is no hidden queue in which
  frames age without being counted, and backpressure is an explicit `BUSY` reply.
* QNX runs the server at the sending client's priority (priority inheritance), so a high-priority producer
  is not delayed by a low-priority one inside the monitor. This is a design reason. No priority figure has
  been measured yet.
* `TimerTimeout` makes every send and reply wait kernel-bounded. `name_open` itself is not covered; the
  supervisor's phase budget catches a monitor that never accepts the connection.

The supervisor (`scripts/run_qnx.sh`, POSIX `sh`, tested with QNX 8.0 `ksh`) runs the phases STARTUP, RUN,
STOP, VALIDATE and FINALIZE, each with its own limit inside a total budget. It stops only its own processes,
by PID, and writes `run_status.txt` (COMPLETE, INCOMPLETE, TIMEOUT, INTERRUPTED or ERROR).

## 4. From frame to verdict

A frame is 48 bytes of timing metadata, with no sensor payload:
`source_id, clock_domain_id, flags, timestamp_uncertainty_ns, source_boot_id (generation), sequence, capture_timestamp_raw`.

```mermaid
flowchart LR
    F["frame"] --> SQ{"sequence and<br/>generation"}
    SQ -- "stale epoch,<br/>duplicate" --> E1["event, refused"]
    SQ --> CK{"clock domain<br/>mapping"}
    CK -- "UNKNOWN" --> E2["CLOCK_DOMAIN_UNKNOWN<br/>never aligned"]
    CK --> AG["age check<br/>AGE_EXCEEDED"]
    AG --> LC{"sample lifecycle rule"}
    LC -- "stored" --> BUF["source buffer<br/>256 slots"]
    LC -- "unavoidable loss" --> LED["loss ledger<br/>RETENTION, EVICTED,<br/>OVERFLOW, CONTRACT"]
    BUF --> W["window of a reference sample<br/>nearest member within tolerance"]
    LED --> W
    W --> OUT["status + evidence = verdict"]
```

**Skew bounds.** Each selected sample `i` has a capture time `t_i` with uncertainty `u_i`, so its true time lies
in `[l_i, h_i] = [t_i − u_i, t_i + u_i]`. For the selected samples:

* lower bound `L = max(0, max(l_i) − min(h_i))`
* exact upper bound `U = max over i ≠ j of (h_i − l_j)`, so a sample is never compared with itself

`L > max_skew` proves `SKEW_EXCEEDED`. `U ≤ max_skew` proves `OK`. Anything in between is `SKEW_UNCERTAIN`. The
upper bound is checked against enumeration and a Z3 model (tests `skew_bounds`, `skew_bounds_smt`).

**Outcome.** Every window closes exactly once, with a **status** (OK, SKEW_EXCEEDED, SKEW_UNCERTAIN,
INCOMPLETE, ABORTED) and, independently, a **close reason** (READY, TIMEOUT, FLUSH, OVERFLOW, RESTART,
DISCONNECT). A closed window never changes. A sample that arrives after its window closed is reported as
`LATE_SAMPLE`.

**Evidence.** A loss in the member's ledger close enough to the window to have changed its selection sets
`LOSS`. A reference that broke its lateness contract sets `CONTRACT`. A decision on a widened, merged ledger
entry sets `MERGED`. An `OVERFLOW` or `DISCONNECT` close before a member's watermark passed sets
`EARLY_CLOSE`. No flag means `COMPLETE`, any flag means `PARTIAL`, and an aborted window is `UNKNOWN`.

**Verdict.** One rule decides it: `cg_window_verdict()` in C, written out again in the Python validator and the oracles, which must agree:

| Status | COMPLETE | PARTIAL | UNKNOWN |
|---|---|---|---|
| OK | **PASS** | INDETERMINATE | INDETERMINATE |
| SKEW_UNCERTAIN | INDETERMINATE | INDETERMINATE | INDETERMINATE |
| SKEW_EXCEEDED | **FAIL** | INDETERMINATE | INDETERMINATE |
| INCOMPLETE, ABORTED | INDETERMINATE | INDETERMINATE | INDETERMINATE |

What `COMPLETE` guarantees is checked, not assumed. The tests `lifecycle_reference` (an ideal monitor with
unbounded memory, written only from the protocol document, on 1,000 random cases), `lifecycle_smt` (no
counterexample up to 4 windows × 4 samples under any closing schedule) and `split_fuzz` (3,000 batch-split
scenarios) show that every window without `LOSS` or `CONTRACT` equals the ideal result.

**Overflow policies.** `strict_backpressure` never evicts under pressure and refuses a batch that does not fit
with `BUSY`. It also refuses to start if a member's retention envelope `ceil(rate × (retention + tolerance)) + 2`
exceeds the buffer. `backpressure` first reclaims samples that are no longer needed. `drop_oldest` never
refuses, evicts the oldest sample and records the loss. Under every policy the loss is counted and reaches
the window's evidence.

## 5. Logging outside the measured path

The event sink only copies a fixed-size record into a preallocated ring, with no formatting and no I/O. The
monitor drains the ring (formats and writes CSV) **after** `MsgReply`, when the producer is already unblocked,
and on every timer tick, and it measures how long each drain takes. A full ring drops the newest record and
counts it in `log_events_dropped`. Any write error is fatal and makes the run INCOMPLETE. The monitor does not
keep serving without a log. Host measurements of this design are in [overhead_host.md](overhead_host.md).

## 6. Evidence chain

```mermaid
flowchart LR
    RUN[("run directory<br/>config.conf, scenario.csv, events.csv,<br/>windows.csv, batches.csv, ipc.csv,<br/>server and client summaries")] --> SEAL["cg_runcheck<br/>manifest.json: size + SHA-256<br/>of every expected file"]
    SEAL --> VER["cg_runcheck --verify<br/>analyze_run.py<br/>(same verdicts, independently)"]
    VER --> REC["run_receipt.py<br/>receipt outside the run,<br/>never overwritten"]
    REC --> SIG["receipt_sign.py<br/>optional Ed25519"]
    VER --> REP["run_report.py, window_card.py<br/>self-contained HTML"]
```

* **One seal.** `cg_runcheck` writes the manifest once and never rewrites it. Every file is read once, and the
  hashed bytes are the parsed bytes.
* **Two validators.** C and Python apply one written contract ([validation_contract.md](validation_contract.md))
  and re-derive every verdict, counter and window selection. The test `validator_parity` applies 47 mutations to
  sealed runs, and both validators must reach the same result on each.
* **Receipt.** It binds the manifest bytes, run id, schemas, client outcome and supervisor record. It is
  published atomically outside the run directory and never replaced.
* **Long runs.** `stream_verify.py` verifies in bounded memory and gives the same receipt. A budget stop is
  `RESOURCE_LIMIT`, never PASS or FAIL.
* **Limits.** Hashes prove consistency with the stored manifest, not who wrote it. Signing is optional and
  needs an independently trusted copy of the key.

## 7. Intelligence layer (offline)

The Intelligence tools read only sealed, verified runs:

* **Temporal contracts** (`cg_contracts.py`, [contracts.md](contracts.md)): bounded MTL (`always`, `eventually`,
  `kofn`, freshness, gaps, window verdicts) in three-valued Kleene logic. Answers are PASS, FAIL or UNKNOWN,
  exact over step signals; offline and streaming evaluation agree.
* **Failure propagation** (`cg_tfpg.py`, [intelligence_tfpg.md](intelligence_tfpg.md)): a timed failure
  propagation graph with sources, shared clock domains as common causes, groups and consumers. Hypotheses are
  CONSISTENT, CONTRADICTED or UNKNOWN with the observations. An interval relaxation decides first and an SMT
  model decides exactly. A MILP restoration plan is checked against exhaustive search.
* **Early warning** (`early_warning.py`, experimental): mean and variance CUSUM on the monitor's own age
  signal. It finds drifts far below `max_age` that the hard rule never sees. It is not part of any verdict.

## 8. The command arbiter (separate)

`arbiter/cg_arbiter.c` supervises an untrusted controller frame by frame. It trusts a sensor lane only with a
fresh PASS verdict, clamps commands to the box of the current mode (NORMAL, ALTERNATE, FALLBACK), enforces
angle-of-attack, low-speed, bank, exposure and rate rules, and falls back to a fixed command when no lane is
trusted. Its decision path is integer-only and allocation-free. It does not link the monitor core, and the
monitor does not link it.

On QNX it is a resource manager (`qnx/cg_arbiter/cg_arbiter_rm.c`): `resmgr_attach` at `/dev/cg_arbiter`,
devctl `STEP`, `STATUS` and `RESET`, one writer, a `SCHED_FIFO` base priority. The resource manager, the host
process and the tests share one frame codec (`arbiter/cg_arbiter_wire.c`). In the demonstration the driver
passes the verdicts in the request. Reading them straight from the monitor and owning the actuator path are
not implemented. Details and limits: [avionics.md](avionics.md).

## 9. What runs where

| Piece | Linux / macOS host | QNX 8.0 in QEMU | QNX hardware |
|---|---|---|---|
| Portable core and its unit tests | yes (gcc ASan+UBSan, Release, clang) | 19/19 unit tests | not yet |
| `cg_monitor` + `cg_replay` over native message passing | `cg_host_sim` runs the same dispatch and core in virtual time | six scenarios, `normal.conf`, `demo.conf`, repeat run | not yet |
| `cg_runcheck` | yes | yes (on the target, inside the supervisor) | not yet |
| Python validator, receipts, reports, Intelligence | yes | no (artefacts are copied back to the host) | no |
| Arbiter | host process and tests | resource manager, 30,001 frames identical; the target's arbiter process drives the avionics demo with the host's figures | not yet |
| Timing figures | Linux only, labelled as such | emulation figures, not QNX performance | not measured |

The host simulator uses virtual time. It validates the logic and the file formats and says nothing about QNX
IPC cost or real-time behaviour. The open target gates are listed in [target_validation.md](target_validation.md).
