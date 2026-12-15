# CHRONOGATE

**Can these sensor readings be fused right now? A temporal-integrity monitor for multi-sensor systems on QNX 8.0.**

## Engine diagnostics and asynchronous logging

[Reproduce the new checks](docs/engine_logging.md) for calibration quality, sensor disagreement,
long gaps and the optional QNX writer. The walkthrough below preserves the original detector example.
The revised detector has separate times for an initial warning and agreement between both channels.

## Try the recorded QNX run

**A 500 ms fuel sensor delay triggers a false engine alarm at 12.10 s.** Give the same detector only
time-aligned samples and its first alarm moves to 44.55 s, after the simulated efficiency loss at 40 s.

1. Download [demo.html](docs/demo.html) using GitHub's **Download raw file** button and open it locally.
   English and Russian are built in. No installation, server or network is needed for playback.
2. Choose **1. Late fuel data** to inspect window 243, then **4. Detection** for window 892.
   Use the arrow keys on the timeline to step by 50 ms.
3. [Check the source windows](docs/qnx_evidence/2026-12-14_catch_up/avionics/twin/windows.csv) or run `scripts/avionics.sh` on a Linux or macOS host to regenerate the synthetic host experiment.
4. Open **Benchmark** to compare four alternative matchers with CHRONOGATE on 1,000 scored windows. On a drifting GPS
   clock, switch the age check off and on, and open any window to see its bounds and the raw QNX rows behind the verdict.
5. New to the page? **Guide** (or the **?** button) explains every panel, verdict and term, and its **Show** buttons
   highlight each part on the page.

QNX 8.0 in QEMU produced the recorded verdicts. The Python host simulated the engine and computed
the alarms. Times on the slider are event times. The result does not measure end-to-end latency.

## In 20 seconds

Robots, vehicles, aircraft and power grids combine readings from many sensors. Each sensor has its own clock,
rate and transport. A fusion step usually pairs the "latest value" of each one. That rule alone cannot establish whether those
values were actually taken at nearly the same moment, or whether one of them is stale, lost or comes from a node
that just rebooted.

CHRONOGATE checks exactly that, for every fusion window, and answers one of three things:

| Verdict | Meaning |
|---|---|
| **PASS** | The samples were provably taken within the allowed skew, and nothing that could have changed the selection was lost. |
| **FAIL** | The samples were provably too far apart in time. |
| **INDETERMINATE** | The evidence is not enough to decide, and the reason is recorded (a lost candidate, an unknown clock, a node that left). |

Missing evidence never becomes a PASS. Every run is sealed with SHA-256 and re-checked by two independent
validators, one in C and one in Python. CHRONOGATE is **observe-only**: it reads 48-byte timing records (source,
clock domain, generation, sequence, capture time and its uncertainty) and never blocks, delays or changes the
data or commands of the system it watches.

## Why it matters

A camera frame paired with lidar data from 40 ms earlier
fuses without error. A node that rebooted restarts its sequence counter, and a latest-value consumer cannot tell.
A clock that is 25 ms off still produces plausible numbers. These faults are silent, so the consumer has to be
told when the time evidence is missing.

The synthetic avionics demo in this repository shows the difference that makes. The same scripted "AI autopilot"
misbehaves six times, and the same command arbiter guards it, fed in two different ways:

| Arbiter input | Max angle of attack | Time above 15° (stall region) |
|---|---|---|
| no arbiter | 25° (model limit) | from 3.4 s on |
| latest sensor values, always treated as good | 17.8° | 0.68 s |
| **CHRONOGATE window verdicts** | **11.14°** | **0 s** |

An engine digital twin shows the same pattern. Fed latest values, it raises a false alarm at 12.1 s, caused by a
500 ms transport delay. Fed only PASS windows, it raises no false alarm and finds the real degradation 4.55 s after
onset. Both use small synthetic models ([docs/avionics.md](docs/avionics.md)), not flight results. They give the
same figures when the verdicts come from the QNX monitor and the decisions from the QNX arbiter process in QEMU
([docs/TEST_REPORT.md](docs/TEST_REPORT.md)).

**Who benefits:** teams who integrate multi-sensor systems on QNX (robotics, ADAS and vehicle test benches,
avionics rigs, microgrid controllers), safety and test engineers who need evidence that fused data was
time-consistent, and anyone replaying recorded sensor logs (ROS 2 / MCAP import is included).

