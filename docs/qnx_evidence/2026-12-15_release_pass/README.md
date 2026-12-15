# Release pass on QNX, 2026-12-15

QNX 8.0 x86_64 in QEMU 11.1 (software emulation, TCG, 2 vCPUs, 1 GiB), the same PC and image as the earlier passes.
Built with QNX SDP 8.0.6 (`qcc -Vgcc_ntox86_64`, GCC 12.2.0). The C sources of both revisions below are identical to
`main` at `42b784d`; they differ from it only in `scripts/jury_demo.sh`, documentation and the CI workflow. The guest
clock (`date_utc` in `unit/summary.txt`) is behind real time.

| Path | What |
|---|---|
| `build.log` | `make -C qnx clean all tests && make -C qnx/cg_arbiter clean all tests` from `931e79b`: 0 errors, 0 warnings |
| `unit/` | `scripts/run_unit_qnx.sh` on the target (`source_rev` in `summary.txt`): **22 of 22** pass; `test_arbiter.out`: **317 of 317** checks |
| `arbiter/` | `target_check.sh`: the resource manager (`rm.out`) and the line process (`host.out`) answer 30,001 frames identically; `check.txt`: `test_arbiter_formal.py check` against the reference model, **0 mismatches** |
| `target_pass.log` | the target's output of the unit and arbiter steps. Its first `test_arbiter` line fails one check because it was started outside the source root (it reads `config/avionics/arbiter.conf`); the rerun from the root, at the end of the log, passes 317 of 317 |
| `jury/` | the six scenarios with `scripts/jury_demo.sh --mode qnx` from `bfb3cb8` (build, copy, run with `scripts/run_qnx.sh`, copy back, receipt written and verified, report, expected verdicts). Per scenario: `<name>.jury.log` (every command and its output), `<name>/provenance.json` (revision, target `uname`, SHA-256 of the binaries), `receipt.json`, `junit.xml`, and the sealed `run/` with `report.html`. For `vibration` only the summaries, manifest and outputs of `run/` are kept (`events.csv` is 37,810 rows); its receipt therefore cannot be re-verified from this directory |
| `jury/console.txt` | the console output of the six commands |

Results (PASS / FAIL / INDETERMINATE; the host reference is the same for all six):

| Scenario | Run | Verdicts | `check_episode` |
|---|---|---|---|
| `normal` | COMPLETE | 100 / 0 / 0 | AS EXPECTED |
| `clock_offset` | COMPLETE | 80 / 20 / 0 | AS EXPECTED |
| `lost_candidate` | COMPLETE | 80 / 0 / 17 | AS EXPECTED |
| `distributed_nodes` | COMPLETE | 119 / 0 / 41 | AS EXPECTED |
| `microgrid` | COMPLETE | 70 / 10 / 40 | AS EXPECTED |
| `vibration` | COMPLETE | 47 / 0 / 3 | DIFFERS: `AGE_EXCEEDED` 17,188 (host 128) |

`vibration` differs as in every QEMU pass: the emulator cannot deliver 37,810 frames per second in time, so many
frames arrive older than their 5 ms `max_age` (17,188 in this run, 37,810 in an earlier run the same day; the count
follows the emulator's speed). Its window verdicts are those of the host; `jury_demo.sh` reports the
difference and exits 1. `distributed_nodes` was AS EXPECTED here; in earlier passes its `WINDOW_ABORTED` count was
6 instead of 5 when a node's restart arrived while one more window was open.

Local paths in the logs are replaced by `<checkout>`, `<sdp>`, `<results>` and `<home>`. The files are stored byte
for byte (`.gitattributes`: `* -text`), so the receipts verify after checkout:

```sh
for s in normal clock_offset lost_candidate distributed_nodes microgrid; do
  python3 tools/run_receipt.py docs/qnx_evidence/2026-12-15_release_pass/jury/$s/run --mode qnx \
      --verify docs/qnx_evidence/2026-12-15_release_pass/jury/$s/receipt.json
done
```
