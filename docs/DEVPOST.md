# Devpost submission text (draft)

Copy each section into the matching Devpost field. Items in square brackets still need a decision before
submitting.

* **Project name:** CHRONOGATE
* **Tagline (under 200 characters):** A QNX 8.0 monitor that tells a sensor-fusion system whether its readings
  were really taken together: PASS, FAIL, or INDETERMINATE when the evidence is missing. Never a guess.
* **Category:** [choose one category on the submission form]
* **Repository:** https://github.com/olmos2007/chronogate
* **Demo video:** [YouTube link, under 3 minutes]
* **Built with:** c, c11, qnx, qnx-sdp-8.0, qnx-neutrino, qemu, python, cmake, z3, highs, github-actions
* **Image gallery:** `docs/images/architecture.png` (architecture diagram; Devpost does not render the Mermaid
  diagrams of the README). Screenshots of a scenario report (`scripts/reproduce.sh clock_offset`, then open the
  printed HTML) and of a window card also work well.

---

## Inspiration

Every multi-sensor system makes the same quiet assumption: the readings it combines describe the same moment.
A robot fuses a camera frame with an IMU sample, a vehicle fuses radar with GPS, an aircraft compares two
air-data lanes, a microgrid balances a meter against an inverter. Each sensor has its own clock, rate and
transport. Most consumers pair the "latest value" of each stream and move on.

When that assumption breaks, nothing crashes. Data that is 40 ms stale fuses as smoothly as fresh data. A node
that rebooted restarts its counter. A clock that drifted 25 ms still produces plausible numbers. We wanted a
component whose only job is to check the time evidence, say so when it is missing, and never turn missing
evidence into a "yes".

We built it on QNX because QNX native message passing gives exactly the semantics such a monitor needs. A
producer stays blocked until the monitor has decided on its batch, so there is no hidden queue where frames age
uncounted. Backpressure is an explicit reply, send and reply waits can be bounded by the kernel, and a crashed
client shows up as a pulse.

## What it does

CHRONOGATE receives 48-byte timing records from each sensor stream: source, clock domain, generation, sequence
number, raw capture time and its uncertainty. It does not need the sensor payload. For every fusion window it
decides:

* **PASS:** the selected samples were provably taken within the allowed skew, and nothing that could have
  changed the selection was lost;
* **FAIL:** the samples were provably too far apart;
* **INDETERMINATE:** the evidence is not enough, with the reason recorded (a lost candidate, an unknown clock, a
  node that left or rebooted, an early close).

On the way it checks sequence integrity (8 to 64-bit wrap-around, reordering, restarts as new generations), maps
each clock domain onto `CLOCK_MONOTONIC` with its uncertainty, computes exact skew bounds, and keeps a bounded
ledger of every sample it had to give up.

Every run is sealed with SHA-256 and re-checked by two validators, written independently in C and Python, that
must reach the same verdicts. A receipt binds the result to the exact bytes. An offline Intelligence layer checks
temporal contracts (bounded temporal logic) and ranks failure hypotheses as consistent, contradicted or unknown,
never as "the cause". One command reproduces any scenario and writes a self-contained HTML report, and a "window
card" explains any single decision with numbers read from the run.

CHRONOGATE is **observe-only**: it never blocks, delays or changes the data or commands of the system it watches.
To show what a consumer can do with its verdicts, we added a **separate** command arbiter that supervises an
untrusted "AI autopilot" in a synthetic aircraft model. Fed CHRONOGATE verdicts, the arbiter keeps the angle of
attack at or below 11.14° through six injected misbehaviours. Fed latest values that are always treated as good,
it reaches 17.8°, and with no arbiter the model goes to 25°. An engine digital twin fed only proven windows finds
a real degradation 4.55 s after onset with no false alarm, while a latest-value twin raises a false alarm on a
500 ms transport delay. These are synthetic host simulations, not flight results.

## How we built it

* **A portable C11 core** (`core/`) with no QNX calls, no allocation and no I/O. It covers sequence and clock
  handling, alignment windows by event time, the sample lifecycle rule, the loss ledger, and evidence and
  verdicts. The QNX processes and a host simulator link the same object files.
* **QNX processes** (`qnx/`): `cg_monitor` is a server built on `name_attach`, a `MsgReceive` loop and tick
  pulses from `timer_create(CLOCK_MONOTONIC)` with `SIGEV_PULSE_INIT`, with `_PULSE_CODE_DISCONNECT` handling.
  `cg_replay` is a producer that uses `name_open` and `MsgSend` under `TimerTimeout`, and runs a portable client
  automaton that never resends a request whose outcome is unknown. A wire ABI is pinned by `_Static_assert`, and
  a SHA-256 configuration digest is exchanged in HELLO. A supervisor script, `run_qnx.sh`, runs phase budgets
  and PID-based cleanup on the target.
* **The arbiter as a QNX resource manager** (`/dev/cg_arbiter`, `resmgr_attach`, `devctl`, `SCHED_FIFO`). It
  shares its frame codec with the host process, so the target runs exactly the code the host tests check.
* **Formal methods where they pay off.** Z3 proves the exact skew bound and, through a model, the sample
  lifecycle rule (no counterexample up to 4 windows × 4 samples). The temporal-contract evaluator is checked
  against per-nanosecond brute force. A MILP restoration plan is checked against exhaustive search. 92 SMT
  properties cover the arbiter's reference model, and differential tests tie the C to that model on 90,001
  frames with 0 mismatches.
