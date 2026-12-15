# CHRONOGATE demo guide

## Check the result in a browser

Download [demo.html](demo.html) as a raw file and open it locally. It contains the recorded timeline.
The two alarm annotations come from the [host twin analysis](avionics.md). The [source CSV](qnx_evidence/2026-12-14_catch_up/avionics/twin/windows.csv) contains timing verdicts only.

| Event time | Window | What to check |
|---|---:|---|
| 12.10 s | 243 | Delayed fuel flow. Latest readings trigger a false alarm. The gated twin skips this window. |
| 30.50 s | 611 | Exhaust gas temperature (EGT) is missing. No timing decision is possible. |
| 40.00 s | 801 | Efficiency starts falling and drops 4% over ten seconds. The measurements still pass the timing check. |
| 44.55 s | 892 | The gated twin flags degradation. The capture skew is 6 ms. This window closed 79.5 ms after its reference time. |

Each step is 50 ms. Event time is the difference between ref_ns and the first reference, in seconds.
The blue curve shows (closed_arrival_ns − ref_ns) / 1,000,000 in milliseconds. The strip shows the verdict.
The latest-value baseline reads at ECU arrival. The gated twin waits until window closure.
This comparison uses different decision times. Neither alarm time measures wall-clock response.

## One command for a reviewer

```sh
scripts/jury_demo.sh --doctor --mode host                  # or --mode qnx
scripts/jury_demo.sh --mode host --scenario clock_offset
scripts/jury_demo.sh --mode qnx  --scenario clock_offset    # QNX SDP and a QNX target over SSH
```

Each step is printed and logged; the last line is the report path. The [codelab](codelab-temporal-debugging.md) walks through the result, and [RELEASE_EVIDENCE.md](RELEASE_EVIDENCE.md) lists the recorded QNX runs of every scenario.

## Reproduce the experiment

The markers above illustrate the original detector. The current [detector](engine_logging.md)
checks calibration quality and limits the contribution of each observation. Compare verdict counts
and inspect the current first alarm and two-channel time separately.

On Linux or macOS with a C11 compiler, CMake and Python 3, run from the repository root.

```sh
scripts/avionics.sh
```

Open the report path printed last and select **Compare engine alarms**. Check for 1,040 PASS, 160 INDETERMINATE, and zero FAIL.
This command generates a fresh host run. To reproduce QNX execution, follow the [target instructions](../README.md#on-qnx-80-qemu-x86_64)
and [QEMU notes](qnx_qemu_run.md). The recorded run used QNX SDP 8.0.6, qcc, gcc_ntox86_64 and QNX 8.0 in QEMU TCG.
Closure times vary by machine. For a case with FAIL, run `scripts/reproduce.sh clock_offset` and inspect the window cards.

## Walkthrough • 2 min 59 s

| Time | Screen |
|---|---|
| 0:00–0:05 | Welcome the judges. |
| 0:05–0:25 | Introduce CHRONOGATE and distinguish capture time from arrival time. |
| 0:25–0:45 | Ask about false alarms, missing temperature readings and missed faults. |
| 0:45–1:45 | Compare the twins at windows 243, 611, 801 and 892. |
| 1:45–2:59 | Explain native IPC, timing bounds and the loss ledger. Show the recorded QNX log, batching results and the outstanding deadline issue. |

Use the timeline controls to step through individual windows. To go directly to a number, expand **How to read this run and verify the data**.
In a generated run report, choose **Review exceptions**. Filter by verdict and window number, then open **Show evidence**.
The report filters only change the view. Counts always describe the complete run.

## Before submitting

- Review the [official rules](https://qnx.devpost.com/rules) and [English submission text](DEVPOST.md). Select one category.
- Check that the submitted repository is public, the open-source license is detected, the demo is in the submitted revision and all required source and build instructions are accessible while signed out.
- Record the actual tool running. Use English or supply an English translation. Keep the video under three minutes and use only material you have permission to include.
- Upload the video publicly to YouTube, add its URL to Devpost and the README, then check playback while signed out.
- Suggested gallery images include the two alarm cards, a timing verdict report and the existing architecture diagram.
