# Process fault campaign on QNX (CG-101, first part)

What happens to a supervised CHRONOGATE run when its producer or its monitor dies or freezes in the middle of a run, on a real QNX 8.0 target? A run with a fault must never come out as a clean run, every process must be gone afterwards, and nothing may hang without a bound.

## How it is run

On the target, from the deploy directory:

```sh
sh tests/qnx/fault_campaign.sh 10          # REPEATS; CASES default: none replay_kill replay_stop monitor_kill monitor_stop
```

Each run is `scripts/run_qnx.sh` on `config/episodes/normal.conf` (10 s of data). After 4 s one process of the run is found by name with `pidin` and signalled by its PID:

| Case | Fault | Target gate |
|---|---|---|
| `none` | no fault: the control, which must be COMPLETE | |
| `replay_kill` | SIGKILL `cg_replay` | T28 |
| `replay_stop` | SIGSTOP `cg_replay` | |
| `monitor_kill` | SIGKILL `cg_monitor` | |
| `monitor_stop` | SIGSTOP `cg_monitor` while the client talks to it | T26 (and T25 when the client was SEND-blocked) |

The campaign records what happened (`campaign.csv`: injection, supervisor exit, elapsed time, processes left alive) and does not judge. On the host, `tests/qnx/fault_oracle.py RUNS --min-repeats 10` judges from the artefacts alone, without the monitor's or the supervisor's logic:

- every run: the supervisor ended by itself, no `cg_*` process was left alive, `run_status.txt` exists, COMPLETE only with all three exit codes 0 and a manifest;
- the control is COMPLETE;
- a faulted run is never COMPLETE; a fault that could not be injected is INVALID_TEST, never a pass;
- producer faults (T28): the monitor logged `CLIENT_DISCONNECTED`, and no window closed after that instant is PASS.

`tests/tools/test_fault_oracle.py` (in CI) feeds the oracle ten kinds of clean-looking faulted campaigns and checks that it rejects each.

## Result (2026-12-15, QNX 8.0 x86_64 in QEMU, software emulation)

50 runs, 10 per case. Evidence: [`qnx_evidence/2026-12-15_fault_campaign/`](qnx_evidence/2026-12-15_fault_campaign/).

| Case | Runs | Oracle PASS | Run status | Longest run |
|---|---|---|---|---|
| `none` | 10 | 10 | COMPLETE 10 | 17 s |
| `replay_kill` | 10 | 10 | INCOMPLETE 10 | 10 s |
| `replay_stop` | 10 | 10 | TIMEOUT 10 | 35 s |
| `monitor_kill` | 10 | 10 | INCOMPLETE 10 | 7 s |
| `monitor_stop` | 10 | 10 | TIMEOUT 10 | 46 s |

No faulted run was COMPLETE, no process was left alive, and every run ended inside the supervisor's limits.

What was observed, beyond the verdicts:

- **T26 confirmed: a client REPLY-blocked on a frozen server cannot be killed.** In 9 of the 10 `monitor_stop` runs `cg_replay` was REPLY-blocked on the stopped monitor. The monitor's channel handles unblock requests (`_NTO_CHF_UNBLOCK`, so that it can answer `_PULSE_CODE_UNBLOCK`), and then the kernel delivers even SIGKILL to the client only after the server replies or goes away. In a first trial (before this change) `run_qnx.sh` gave up on `cg_replay` and reported ERROR ("did not stop after SIGKILL"). The supervisor now retries the client after it has stopped the monitor; in all nine runs the client then ended at once, and the run is TIMEOUT with the note "ended only after cg_monitor was stopped (blocked on the monitor)".
- **T25 seen once.** In `monitor_stop_1` the client was SEND-blocked when the monitor froze. Its own IPC timeout fired, it ended with outcome `UNKNOWN_OUTCOME` (the request is never resent, M6) and reported INCOMPLETE (556 of 1,601 frames).
- **T28, partly.** After `replay_kill` and `replay_stop` the monitor logged `CLIENT_DISCONNECTED` in every run, kept running until the supervisor stopped it, and no window closed after the disconnect is PASS. No window happened to be open at the instant of the disconnect in these runs, so the close reason DISCONNECT itself was not observed.

## What this does not cover

- The 30 repetitions per case the roadmap asks for (10 here), and a statistical claim of any kind.
- Faults of the timer, the disk (full, slow, EIO: see CG-104 for a blocked log writer), the shared-memory ring, the clock (drift, reboot, reorder), and priority contention.
- T25 on purpose (monitor stopped before the client starts), T42 (signals to the supervisor in each phase), restart of a producer with a new generation in a new run.
- Hardware: emulated timing is not real-time timing; the time limits here are the supervisor's, not measured deadlines.
