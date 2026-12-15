# CHRONOGATE

**A sensor timing monitor for QNX 8.0.** CHRONOGATE checks whether sensors captured their readings close enough in time to combine them. You can trace each decision back to the original timestamps.

[Offline demo](docs/demo.html) · [Quick start](#quick-start) · [Architecture](docs/ARCHITECTURE.md) · [Test evidence](docs/RELEASE_EVIDENCE.md)

## Engine fault or late data?

In the [engine simulation](docs/avionics.md), fuel readings arrive **500 ms late**. Pairing them with current engine speed triggers a false alarm at 12.10 s. With CHRONOGATE, the same digital twin skips the stale readings and detects the simulated efficiency loss **4.55 s after it begins**.

[![Engine replay at 44.55 s showing the timing check and the digital twin's diagnosis](docs/images/engine-replay.jpg)](docs/demo.html)

Open [demo.html](docs/demo.html), click **Download raw file**, then open the file in your browser. It works offline. Select **EN** for English or **?** for a guided tour.

1. In **Replay**, press **1** to inspect the delay, then **4** to see the diagnosis.
2. Select **Pro** and open **How the decision was made** to see the timing bounds and original CSV row.
3. In **Benchmark**, toggle the age check to see how GPS clock drift changes individual decisions.

## How it works

The monitor receives timestamps through QNX native message passing. It groups readings into *windows*, accounts for clock uncertainty and issues one verdict per window.

| Verdict | What it means |
| --- | --- |
| `PASS` | The readings fit within the time limit even with clock uncertainty. |
| `FAIL` | The readings exceed the time limit even in the best case. |
| `INDETERMINATE` | The timing evidence is inconclusive. The monitor records why. |

Applications choose how to use the verdict. The monitor leaves sensor data and commands untouched. The QNX and host builds share a C11 core. Independent C and Python validators check the recorded decisions.

## Recorded results

These tests use synthetic inputs and QNX 8.0 in QEMU. The engine simulation and alarm analysis run on the host.

| Experiment | Result |
| --- | --- |
| [Clock drift and sensor timing](docs/age_check.md) | With the optional age check calibrated per sensor, **0 unsafe PASS verdicts** across 1,000 windows in 10 recordings. |
| [TwinLive engine replay](docs/qnx_evidence/2026-12-15_twinlive/README.md) | Of 401 windows, the monitor accepted 396 and skipped exactly the five missing an independent fuel reading. |
| [QNX command arbiter](docs/avionics.md) | The separate `/dev/cg_arbiter` service matched the reference model on **30,001 frames**. |

## Quick start

### Linux or macOS

With CMake, a C11 compiler and Python 3 installed, run this command from the repository root.

```sh
sh scripts/reproduce.sh clock_offset
```

The script builds the tools, verifies the results and prints the HTML report path. Open window **1:21** to see where the 25 ms GPS clock offset begins.

### On QNX 8.0 (QEMU x86_64)

Follow the [QNX setup guide](docs/qnx_qemu_run.md#reproduce) to build with QNX SDP 8.0 and start the image. Then [replay and verify the scenarios](docs/episodes.md) on QNX.

[Build and test](docs/BUILD_AND_RUN.md) · [Engine diagnostics](docs/engine_logging.md) · [ROS 2 / MCAP](docs/ros2_mcap.md) · [Documentation index](docs/README.md) · [MIT license](LICENSE)