## How QNX is used

The monitor is built around QNX native message passing. It is not a Linux program with a QNX port.

| QNX feature | Where | Why it is used |
|---|---|---|
| `name_attach` / `name_open`, `MsgSend` / `MsgReceive` / `MsgReply` / `MsgError` | `qnx/cg_monitor`, `qnx/cg_replay` | Synchronous, copy-once IPC: a producer is blocked until the monitor has decided on its batch. That gives exact backpressure (`BUSY`), a reply-length contract, and no hidden queue between producer and monitor. |
| `TimerTimeout(CLOCK_MONOTONIC, SEND \| REPLY)` | `qnx/cg_replay` | Every IPC call is bounded by the kernel. A timed-out request has an unknown outcome and is **never** resent. |
| Pulses: `timer_create` + `SIGEV_PULSE_INIT`, `_PULSE_CODE_DISCONNECT`, `_PULSE_CODE_UNBLOCK` | `qnx/cg_monitor` | Window timeouts are handled in the same receive loop as data. A producer that dies closes its windows as `DISCONNECT`, never as a silent PASS. |
| `CLOCK_MONOTONIC`, `clock_nanosleep(TIMER_ABSTIME)` | `qnx/common` | One common time scale for all clock domains, and pacing without drift. |
| Resource manager: `resmgr_attach`, `iofunc_*`, `devctl`, `SCHED_FIFO` | `qnx/cg_arbiter` | The command arbiter is served at `/dev/cg_arbiter`, so a controller talks to it like a device. |
| SDP 8.0 toolchain: `qcc -Vgcc_ntox86_64`, `mkqnximage` | `qnx/Makefile` | Built with QNX SDP 8.0.6 (GCC 12.2.0), with no warnings, and run on a QNX 8.0 image in QEMU. |

The temporal core is portable C11 with no allocation and no QNX calls. The QNX processes and the host simulator
link the **same** core, so the logic tested on a laptop is the logic that runs on the target.

## Architecture

```mermaid
flowchart LR
    subgraph target["QNX 8.0 target (QEMU x86_64 so far)"]
        P["cg_replay<br/>producer / client automaton"] -->|"MsgSend: HELLO, FRAME_BATCH, FLUSH"| M["cg_monitor<br/>MsgReceive loop + timer pulses"]
        M -->|"MsgReply: ACK, BUSY, DUPLICATE"| P
        M --- C["portable C11 core<br/>sequence, clock mapping,<br/>alignment windows, loss ledger"]
        M --> D[("run directory<br/>events, windows, batches, ipc")]
        S["run_qnx.sh supervisor"] -.->|"start / stop by PID"| M
        S -.-> P
        S --> RC["cg_runcheck<br/>seal: manifest + SHA-256"]
        RC --> D
    end
    D --> V["analyze_run.py<br/>independent 2nd validator"]
    V --> R["receipt, HTML report,<br/>window cards"]
    V --> I["Intelligence (offline)<br/>temporal contracts, failure diagnosis"]
    A["command arbiter<br/>/dev/cg_arbiter (separate process)"]
    D -.->|"verdicts, via the demo driver"| A
```

1. **Producers** send batches of timing records over QNX message passing. Each request carries a request id and
   an attempt number, and the session starts with a SHA-256 digest of the configuration.
2. **The monitor** checks sequences (8 to 64-bit wrap-around, reorder window, restarts as new generations), maps
   every clock domain to `CLOCK_MONOTONIC` with its uncertainty, and builds **alignment windows by event
   time**. For each window it computes the exact skew bounds, records any loss in a bounded per-member ledger,
   and closes the window exactly once with a status, an evidence level and a verdict.
3. **The run is sealed.** The supervisor stops the processes and `cg_runcheck` writes a manifest of sizes and
   SHA-256. A run is COMPLETE only if producer, monitor and validator all succeed.
4. **Offline**, a second validator written independently in Python re-derives every verdict. A receipt binds the
   result to the exact bytes. The Intelligence layer checks temporal contracts and ranks failure hypotheses as
   CONSISTENT, CONTRADICTED or UNKNOWN (never "the cause").

The command arbiter is a **separate** process and the monitor does not link it. Full design:
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Results

Status keys follow [docs/CLAIMS.md](docs/CLAIMS.md). **HOST**: automated tests on Linux. **FORMAL**: also checked
by an SMT model, exact solver or exhaustive oracle. **QEMU**: run on QNX 8.0 x86_64 in QEMU with software
emulation (functional results only, no real-time figures). **TARGET-PENDING**: the code exists but the QNX result
does not.

