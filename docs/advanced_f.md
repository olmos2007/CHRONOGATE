# Stage F: calibration, source generations, signed receipts

Three pieces that sit beside the core. None of them changes the wire protocol, the schema /3 artefacts or the verdicts of existing runs.

## F1. Clock calibration with a guaranteed interval (`core/cg_calib.c`, `include/cg_calib.h`)

A source stamps captures with its own counter. The monitor knows the raw stamp, its own arrival time and two declared bounds: one-way latency `[lat_min, lat_max]` and drift `|rate/nominal − 1| ≤ max_drift_ppm`. With the linear model `capture = (1 + e)·x + b`, every sample cuts the feasible set of `(e, b)` by two half-planes. The set is a convex polygon kept by clipping, so the mapped time of any raw stamp is an interval `[lo, hi]` that contains the true capture time whenever the declared bounds hold.

The polygon is capped at `CG_CALIB_MAX_VERTICES` (24) and only ever simplified outward, so the interval can widen but never cut off the truth. Each constraint carries a 1 ns outward slack against rounding.

| Status | Meaning |
|---|---|
| UNCALIBRATED | fewer than two samples, or the half-width is above target |
| TRACKING | recent sample, half-width at or below target |
| HOLDOVER | no sample for `holdover_ns`; the interval widens with the drift bound |
| INVALID | samples contradict the declared bounds (empty polygon: a clock step, a wrong latency bound, a counter going backwards) or the holdover is too long; sticky until reset |

Measured (test `calib`, `docs/evidence/host_2026-12-13/f_tests.log`):
- Soundness: the truth is inside the interval in 300 random traces.
- Tightness: equal to an exact rational LP within 4 ns.
- Benefit: with a latency spread of 1,000,000 ns, the median half-width is 661,451 ns after 2 samples, 177,383 after 10 and 42,091 after 100.
- Size: 3000 samples need 6 vertices.
- Simplification: a 4-vertex build simplified 99 of 100 traces, stayed sound, and widened the interval by a median of 2 ns.

**Scope:** this is a tested core module. It is not yet wired into the monitor's clock mapping path or the window rule; doing that changes the artefacts and is left for a later schema.

## F2. Source generation adapter (`core/cg_generation.c`, `include/cg_generation.h`)

The core's generation contract needs `source_boot_id` to be a monotonic number. Real sources often announce an opaque 128-bit boot UUID instead. The adapter, on the producer side, maps UUIDs to generations:

| Result | Meaning |
|---|---|
| FIRST | first UUID, generation 1 |
| SAME | current UUID |
| NEW | unseen UUID, next generation (restart) |
| NEW_UNVERIFIED | unseen UUID after the 16-entry history overflowed; counted, since an evicted old generation cannot be told from a new one |
| STALE | UUID of an earlier generation; its old number is returned, so the core refuses the frame as STALE_EPOCH |
| INVALID | nil UUID |

Test `generation`: 45 checks, including through `cg_seq_tracker_update`.

## F3. Signed receipts (`tools/receipt_sign.py`)

Signing stays outside the core and the validators: neither ever needs a key. `keygen` makes an Ed25519 pair (private key mode 0600); `sign` writes a detached `chronogate.receipt_signature/1` over the receipt's canonical JSON; `verify` checks it against a trusted key list and, with `--run`, also re-validates the run to the same receipt.

| Status | Exit |
|---|---|
| SIGNED_VALID | 0 |
| UNSIGNED, KEY_UNTRUSTED, ALG_UNSUPPORTED | 3 |
| SIGNED_INVALID, RECEIPT_MISMATCH | 2 |

ML-DSA-65 is accepted when the `oqs` backend is installed; otherwise it reports ALG_UNSUPPORTED rather than passing. Test `receipt_sign`: 17 checks; it is skipped (exit 77) without the `cryptography` package.

## QNX build

`qnx/Makefile` now builds every core source (`cg_client_fsm.c`, `cg_calib.c`, `cg_generation.c` included) and the tests `lifecycle`, `client_fsm`, `generation` and `split_fuzz`. The new sources pass the QNX stub syntax check; a real SDP build is still pending.
