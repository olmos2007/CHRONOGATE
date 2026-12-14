# CHRONOGATE demo guide

## Check the result in a browser

Download [demo.html](demo.html) as a raw file and open it locally. It contains the recorded timeline.
The two alarm annotations come from the [host twin analysis](avionics.md). The [source CSV](qnx_evidence/2026-12-14_catch_up/avionics/twin/windows.csv) contains timing verdicts only.

| Event time | Window | What to check |
|---|---:|---|
| 12.10 s | 243 | Delayed fuel flow. Latest readings trigger a false alarm. The gated twin skips this window. |
| 30.50 s | 611 | Exhaust gas temperature (EGT) is missing. No timing decision is possible. |
| 40.00 s | 801 | Simulated efficiency drops 4%. The measurements still pass the timing check. |
| 44.55 s | 892 | The gated twin flags degradation. The capture skew is 6 ms. This window closed 79.5 ms after its reference time. |

Each step is 50 ms. Event time is the difference between ref_ns and the first reference, in seconds.
The blue curve shows (closed_arrival_ns − ref_ns) / 1,000,000 in milliseconds. The strip shows the verdict.
The latest-value baseline reads at ECU arrival. The gated twin waits until window closure.
This comparison uses different decision times. Neither alarm time measures wall-clock response.

## Reproduce the experiment

On Linux or macOS with a C11 compiler, CMake and Python 3, run from the repository root.

```sh
scripts/avionics.sh
```

Open the report path printed last and select **Compare engine alarms**. Check for 1,040 PASS, 160 INDETERMINATE, and zero FAIL.
This command generates a fresh host run. To reproduce QNX execution, follow the [target instructions](../README.md#on-qnx-80-qemu-x86_64)
and [QEMU notes](qnx_qemu_run.md). The recorded run used QNX SDP 8.0.6, qcc, gcc_ntox86_64 and QNX 8.0 in QEMU TCG.
Closure times vary by machine. For a case with FAIL, run `scripts/reproduce.sh clock_offset` and inspect the window cards.

## Suggested English video script • 2 min 35 s

| Time | Screen | Narration |
|---|---|---|
| 0:00–0:20 | Show window 243. Keep the false alarm and skipped window visible together. | This engine looks faulty at twelve seconds. We know it is healthy because we control the simulation. A fuel reading arrived half a second late. Can a developer catch that before trusting the alarm? |
| 0:20–0:55 | Show actual QNX 8.0 guest footage, the target terminal and a replay run. | Our replay process sends timestamp records to a QNX monitor through native message passing. The monitor checks which measurements could belong together, even with uncertain clocks. It records a decision for each window and leaves the original sensor stream alone. |
| 0:55–1:20 | Open the report, a missing window and a FAIL card from the clock-offset example. | Here we lack a required sample. That makes the answer indeterminate. Here the timestamps prove the skew is too large, so the answer is fail. We can inspect both decisions and check the run with two independent validators. |
| 1:20–1:55 | Show windows 611, 801 and 892. Label the recording and the host simulation. | The Python twin uses only passing windows. It skips 160 windows across two data gaps. At forty seconds we reduce simulated efficiency. The readings still align, so the twin can detect the change. Its first alarm comes 4.55 seconds later in event time. |
| 1:55–2:20 | Show the vibration row in TEST_REPORT.md. | We checked a much faster vibration stream too. The verdict counts matched, yet almost every frame arrived late in software emulation. Batching reduced message traffic. The delivery deadline remains an open hardware test. |
| 2:20–2:35 | Show the README and reproduction command. | Open the offline demo to inspect all twelve hundred windows, or regenerate the host report with one command. Every skipped window gives the developer a starting point for investigation. |

## Before submitting

- Review the [official rules](https://qnx.devpost.com/rules) and [English submission text](DEVPOST.md). Select one category.
- Check that the submitted repository is public, the open-source license is detected, the demo is in the submitted revision and all required source and build instructions are accessible while signed out.
- Record the actual tool running. Use English or supply an English translation. Keep the video under three minutes and use only material you have permission to include.
- Upload the video publicly to YouTube, add its URL to Devpost and the README, then check playback while signed out.
- Suggested gallery images include the two alarm cards, a timing verdict report and the existing architecture diagram.