| What | Result | Status |
|---|---|---|
| 13 Dec host test suite: 66 CTest tests (unit, end-to-end, fault injection, both validators, tools) | gcc ASan+UBSan 66/66; Release 60/60 and clang 60/60 (6 slow tests run in the sanitizer pass) | HOST |
| Exact skew bound `U = max over i≠j of (h_i − l_j)` | equal to enumeration and a Z3 model | FORMAL |
| Sample lifecycle (admission, retention, overflow, late data) | SMT: no counterexample up to 4 windows × 4 samples; 1,000 cases vs an ideal unbounded model; 3,000 split-batch scenarios, 0 unexplained differences | FORMAL |
| Temporal contracts (bounded MTL, three-valued) | 3,000 cases equal to per-nanosecond brute force | FORMAL |
| Failure diagnosis and restoration plan | relaxation sound and SMT exact on 400 random graphs; MILP plan equal to exhaustive search | FORMAL |
| Command arbiter | 92/92 SMT properties on 5 envelopes (reference model); C equals the model on 90,001 frames | FORMAL + HOST |
| QNX build | `make -C qnx clean all tests` with qcc 12.2.0: no errors, no warnings | QEMU |
| 13 Dec unit tests on QNX 8.0 | 19/19 test binaries pass on the target | QEMU |
| End-to-end on QNX 8.0 | `normal.conf`: exactly the 1 expected anomaly; `demo.conf`: 7/7 injected faults found; repeat run: 100/100 windows identical | QEMU |
| Six scenarios on QNX 8.0 | all sealed and verified, window counts equal to the host; 5 exactly as expected, vibration has the same verdicts but more `AGE_EXCEEDED` events (emulator too slow, see below) | QEMU |
| Arbiter as `/dev/cg_arbiter` | 317/317 checks on the target; 30,001 frames byte-identical to the host process; 0 mismatches against the reference model | QEMU |
| Avionics scenarios on QNX 8.0 | QNX monitor verdicts and QNX arbiter decisions: every figure equal to the host's (max AoA 11.14°, lane switch 59 ms, fallback 49 ms, twin 4.55 s) | QEMU |
| Temporal benchmark: 10 synthetic recordings, 1,000 windows scored by true time, 4 alternative matchers ([details](docs/age_check.md)) | with the opt-in age check: unsafe PASS 66 → 0, no new false FAIL, no new coverage loss; check off: byte-identical to before | QEMU + HOST |
| Timing on QNX hardware, Qnet, hard real-time bounds | not measured | TARGET-PENDING |

### Scenarios: host reference vs QNX 8.0 in QEMU

Windows by verdict: PASS / FAIL / INDETERMINATE.

| Scenario | What goes wrong | Host | QNX 8.0 (QEMU) |
|---|---|---|---|
| `normal` | nothing | 100 / 0 / 0 | 100 / 0 / 0 |
| `clock_offset` | the GPS reference stamps 20 frames 25 ms late | 80 / 20 / 0 | 80 / 20 / 0 |
| `lost_candidate` | 1 kHz IMU, GPS held 400 ms in transport, candidates may be evicted | 80 / 0 / 17 | 80 / 0 / 17 |
| `distributed_nodes` | a node leaves for 2 s and returns rebooted | 119 / 0 / 41 | 119 / 0 / 41 |
| `vibration` | 25.6 kHz accelerometer + 12.8 kHz microphone, burst loss and late samples | 47 / 0 / 3 | 47 / 0 / 3 |
| `microgrid` | grid loss; the PV inverter loses time sync for 1 s | 70 / 10 / 40 | 70 / 10 / 40 |

In the 13 Dec `vibration` baseline, the producer replays one second of data (37,810 frames) with one IPC round trip per frame. Under QEMU software
emulation a round trip takes about 0.6 ms, so nearly every frame arrives late, and the monitor reports 37,809
`AGE_EXCEEDED` events instead of the 128 that were injected. It reports the slowdown and does not hide it. The
verdicts are unchanged because they are judged on capture times. On 14 Dec, [catch-up batching](docs/qnx_qemu_run.md) reduced the message count to 1,186.
The late-frame count stayed at 37,809. [Shared memory](docs/shm_ring.md) showed no consistent speedup
with one outstanding request, so MsgSend remains the default.

