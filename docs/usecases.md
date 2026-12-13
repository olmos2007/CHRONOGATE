# Use cases

Each use case is a ready-to-run scenario. It has a configuration in `config/usecases/`, a one-command run, expected results recorded in advance in `config/episodes/expected.json`, an HTML report, and the CTest `usecases`.

```
scripts/reproduce.sh distributed_nodes [OUT_DIR]     # one use case
scripts/reproduce.sh usecases [OUT_DIR]              # all of them
```

The last line printed is the path of the report. The run exits 0 only if the run verifies and every expected result holds.

CHRONOGATE only observes and checks time. It controls nothing. In every use case it tells the system it observes whether a set of measurements is temporally consistent (PASS), provably not (FAIL), or cannot be decided from the evidence (INDETERMINATE, with the reason). What the system does with that answer is outside CHRONOGATE.

All runs here are on the host in virtual time (`cg_host_sim`, the same core as the QNX monitor). They say nothing about timing on a QNX target. `scripts/run_episodes_qnx.sh` includes the use cases for the target run. On QNX 8.0 in QEMU (software emulation, 2026-12-13) distributed nodes and microgrid are AS EXPECTED with the host's counts. Vibration (37,810 frames in 1 s) has the host's verdicts, but under emulation every frame arrives late, so it reports 37,809 `AGE_EXCEEDED` events instead of 128; in a slower emulator run the client stopped at its deadline and the run was INCOMPLETE without a verdict (`docs/qnx_qemu_run.md`).

## 1. Distributed nodes

**Situation.** Three controllers on separate boards (a cell controller, a conveyor, a robot arm), each stamping data with its own clock, feed one fusion step. A node can leave the network and come back after a reboot without the system stopping.

**Scenario** (`config/usecases/distributed_nodes.conf`, 8 s).
- Node A, the cell controller, is the reference at 20 Hz, on the monitor's own clock.
- Node B (conveyor) and node C (arm) are members at 50 Hz. Each has its own calibrated linear clock: a microsecond counter with 20 µs mapping uncertainty, and 100 ns ticks with 50 µs.
- max_skew is 10 ms; each member's tolerance is 10 ms.
- At 3.0 s node C disappears. Its frames 150..249 never arrive.
- At 5.0 s node C returns rebooted: generation 2, sequence counter from 0.

**Expected and host result** (160 windows): 119 PASS, 0 FAIL, 41 INDETERMINATE.

| Windows | Time | Verdict | Why (from the window card) |
|---|---|---|---|
| 1..60 | 0–2.95 s | PASS | all three nodes present, skew within 10 ms with its bounds |
| 61..96 | 3.0–4.75 s | INDETERMINATE (INCOMPLETE, closed on timeout) | "missing NODE_C_ARM": completeness is its own contract, so no skew verdict is given |
| 97..101 | 4.8–5.0 s | INDETERMINATE (ABORTED) | node C restarted (new generation) while these windows were open |
| 102..160 | 5.05 s on | PASS | node C's generation-2 samples are selected again (card shows `NODE_C_ARM #2 gen 2`) |

Events: one SOURCE_SILENT and one SOURCE_RECOVERED for node C, one SOURCE_RESTART, five WINDOW_ABORTED.

**What it shows.**
- While a node is gone, no window passes on the data of the other two: the monitor does not hide the absence behind a false PASS.
- The departure, the return and the new generation are recorded as separate facts.
- Trust comes back on its own once the node's new generation arrives, with no restart of the monitor.

**QNX and Qnet, stated plainly.** QNX native message passing is network-transparent through Qnet, so a producer on another node can in principle send to the monitor with the same `MsgSend` calls. Today `cg_monitor` attaches its name locally (`name_attach(NULL, name, 0)`). A producer on another node would need the name attached globally (`NAME_FLAG_ATTACH_GLOBAL` with the global name service `gns`), or the monitor reached by its `/net/<node>` path. Neither is implemented or tested. The scenario models the nodes' clocks, departure and return; it does not run over Qnet.

## 2. High-rate vibration stream (predictive maintenance)

**Situation.** A turbine, a compressor or a machine tool is monitored for bearing defects from high-rate vibration and acoustics, autonomously, without a cloud. The defect analysis (order tracking against the shaft angle) is only as good as the stream it gets. CHRONOGATE does not analyse bearings. It proves the stream is complete and in time, names every window it cannot vouch for and why, and keeps its memory bounded so it cannot disturb anything else on the node.

**Scenario** (`config/usecases/vibration.conf`, 1 s).
- A keyphasor gives one pulse per revolution (3000 rpm, 50 Hz) and is the reference.
- Each pulse needs the accelerometer sample at that instant (25.6 kHz, own ADC sample clock, within 20 µs) and the acoustic sample (12.8 kHz, within 40 µs). max_skew is 50 µs.
- Every sample is a frame with its own sequence number: 38,450 frames scheduled in 1 s.
- Policy `strict_backpressure`. The monitor refuses to start if a member's retention envelope exceeds its 256-slot buffer. Here: accelerometer 131 slots, acoustic 67 (`capacity_envelope: VERIFIED`).
- Injected: a burst of 640 accelerometer samples (25 ms, 398.4–423.4 ms) is lost. 128 acoustic samples (10 ms, 700–709.9 ms) arrive 25 ms late.

