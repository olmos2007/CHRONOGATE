# ADR 0001: no separate log writer yet

Status: accepted for the MVP. To be reviewed after the QNX measurements (T37–T40, T45–T48).
Review item: Swiss-clock P0-08.

## Context

`cg_monitor` serves everything on one thread. Its work for each request runs in this order:

1. `MsgReceive`.
2. Core.
3. `MsgReply`.
4. `drain_measured()`: CSV formatting, `fwrite` and `fflush` on a barrier.

Step 4 delays three things by its duration:

- the next `MsgReceive`;
- the next tick, which drives the timeout and silence checks;
- the handling of a disconnect or of SHUTDOWN.

The RAM rings already keep formatting and I/O off the measured core path. They do not remove that delay.

## Decision

Keep the drain synchronous for the MVP, and make its cost visible and bounded in what it can affect:

- **Measured.** Every drain is counted (`cg_drain_stats_update`). It feeds four places:
  - `drain_count`, `drain_ns_total` and `drain_ns_max`;
  - a histogram with buckets ≤10 µs, ≤100 µs, ≤1 ms, ≤10 ms, ≤100 ms and above;
  - `drain_over_budget`, measured against `[monitor] drain_budget` (default 5 ms, a placeholder);
  - `analyze_run.py`, which reports all of it next to the tick lag.

  A failed clock read is `clock_errors` and makes the server status INCOMPLETE. It is never recorded as a zero duration.
- **Bounded in memory.** The rings have fixed sizes: 16384 events, 4096 batches and 4096 windows. When a ring is full, the newest record is dropped and counted. Any dropped record makes the run INCOMPLETE; `tests/unit/test_log.c` checks this (T38).
- **Failure is explicit.** The first write, flush or close error is latched. The monitor stops serving, and the run is INCOMPLETE. The end-to-end test `p0_06_io_failure_devfull` covers this.
- **No unbounded wait in the supported scenario.** A disk stall inside `fwrite` or `fflush` cannot be cancelled from inside the process. It is bounded only by the supervisor: `scripts/run_qnx.sh` has STOP and VALIDATE limits, and a TIMEOUT status.
- **Wording.** `fflush` hands data to the OS. `--fsync` adds `fsync`. Neither is promised to finish in bounded time, and neither proves durability across power loss.

## When to switch to a writer

Switch when the QNX measurements show any of these, in the normal or demo scenario at the intended batch sizes:

- `drain_over_budget > 0`;
- a tick lag (`tick_interval_max_ns`) that tracks `drain_ns_max`;
- RTT tails that follow the drain histogram.

## Writer design, if needed (doc section 4.5)

- **Producer and consumer.** One producer, the monitor thread, and one consumer, the writer. The bounded queue is allocated up front and carries immutable records, copies of `cg_event_t`, `cg_batch_record_t` and `cg_window_record_t`.
- **Ownership.** The writer owns the `FILE *` objects and never touches the core. The current `cg_log_t` is not shared between threads. Instead it is split into a queue (shared) and files (writer only).
- **Synchronisation.** A mutex and a condition variable are enough. No mutex is held during file I/O. A lock-free SPSC ring is used only if measurement shows the mutex costs too much, and then with its memory model documented for the target architecture.
- **States.** INIT → RUN → DRAIN_REQUESTED → DRAINED → STOPPED, or IO_ERROR.
- **FLUSH.** FLUSH carries a barrier with the number of the last record. FLUSH_ACK `LOGS_DRAINED` means "handed to the OS up to that record". A drain that does not finish within the budget is reported to the supervisor. There is no unconditional `pthread_join` on the critical path.
- **Metrics.** Queue high-water mark, drops, writer lag, drain time, and write, flush and close errors. Any loss makes the run INCOMPLETE.
- **Comparison.** Latency distributions before and after, under the same load. The thread alone justifies no claim.

## Consequences

- Host results show the drain cost only roughly, because the host simulator uses wall-clock time around a virtual clock. Only target numbers count.
- If the target numbers are within budget, the MVP keeps one thread. That is simpler to verify, and there is nothing to race.
