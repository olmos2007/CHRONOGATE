# CHRONOGATE

**Tagline** — A QNX 8.0 tool that checks whether sensor readings belong together in time and shows developers the evidence behind each decision.

**Category** — Developer Tooling & Host Tools  
**Repository** — https://github.com/olmos2007/CHRONOGATE  
**Built with** — C11, QNX SDP 8.0, QNX Neutrino, QEMU, Python, CMake, Z3, HiGHS, GitHub Actions

## Inspiration

An engine alarm goes off at 12.10 seconds. The engine is healthy. A fuel reading arrived half a second late, and the software combined it with a newer speed measurement. Every value looks plausible on its own. How can a developer find the bad pairing?

## What it does

CHRONOGATE reads timing records alongside a sensor pipeline. For each group of readings it checks the best and worst possible time separation, including clock uncertainty. PASS means the readings fit the timing limit. FAIL means they exceed it. INDETERMINATE means the available evidence cannot decide. A window card explains the result so a developer can trace it back to the input.

In our synthetic engine demo, the monitor accepted 1,040 of 1,200 windows. The host twin skipped the other 160. Its first alarm came at 44.55 seconds, 4.55 seconds after the simulated efficiency loss began. That is event time. A PASS can coincide with an engine fault because it describes the measurements' timing.

## How we built it

We share a C11 core between a host simulator and a QNX 8.0 monitor. On QNX, cg_replay sends timing records through native MsgSend IPC. The monitor receives batches and timer pulses, tracks which samples could have been lost and records a verdict per window. C and Python validators independently check the run. The host turns it into an HTML report and JUnit results for automated testing.

We built with QNX SDP 8.0.6 and qcc for x86_64 and ran QNX 8.0 in QEMU. The engine and alarm logic run in Python on the host. The README includes build commands, target setup and an offline walkthrough in docs/demo.html.

## Challenges we ran into

A dropped sample can change which readings a window selects. We reproduced a case where changing batch boundaries changed the evidence, then introduced a shared sample lifecycle and a loss ledger. A QNX run also exposed a startup issue in the shell supervisor and a replay client that bypassed the shared retry logic.

## Accomplishments that we're proud of

All six recorded scenarios produced the same window verdict counts on the host and QNX in QEMU. The vibration test exposed a separate performance problem. QEMU reported 37,809 late frames against 128 in the host reference. Batching cut message count from 37,810 to 1,186, but the late-frame count stayed high. We publish both measurements so developers can distinguish timing agreement at capture from delivery deadlines.

A second engine scenario, with six sources at 20 Hz, ran through the monitor on QNX. Of 401 windows, 396 were PASS. Exactly the five windows with a dropped fuel-inventory reading were held back from the twin. When we repeated it on our QNX VM with the current monitor, every verdict and the twin's input came out identical (`research/twinlive`, claim A9).

## What we learned

A missing reading can be the most useful result of a test. Showing why the twin skipped a window makes a false alarm easier to investigate. The monitor observes the pipeline. The application decides what to do with the verdict.

## What's next for CHRONOGATE

Measure end-to-end latency on physical QNX hardware and compare the detector against a timestamp-aware baseline on independent recordings. Current results cover synthetic inputs and software emulation. We make no certification or hard real-time claim.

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
* **14 December:** tested catch-up batching and an optional shared-memory ring on QNX in QEMU. Added a bilingual offline walkthrough of the engine run.