**Expected and host result** (50 windows): 47 PASS, 0 FAIL, 3 INDETERMINATE.

| Window | Pulse | Verdict | Why (window card and events) |
|---|---|---|---|
| 1:21 | 400 ms | INDETERMINATE | missing ACCEL_BEARING: no sample came, the window closed on its timeout |
| 1:22 | 420 ms | INDETERMINATE | missing ACCEL_BEARING: samples came, none within 20 µs of the pulse |
| 1:36 | 700 ms | INDETERMINATE | missing ACOUSTIC: the late samples were refused (128 AGE_EXCEEDED, 128 STALE_SEQUENCE) |
| the other 47 | | PASS | skew bounded by its uncertainty, e.g. [L, U] = [0, 3 µs] against 50 µs |

The losses are counted exactly: GAP_CONFIRMED is 640 for the accelerometer and 128 for the acoustic sensor. 37,810 frames reached the monitor and were processed (38,450 − 640); the 128 late ones among them were refused. There were no BUSY replies, no evictions and no overflow.

The monitor keeps a sample only while a window could still need it. Samples between pulses retire after 5 ms and are recorded in the loss ledger as RETENTION: 28,275 of them in this run. None lay within tolerance of a window, so no window carries the LOSS flag.

**Throughput on the host.** The whole run takes 0.153 s (median of 7 runs), about 247,000 frames per second, with logs written and a peak RSS of 14.7 MB. That is about 6.4 times the 38,450 samples per second of the scenario. The machine was a cloud VM (Intel Xeon 2.1 GHz, 4 CPUs, one used), Release build. The run is in virtual time, and this says nothing about a QNX target. The per-frame cost on the host is measured in `docs/overhead_host.md`.

**What it shows.**
- Lost and late samples are located to the window and the sensor, with their exact count.
- Every other window is proven within 50 µs.
- The memory bound is checked before the run starts, not hoped for.

The flow back-pressures (BUSY) instead of dropping silently. The emergency-stop loop stays outside CHRONOGATE; nothing here can block it.

**Limit.** The exact reader of the validator handles up to 250,000 CSV rows per run, so this host scenario lasts 1 s. Longer runs go through the streaming verifier (`tools/stream_verify.py`).

## 3. Microgrid on loss of the utility grid

**Situation.** An autonomous microgrid controller at a hospital or a pumping station. When the utility grid fails, it balances solar, storage and critical loads within milliseconds. A balancing step is only valid if its inputs describe the same instant. CHRONOGATE does not balance anything. For each decision instant it tells the controller one of three things, with the reason:
- the inputs are provably consistent in time;
- they are provably not;
- it cannot be decided.

**Scenario** (`config/usecases/microgrid.conf`, 6 s).
- **Group 1, island balance.** The point-of-interconnection meter is the reference (10 Hz decision instants, the controller's clock). The members are the PV inverter (10 Hz, millisecond counter, 500 µs uncertainty), the battery BMS (50 Hz, microsecond counter) and the critical-load feeder meter (50 Hz). max_skew is 8 ms.
- **Group 2, grid sync.** The controller's grid-side voltage sensor (10 Hz) is the reference, and the utility-side PMU (50 Hz, GPS-disciplined) is the member. max_skew is 2 ms.
- **2.0 s: the utility grid fails.** The PMU goes silent for the rest of the run.
- **3.0–4.0 s: the PV inverter loses its time synchronisation.** Its PTP master was the grid-side gateway, and its clock falls 15 ms behind until it re-syncs.

**Expected and host result** (120 windows): 70 PASS, 10 FAIL, 40 INDETERMINATE.

| Group | Windows | Time | Verdict | Why (window card) |
|---|---|---|---|---|
| island balance | 1..30, 41..60 | 0–2.9 s, 4.0–5.9 s | PASS | e.g. skew 3 ms, U ≤ 8 ms |
| island balance | 31..40 | 3.0–3.9 s | FAIL | PV_INVERTER vs CRITICAL_LOAD: [L, U] = [15.5, 16.5] ms, L > 8 ms, the limit is exceeded whatever the true capture times are |
| grid sync | 1..20 | 0–1.9 s | PASS | U = 1 µs against 2 ms |
| grid sync | 21..60 | 2.0 s on | INDETERMINATE | missing GRID_PMU (timeout); one SOURCE_SILENT |

**What it shows.**
- After the grid is lost, the island-balance inputs stay provably consistent: battery, load and PV are still decided. The missing grid is reported, not guessed.
- The PV inverter's loss of time synchronisation is caught as a proven FAIL for exactly the decision instants it affects, with the source named. It returns to PASS once the inverter re-syncs.

**Two limits shown by building this scenario.**
- With the inverter's clock *ahead* of true time by 15 ms (larger than its 8 ms delivery latency), its stamps lie in the future on arrival. The monitor refuses them (FUTURE_TIMESTAMP), so the windows become INDETERMINATE, not FAIL. The scenario uses a clock that is *behind*. Both are correct answers; only the second can be proven wrong.
- A source belongs to one group only, so the grid-sync group needs its own reference sensor.

The emergency switching itself is out of scope. CHRONOGATE only observes.
