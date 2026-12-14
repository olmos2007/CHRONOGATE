# Optional transport: a shared-memory request ring with pulses (QNX)

Status: QEMU. Built with QNX SDP 8.0 and run on QNX 8.0 x86_64 in QEMU (software emulation) on 2026-12-14
(`qnx_evidence/2026-12-14_shm_ring/`). Not run on hardware. Native message passing (`MsgSend`) stays the
default; the ring is chosen explicitly with `cg_monitor --shm-ring` and `cg_replay --transport ring`.

## How to switch

The transport is chosen per run; nothing is rebuilt. With the supervisor, set `TRANSPORT`:

```sh
cd /data/cg
sh scripts/run_qnx.sh n1 config/normal.conf                  # MsgSend, the default (TRANSPORT=msg)
TRANSPORT=ring sh scripts/run_qnx.sh n1r config/normal.conf  # the shared-memory ring
```

`TRANSPORT=ring` starts `cg_monitor` with `--shm-ring` and adds `--transport ring` to `cg_replay`; any
other value than `msg` or `ring` is refused before anything starts (exit 2). By hand, the two options
are independent: a monitor started with `--shm-ring` serves `MsgSend` clients and ring clients alike, so
several clients can each pick their transport with `cg_replay --transport msg|ring`. A ring client
against a monitor without `--shm-ring` is refused at attach and its run ends INCOMPLETE; it never falls
back silently. The run's `replay.out` and `monitor.out` say which transport was used ("transport ring:
... batch requests through the ring" and "ring: N attach(es), ...").

## What it is

By default every request of `cg_replay` is one `MsgSend` to `cg_monitor`: the kernel copies the request,
the monitor's `MsgReceive` returns it, and `MsgReply` copies the reply back. The ring is an alternative
path for `FRAME_BATCH` only:

```
client                                   cg_monitor (--shm-ring)
HELLO (MsgSend)                     ->   session
MsgRegisterEvent(done pulse, coid)
RING_ATTACH {event} (MsgSend)       ->   shm_open(SHM_ANON), shm_ctl(SHMCTL_ANON | SHMCTL_SEAL), mmap,
                                         shm_create_handle(fd, client pid)
shm_open_handle + mmap              <-   {handle, bytes}
post a batch, MsgSendPulse(RING)    ->   take, cg_server_dispatch, complete
MsgReceivePulse (TimerTimeout)      <-   MsgDeliverEvent(done pulse)
FLUSH, GET_STATS (MsgSend)          ->   the owner's ring is drained before any of its messages
```

The ring (`include/cg_ring.h`, `core/cg_ring.c`) has 8 slots of one request (up to 1,600 bytes) and its
reply. Each side publishes with a release store of a 64-bit counter (`posted`, `completed`) and reads
the other's with an acquire load. The QNX parts are in `qnx/common/cg_ring_qnx.h`, `cg_monitor.c`
(`ring_attach`, `ring_drain`) and `cg_replay.c` (`ring_attach`, `ring_call`).

Nothing of the monitor's semantics changes. A batch from the ring goes through the same
`cg_server_dispatch` as a batch from `MsgSend`, with the same session check, request-id rules, BUSY and
log records. `RING_ATTACH` is a transport message that `cg_monitor` answers itself, only with
`--shm-ring`; without it the dispatcher refuses the type like any unknown one, so the protocol of
`cg_protocol.h` is unchanged.

## Security and robustness

Shared memory is writable by both processes, so neither side trusts what the other wrote.

* **Who can open it.** The object is anonymous (`SHM_ANON`, no name in `/dev/shmem`), and the handle is
  created for the session owner's pid only (`shm_create_handle`). Only the session owner may attach
  (`EPERM` otherwise), and only once (`EBUSY`).
* **Sealed size.** `SHMCTL_SEAL` fixes the object's size, so the client cannot shrink it under the
  monitor's mapping (no `SIGBUS` in the monitor).
* **Private cursors.** Each side keeps its own position in private memory and never reads it back from
  the shared block.
* **No check-then-use.** The monitor copies a request into private memory before anything looks at it;
  validation and dispatch run on the copy.
* **Impossible values end the ring.** A counter that no correct peer could have written (for example
  more posted requests than slots) is `EPROTO`: the monitor drops the ring, keeps serving, and the
  client's batches time out (unknown outcome, never resent).