Full results, environments and logs: [docs/RESULTS.md](docs/RESULTS.md). A second complete pass on host and target,
with every difference explained and the risks a reviewer should know: [docs/TEST_REPORT.md](docs/TEST_REPORT.md).
The first QNX run and the defects it found: [docs/qnx_qemu_run.md](docs/qnx_qemu_run.md).

## Quick start

### On a Linux or macOS host

Needs CMake ≥ 3.16, a C11 compiler and Python 3. The formal tests also need `z3-solver`, `highspy` and `numpy`;
without them those tests are skipped, not failed.

```sh
git clone https://github.com/olmos2007/chronogate.git && cd chronogate
python3 -m pip install z3-solver highspy numpy cryptography mcap   # optional: formal and signing tests

cmake -S . -B build && cmake --build build -j
ctest --test-dir build --output-on-failure        # test count depends on the build

scripts/reproduce.sh clock_offset                 # one scenario end to end; the last line is the HTML report
scripts/reproduce.sh usecases                     # distributed nodes, vibration, microgrid
BUILD=build sh scripts/avionics.sh runs/avionics  # arbiter, lane reconfiguration, engine twin
```

`reproduce.sh` builds the tools, runs the scenario through the same core in virtual time, seals it, writes a
receipt outside the run, and checks the verdicts written in `config/episodes/expected.json` before any run.
Explain one decision with `python3 tools/window_card.py RUN --mode host --window 1:21`.

### On QNX 8.0 (QEMU x86_64)

Tested with **QNX SDP 8.0.6**, `qcc` (GCC 12.2.0) for `gcc_ntox86_64`, and a QNX 8.0.0 image built with
`mkqnximage` and run in QEMU 11.1 (2 vCPU, 1 GB, TCG).

```sh
source ~/qnx800/qnxsdp-env.sh            # Windows: qnxsdp-env.bat
make -C qnx clean all tests              # monitor, replay, runcheck, unit tests
make -C qnx/cg_arbiter clean all tests   # optional: the arbiter resource manager

mkdir img && cd img                      # target image with SSH, in an empty directory
mkqnximage --type=qemu --arch=x86_64 --ssh-ident=$HOME/.ssh/id_ed25519.pub --data-size=512
```

