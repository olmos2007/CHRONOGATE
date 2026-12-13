# Use cases

Each use case is a ready-to-run scenario. It has a configuration in `config/usecases/`, a one-command run, expected results recorded in advance in `config/episodes/expected.json`, an HTML report, and the CTest `usecases`.

```
scripts/reproduce.sh distributed_nodes [OUT_DIR]     # one use case
scripts/reproduce.sh usecases [OUT_DIR]              # all of them
```

The last line printed is the path of the report. The run exits 0 only if the run verifies and every expected result holds.

CHRONOGATE only observes and checks time. It controls nothing. In every use case it tells the system it observes whether a set of measurements is temporally consistent (PASS), provably not (FAIL), or cannot be decided from the evidence (INDETERMINATE, with the reason). What the system does with that answer is outside CHRONOGATE.

All runs here are on the host in virtual time (`cg_host_sim`, the same core as the QNX monitor). They say nothing about timing on a QNX target. `scripts/run_episodes_qnx.sh` includes the use cases for the target run, which has not been executed yet.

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