* **Testing:** 66 CTest tests under AddressSanitizer and UBSan, plus Release and clang builds and GitHub Actions.
  Expected results for every scenario are written down before any run.
* **The target:** QNX SDP 8.0.6, `qcc` (GCC 12.2.0), and a QNX 8.0 image from `mkqnximage` running in QEMU on a
  Windows PC.

[Optional, keep or remove:] Much of the code and documentation was written with AI coding assistants under our
direction and review. Every claim in the repository is tied to a test or a log that anyone can re-run.

## Challenges we ran into

* **Getting "exact" right.** An earlier version bounded window skew by `max(h) − min(l)`, which compares a sample
  with itself and can overstate the bound by up to 2×. The exact bound `max over i≠j of (h_i − l_j)` is now
  checked against enumeration and Z3.
* **Silent loss at batch boundaries.** A review of the previous version found that it could drop a late but
  still useful sample depending on how frames were split into batches. Our SMT model of the old rule produces
  that counterexample, and it replays in C. We replaced the rule with one lifecycle decision for admission, commit, late arrival, retention
  and overflow, plus a loss ledger that every window's evidence reads.
* **Unknown outcomes.** A `MsgSend` that times out may already have been executed. The client never resends it.
  The server refuses a request id that goes backwards and answers `DUPLICATE` to a repeat, so a batch can never
  be committed twice.
* **The first real QNX run found two defects that host tests could not.** QNX 8.0 `ksh` treats an empty `"$@"`
  under `set -u` as an error, so the supervisor never started the client. `cg_replay` still used its own send
  loop instead of the shared client automaton, so both validators correctly refused every QNX run. Both are fixed
  and documented with the failing logs.
* **Emulation limits.** The 25.6 kHz vibration scenario needs 37,810 IPC round trips in one second, which QEMU
  software emulation cannot deliver. The monitor reported every late frame (37,809 `AGE_EXCEEDED` events instead
  of 128) and kept the correct verdicts. It did not hide the slowdown, but it also means our QEMU timing numbers
  are not QNX performance figures.
* **Staying honest.** We label every result HOST, FORMAL, QEMU or TARGET-PENDING. We publish negative research
  results: three of five experiments did not beat simple baselines.

## Accomplishments that we're proud of

* The same core runs on Linux and on QNX 8.0. On the QNX target, **19/19 unit tests** pass, and all **six
  scenarios** are sealed and verified with the same window counts as the host. Five match exactly, and the sixth
  has the same verdicts.
* On QNX 8.0: the baseline shows exactly the one designed anomaly, **7 of 7** injected faults are found, and a
  repeat run gives **100 of 100** identical windows.
* The arbiter resource manager on QNX answered **30,001 frames byte for byte** like the host process, with 0
  mismatches against an independent reference model. With the QNX monitor and the QNX arbiter process in the loop,
  the avionics demo gave every figure of the host run.
* **66 of 66** host tests pass under AddressSanitizer and UBSan, and the formal checks cover the skew bound, the
  lifecycle rule, the contract language, diagnosis and the arbiter (92 of 92 properties).
* A missing piece of evidence can never become a PASS, and two independent validators enforce that on every run.

## What we learned

* QNX message passing turns flow control and failure into explicit, testable states (blocked, `BUSY`, timed out,
  disconnected). That is exactly what a monitor needs.
* INDETERMINATE is a feature. Most fusion pipelines have no way to say "I cannot tell", and that is where silent
  errors live.
* A real target run is worth more than another week of host tests. Both target defects were invisible on Linux.
* Writing the expected result down before the run, and making two validators agree, kept us from fooling
  ourselves.

## What's next for CHRONOGATE

* Run on QNX hardware, and in QEMU with KVM or WHPX acceleration, then publish real-time figures: IPC latency,
  worst-case handler time and behaviour under load with priorities and adaptive partitioning.
* Producers on other nodes over Qnet (today the monitor attaches a local name).
* Let the arbiter read verdicts straight from the monitor and own the actuator path. Today the demo driver passes
  them in.
* Put the interval clock-calibration module into the mapping path, and add calibrated CUSUM early warnings to
  the reports.
* Replace synthetic scenarios with real recordings (ROS 2 / MCAP import already works for two topics).
* Sign receipts by default.

## Improvements made after 2 November 2026

The full dated list is in `docs/IMPROVEMENTS_SINCE_2026-11-02.md`. In short:

* **9 December:** protocol 3, with the config digest in HELLO, request ids and attempts, `DUPLICATE`, monotonic
  generations and one outcome per window.
* **10 December:** exact P99.9 latency measurement, a 5.5-hour Linux endurance run, end-to-end retry histories,
  external receipts, GitHub Actions for both engines.
* **12–13 December (V3.3 "Verified Core"):** the exact skew bound, the single lifecycle rule and loss ledger,
  evidence and verdicts, one validation contract for C and Python, the client automaton, temporal contracts,
  streaming verification, failure propagation diagnosis, clock calibration, signed receipts and research
  experiments.
* **13 December:** three use cases (distributed nodes, 25.6 kHz vibration, microgrid); the avionics arbiter, lane
  reconfiguration and engine twin; the **first build with QNX SDP 8.0 and the first runs on QNX 8.0 in QEMU**,
  including the arbiter resource manager.

## What CHRONOGATE does not claim

There is no certification of any kind and no hard real-time claim. Nothing has run on hardware yet, and QEMU
timing is not QNX performance. The monitor is observe-only, and the arbiter is a separate demonstration whose
proofs cover its reference model, not the C code. Scenarios and the aircraft and engine models are synthetic.