Start QEMU with SSH forwarded (the full command is in [docs/qnx_qemu_run.md](docs/qnx_qemu_run.md#reproduce)),
copy `qnx/build/gcc_ntox86_64/` (keeping that path, or set `BIN=`), `config/` and `scripts/` to `/data/cg` on
the target, then run there:

```sh
cd /data/cg
sh scripts/run_unit_qnx.sh               # unit tests on the target
sh scripts/run_episodes_qnx.sh           # six supervised, sealed runs over native message passing
```

Copy `/tmp/chronogate_runs` back. On the host, seal-check, verify and report each run with `tools/run_receipt.py`,
`tools/check_episode.py` and `tools/run_report.py` ([docs/episodes.md](docs/episodes.md)). More options, the
supervisor and the day-1 IPC probe: [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md).

### Offline log advisor (experimental)

`tools/log_advisor.py` reads a sealed run after the fact. It needs only Python 3 and numpy. It never
changes a verdict, the arbiter never reads it, and it is not on the QNX path.

It follows seven quantities per time bin: skew, throughput, accepted share, decided share, age budget,
verdict latency, and "physics". Without telemetry, physics is only a proxy (monitor CPU time per frame,
no energy is measured); with `--physical`, it is measured power, and temperature and other channels are
added. It tracks them with an adaptive state model with a gate, so it does not learn from anomalies,
and an explicit goal. A lasting change is never taken as a new normal: an abrupt one stays SHIFTED and
a slow one BASELINE_DRIFT until the state is back, a declared operating mode fits, or an operator
accepts it. It refuses to calibrate on a damaged state. For each incident it gives the quantities
behind it, the arbiter's verdicts in the same span, and six cause hypotheses (mode change, ageing,
fault, data corruption, one sensor, environment), each CONSISTENT, NOT_SUPPORTED or UNKNOWN.

```sh
python3 tools/log_advisor.py RUN --mode qnx --calibration NORMAL_RUN --json advisor.json
python3 tests/tools/test_log_advisor.py
```

On the committed QNX runs:

* 30 pairs of normal runs: no incident, every calibration clean;
* all 19 injected faults outside `vibration` found, in three passes; the skewed or lost source (GPS,
  NODE_C_ARM, GRID_PMU) named as consistent with a single-sensor error;
* in `lost_candidate`, the BUSY backpressure is flagged 0.4 to 0.5 s before the first INDETERMINATE
  window;
* in `vibration`, the frame age grows about 0.7 s per second through every run. The first version
  learned that as normal; now it is one BASELINE_DRIFT incident from about 0.55 s to the end.

Method, results and limits: [docs/log_advisor.md](docs/log_advisor.md).

## What CHRONOGATE does not claim

* **No certification.** It is not qualified or certified under DO-178C, ISO 26262, IEC 61508 or any other standard.
* **Observe-only.** The monitor never controls hardware and never alters the data or commands it observes. The
  avionics command arbiter is a separate demonstration process. The monitor does not link it, and the arbiter's
  SMT proofs cover its reference model, not the C code (the C is tied to the model by differential tests).
* **No real-time figures yet.** QNX results come from QEMU with software emulation. Its timing is not QNX
  performance. Nothing has run on hardware. Linux timings say nothing about QNX scheduling.
* **No causality claims.** The Intelligence layer reports which failure hypotheses are consistent with the
  evidence, never which one is the cause.
* **Synthetic data.** Scenarios, the corpus and the avionics and engine models are synthetic.
* **Not yet built:** Qnet transport across nodes (the monitor attaches a local name), signed receipts by default
  (Ed25519 signing exists as an optional tool), and hardware timing gates ([docs/target_validation.md](docs/target_validation.md)).
* **Research is separate.** Of five research experiments, two beat their baselines (CUSUM early warning and an RC
  holdover estimator). Neither feeds the verdicts. The other three are reported as negative results
  ([research/RESULTS.md](research/RESULTS.md)).

## Repository map

```
include/  core/      portable C11 core and the wire ABI (no QNX calls, no allocation)
qnx/                 cg_monitor, cg_replay (QNX processes, qcc Makefile); cg_arbiter (resource manager)
host/                cg_host_sim: the same core in virtual time, for host tests and scenarios
tools/               cg_runcheck (C validator), analyze_run.py (Python validator), receipts, reports,
                     Intelligence (contracts, failure propagation), MCAP import, window cards
arbiter/             command arbiter library and host process (separate from the monitor)
config/              scenarios, episodes and use cases with expected results, avionics envelopes
scripts/             run_qnx.sh supervisor, target runners, reproduce.sh, avionics.sh
tests/               unit (host and target), end-to-end, fixtures, tool and formal tests
docs/                design, protocol, results, claims; evidence: qnx_evidence/ (QNX target), evidence/ and
                     results/ (host logs); history/ (earlier versions, reviews, handoff notes)
research/            isolated experiments with their verdicts, not part of the monitor
```

## Documentation

| Document | What is in it |
|---|---|
| [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | components, data flow, window lifecycle, evidence chain, QNX process model |
| [docs/RESULTS.md](docs/RESULTS.md) | every test result with its environment and evidence |
| [docs/TEST_REPORT.md](docs/TEST_REPORT.md) | full pass on host and QNX 8.0 in QEMU: what matched, what did not and why, risks |
| [docs/CLAIMS.md](docs/CLAIMS.md) | every claim, its status and the test that backs it |
| [docs/qnx_qemu_run.md](docs/qnx_qemu_run.md) | the QNX 8.0 target run in QEMU, defects found and fixed |
| [docs/shm_ring.md](docs/shm_ring.md) | the optional shared-memory transport: how to switch it on, design, security, results |
| [docs/log_advisor.md](docs/log_advisor.md) | the offline log advisor (experimental): seven quantities, adaptive model, results on the QNX runs |
| [docs/BUILD_AND_RUN.md](docs/BUILD_AND_RUN.md) | detailed build, run and supervisor guide |
| [docs/protocol.md](docs/protocol.md), [docs/run_artifacts.md](docs/run_artifacts.md) | wire protocol, run files and their invariants |
| [docs/IMPROVEMENTS_SINCE_2026-11-02.md](docs/IMPROVEMENTS_SINCE_2026-11-02.md) | what was built during the hackathon window |
| [docs/README.md](docs/README.md) | index of all documents, current and historical |

## License

MIT, see [LICENSE](LICENSE).
