| Run | Status (elapsed) | Messages | Frames | Frames per message | Round trip p50 / p99 | Core time per frame | Log drain total | `AGE_EXCEEDED` | Frame age p50 / max | PASS / FAIL / INDET |
|---|---|---|---|---|---|---|---|---|---|---|
| vibration, fprintf rows (2026-12-14_catch_up) | COMPLETE (12 s) | 1,186 | 37,810 | 31.9 | 2.41 / 10.70 ms | 7.7 us | 3.02 s | 37,809 | 1.32 / 2.51 s | 47 / 0 / 3 |
| vibration, appender rows | COMPLETE (28 s) | 1,186 | 37,810 | 31.9 | 1.46 / 14.44 ms | 23.4 us | 1.16 s | 37,810 | 0.81 / 1.74 s | 47 / 0 / 3 |
| lost_candidate, fprintf rows | COMPLETE (20 s) | 4,958 | 11,451 | 2.3 | 0.59 / 5.09 ms | 75.4 us | 2.51 s | 2,518 | 0.23 / 0.91 s | 80 / 0 / 17 |
| lost_candidate, appender rows | COMPLETE (20 s) | 3,235 | 11,532 | 3.6 | 0.73 / 3.81 ms | 73.0 us | 0.48 s | 2,580 | 0.25 / 1.01 s | 80 / 0 / 17 |
| normal, fprintf rows | COMPLETE (12 s) | 1,517 | 1,601 | 1.1 | 0.49 / 1.67 ms | 76.5 us | 0.40 s | 0 | - | 100 / 0 / 0 |
| normal, appender rows | COMPLETE (15 s) | 1,124 | 1,601 | 1.4 | 0.72 / 5.06 ms | 112.1 us | 0.17 s | 81 | 0.03 / 0.12 s | 100 / 0 / 0 |
| microgrid, fprintf rows | COMPLETE (10 s) | 726 | 880 | 1.2 | 0.71 / 4.12 ms | 123.0 us | 0.35 s | 0 | - | 70 / 10 / 40 |
| microgrid, appender rows | COMPLETE (10 s) | 630 | 880 | 1.4 | 0.78 / 3.84 ms | 125.8 us | 0.13 s | 9 | 0.03 / 0.04 s | 70 / 10 / 40 |
