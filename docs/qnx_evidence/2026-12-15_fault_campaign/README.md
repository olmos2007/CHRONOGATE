# Fault campaign on QNX, 2026-12-15

QNX 8.0 x86_64 in QEMU 11.1 (TCG, 2 vCPUs, 1 GiB), SDP 8.0.6. Binaries built from `68149533` (C sources identical
to `main` at `76d05e2`); `scripts/run_qnx.sh` and `tests/qnx/fault_campaign.sh` as committed with this directory.
The guest clock is behind real time. Described in [docs/fault_campaign.md](../../fault_campaign.md).

| Path | What |
|---|---|
| `campaign_console.txt` | the target's console: one line per run (injection, supervisor exit, status, time, leftovers) |
| `campaign.csv` | the campaign's record, read by the oracle |
| `oracle.txt`, `oracle.json` | `tests/qnx/fault_oracle.py . --min-repeats 10`: **50 runs, 50 PASS, 0 FAIL, 0 INVALID_TEST** |
| `<case>_<n>/` | per run: `run_status.txt`, summaries, `monitor.out`, `replay.out`, `runcheck.out`, `manifest.json`; for `replay_*` also `events.csv` and `windows.csv` (the T28 check) |
| `<case>_<n>.supervisor.out` | the output of `run_qnx.sh` |

Re-judge from this directory: `python3 tests/qnx/fault_oracle.py docs/qnx_evidence/2026-12-15_fault_campaign --min-repeats 10`.
