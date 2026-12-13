# Demonstration episodes and the one-command reproduction

Three short episodes show the three verdicts of a window. The expected results are written down in `config/episodes/expected.json` before any target run.

| Episode | What is changed | Expected |
|---|---|---|
| `normal` | nothing | every window PASS |
| `clock_offset` | GPS (the reference) stamps frames 20–39 25 ms late, a clock error the configuration does not know | windows 1:21–1:40 FAIL (L > max_skew, proven); 1:20 and 1:41 PASS |
| `lost_candidate` | 1 kHz IMU against a 256-slot buffer; GPS frames 30–49 held 400 ms in transport | windows whose IMU candidate may have been lost: INDETERMINATE with flag LOSS (1:31, 1:40); 1:30 and 1:60 PASS |

## On a host, from a clean checkout

```sh
scripts/reproduce.sh clock_offset        # or normal, lost_candidate, all, or a path to a config
```

The script does the following:
1. Builds `cg_host_sim` and `cg_runcheck` (Release) into `build-repro/`.
2. Runs the scenario and seals it.
3. Publishes the receipt outside the run directory.
4. Records provenance: git revision, whether the tree is clean, compiler, time.
5. Writes `report.html` (self-contained) and `junit.xml`.
6. Checks the expected verdicts.

The last line printed is the report path. Results are never overwritten. Needs cmake, a C11 compiler and python3 (standard library only). CTest `episodes` runs all three and checks the tools around them.

## On QNX (QEMU or a board)

First executed on 2026-12-13 on QNX 8.0 x86_64 in QEMU (software emulation): all six runs are COMPLETE with exactly the host's window counts and the expected verdicts; five are AS EXPECTED, and `vibration` differs only in its `AGE_EXCEEDED` count because the emulator cannot deliver its frames in real time (`docs/qnx_qemu_run.md`). The procedure:

```sh
make -C qnx all tests                    # SDP 8.0 environment sourced
# copy qnx/build/<variant>/, config/ and scripts/ to the target, then on the target:
scripts/run_episodes_qnx.sh
# copy $RUNS back to the host and, per episode:
python3 tools/run_receipt.py RUNS/<e> --mode qnx --write RUNS/<e>.receipt.json
python3 tools/check_episode.py RUNS/<e> --mode qnx --episode <e>
python3 tools/run_report.py RUNS/<e> --mode qnx -o RUNS/<e>.report.html --receipt RUNS/<e>.receipt.json
```

On QNX the selected windows must have exactly the expected verdicts. The total counts are compared with the host numbers but are not required, because real arrival times can move a window across a timeout.

## Window card

`tools/window_card.py RUN --mode host --window 1:21` explains one decision. Every number on the card is read from the verified run:
- the reference and each selected sample: source, generation, sequence, capture time and uncertainty;
- the interval in which each sample's true capture time lies;
- the group's `max_skew` and tolerances;
- the nominal skew, the proven lower bound L and the exact upper bound U, each with the pair of samples that attains it;
- the evidence flags, and the members that were not selected and why;
- the decision rule.

The selected samples come from the `WINDOW_MEMBER` events added in V3.3. Both validators re-measure the window's skew and bounds from those events, so the card shows numbers that the run itself proves.
