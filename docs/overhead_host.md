# Observation overhead (host)

How much does the monitor's own recording cost, and where does it start losing records? `ci/overhead.c` feeds the core a fixed stream with recording either off (events only counted) or on (as `cg_monitor` does it). The test conditions:
- **Stream.** Three sources at 10 Hz in one group, 1 % gaps; about 8 records per batch.
- **Recording on.** Every event and window is copied into the log ring inside the measured path. The ring is drained, meaning formatted and written, outside the measured path every 1, 256, 2048 or 4096 batches.
- **Load.** Each setting runs with no background load and with one busy-loop process per CPU.

`scripts/overhead.sh` runs the matrix. Each row below is one run of 200,000 measured batches after 10,000 warm-up batches.

**Platform:** Linux x86_64 in a cloud container, Release build, 13.12.2026. These are not QNX numbers. QEMU and boards must be measured with the same binary and kept apart; the `PLATFORM` label goes into every row.

What the table shows:

| Question | Answer on this host |
|---|---|
| Measured-path cost of recording | p50 unchanged within noise (≈0.4–0.8 µs); p99 ≈0.7–1.0 µs → ≈1.1–2.2 µs (the ring copy) |
| Cost of draining | outside the measured path: ≈6 µs per batch when drained every batch; ≈1.3–1.9 ms per 256 batches |
| Where records are lost | the event ring holds 16,384 records. Draining every 2048 batches loses nothing; every 4096 batches drops 628,774 of 1,682,096 records (37 %), each counted in `log_events_dropped` |
| Peak memory | ≈4.9 MB with recording off, ≈7.7–9.5 MB with it on |
| Background load | p99 unchanged; the maximum grows to 4–8 ms (preemption on a non-real-time kernel). A QNX priority setup has to show its own figure. |

`cg_monitor` drains after every `MsgReply` and on every timer tick, so in normal operation it stays at the "drain every 1" setting. The drop boundary matters when the drain thread is starved.

| platform | load | recording | drain every | p50 ns | p99 ns | p99.9 ns | max ns | drain p50 ns | drain max ns | records | dropped | peak RSS KiB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | counted | - | 626 | 1031 | 11140 | 69980 | 0 | 0 | 1682096 | 0 | 4992 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | counted | - | 681 | 907 | 14469 | 350777 | 0 | 0 | 1682096 | 0 | 4988 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | counted | - | 369 | 695 | 4875 | 773401 | 0 | 0 | 1682096 | 0 | 4992 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 1 | 767 | 2107 | 18879 | 607343 | 6223 | 2441100 | 1682096 | 0 | 9540 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 1 | 699 | 2076 | 13276 | 236714 | 6188 | 3124500 | 1682096 | 0 | 9544 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 1 | 643 | 1986 | 14839 | 299749 | 5090 | 4150013 | 1682096 | 0 | 9540 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 256 | 723 | 1623 | 19591 | 187805 | 1934444 | 24717592 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 256 | 485 | 1285 | 11784 | 1615609 | 1346959 | 3549768 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 256 | 680 | 1590 | 11223 | 138099 | 1688665 | 2456366 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 2048 | 470 | 1112 | 8998 | 436567 | 11027036 | 15512466 | 1682096 | 0 | 7804 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 2048 | 603 | 1207 | 14663 | 262809 | 13225633 | 20825469 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 2048 | 450 | 900 | 6232 | 1576803 | 10464736 | 14760279 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 4096 | 596 | 1314 | 12736 | 412333 | 16221873 | 20274711 | 1053322 | 628774 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 4096 | 630 | 1244 | 14527 | 1290457 | 16719649 | 20516200 | 1053322 | 628774 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 0 busy | recorded | 4096 | 448 | 947 | 6409 | 45185 | 12953810 | 19878462 | 1053322 | 628774 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | counted | - | 433 | 842 | 11625 | 6283192 | 0 | 0 | 1682096 | 0 | 4992 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | counted | - | 398 | 819 | 5300 | 304151 | 0 | 0 | 1682096 | 0 | 4992 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | counted | - | 432 | 829 | 9809 | 8022714 | 0 | 0 | 1682096 | 0 | 4864 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 1 | 696 | 2245 | 17097 | 4207874 | 5672 | 18457665 | 1682096 | 0 | 9544 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 1 | 753 | 1822 | 19356 | 4044583 | 6472 | 4076649 | 1682096 | 0 | 9540 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 1 | 767 | 2096 | 15065 | 4044811 | 6088 | 8048769 | 1682096 | 0 | 9544 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 256 | 672 | 1827 | 13211 | 4057195 | 1834251 | 7630227 | 1682096 | 0 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 256 | 652 | 2029 | 13765 | 8030639 | 1651985 | 9317772 | 1682096 | 0 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 256 | 478 | 1689 | 12714 | 4039734 | 1335825 | 6719695 | 1682096 | 0 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 2048 | 695 | 1721 | 16742 | 4055984 | 15486582 | 33507716 | 1682096 | 0 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 2048 | 662 | 1501 | 16153 | 4112861 | 14816922 | 33477757 | 1682096 | 0 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 2048 | 455 | 1081 | 7928 | 5778462 | 10916301 | 30711274 | 1682096 | 0 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 4096 | 669 | 1276 | 10978 | 4046937 | 19514783 | 44382654 | 1053322 | 628774 | 7808 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 4096 | 686 | 1409 | 12581 | 4065967 | 19279964 | 41248135 | 1053322 | 628774 | 7680 |
| Linux x86_64 (cloud container, 4 CPUs) | 4 busy | recorded | 4096 | 627 | 1125 | 10006 | 4050015 | 17298151 | 39560945 | 1053322 | 628774 | 7680 |