* **Owner-only doorbell.** A ring pulse from any other connection is counted as stray and ignored.
* **Order.** Before the monitor dispatches any `MsgSend` message of the ring's owner (FLUSH, for
  example), it drains the owner's ring, so batches and control requests keep the order the client sent
  them in. On the owner's disconnect pulse, what it posted is served first, then the ring is removed.
* **Control stays on `MsgSend`.** A request other than `FRAME_BATCH` posted to the ring is refused
  (`EINVAL`).

Tests: `test_ring` (host and target): round trip, refusal, size limits, 1,000 laps of the wrap, a
hostile producer and a hostile consumer (every impossible counter), and 200,000 pipelined requests
between two threads. On the target, three negative runs (below).

## Results on QNX 8.0 in QEMU

Second pass, msg and ring interleaved in three rounds so that the load of the emulator's host affects
both alike (`qnx_evidence/2026-12-14_shm_ring/compare.md`, made with `compare_runs.py`):

| Scenario | msg: round trip p50 | ring: round trip p50 | msg / ring elapsed | Verdicts |
|---|---|---|---|---|
| flood (1,601 requests as fast as possible) | 0.42 to 0.51 ms | 0.47 to 0.68 ms | 6 s / 7 to 8 s | none (flood) |
| n1, `normal.conf`, real time | 0.66 to 0.80 ms | 0.82 to 0.85 ms | 14 to 15 s / 14 s | 100 / 0 / 0 both |
| vibration, catch-up (1,186 requests of 32 frames) | 1.42 to 1.85 ms | 1.23 to 1.51 ms | 26 to 29 s / 28 to 29 s | 47 / 0 / 3 both |
| d1, `demo.conf` | 0.75 ms | 0.92 ms | 15 s / 14 s | 91 / 1 / 8 both |
| `lost_candidate` (backpressure) | 0.83 ms | 0.85 ms | 20 s / 19 s | 80 / 0 / 17 both |

Every run of both transports in that pass was COMPLETE, sealed and verified, with the same window
verdicts.

One frame per request (vibration with `--no-catch-up`: 37,810 requests in one scenario second, the
heaviest load), interleaved in two rounds (`qnx_evidence/2026-12-14_shm_ring/ring3/`):

| Round | msg | ring |
|---|---|---|
| 1 | COMPLETE in 23 s, round trip p50 0.16 ms | every frame delivered, round trip p50 0.17 ms, but sealing the run on the target (`cg_runcheck`) took longer than its 30 s limit: TIMEOUT |
| 2 (the emulator slowed down: 125 to 168 us of core time per frame instead of about 50) | run deadline: 29,091 frames sent, INCOMPLETE | run deadline: 35,076 frames sent, INCOMPLETE |

Neither transport carries this load reliably under software emulation, and neither turned it into a
PASS. (In the first, not interleaved, pass the ring version of this run reached its deadline while the
msg version completed; the emulator's speed changed between the two, so that pass is not used for the
comparison.)

Negative runs:

| Run | Expected | Seen |
|---|---|---|
| ring client, monitor without `--shm-ring` | INCOMPLETE, attach refused | INCOMPLETE, 0 frames sent, "ring abandoned" |
| msg client, monitor with `--shm-ring` | COMPLETE, ring unused | COMPLETE, 0 attaches |
| client corrupts the ring after 9 batches (`cg_replay_ring_fault`, a test build) | run INCOMPLETE, monitor exits 0, ring dropped | monitor: "take: Protocol error; the ring is dropped"; monitor exit 0; client UNKNOWN_OUTCOME after 10 batches, nothing resent |

## What this shows, and what it does not

The ring works and keeps every guarantee of the monitor, but on this platform it is **not faster** than
native message passing. For one request at a time it needs more kernel calls than `MsgSend`: a pulse
to the monitor, the monitor's `MsgReceive` of that pulse, `MsgDeliverEvent`, the client's timer and
`MsgReceivePulse`, against one `MsgSend` with its receive and reply. QNX message passing already copies
a request directly between the two address spaces, and the requests here are at most 1.6 KB, so the
copy the ring saves is small. Under software emulation every kernel call is expensive: measured, the
ring is between equal and a third slower per request, and about equal for 32-frame batches.

The ring would pay off where it can do what `MsgSend` cannot: several requests in flight per doorbell
(the 8 slots are there, the drain already serves every posted request and delivers one pulse), or large
payloads. The client's automaton sends one batch at a time and waits for its reply, because a BUSY
retry and the rule "never resend after an unknown outcome" are decided per batch; pipelining would need
that rule per slot. That is not done. On hardware the balance may differ, and it has not been measured.
