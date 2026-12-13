# ROS 2 / MCAP import (two topics)

`tools/mcap_import.py` reads two topics of a ROS 2 recording in MCAP format.

**Which messages are read.** Only CDR messages whose payload starts with `std_msgs/Header` are read; anything else is refused, never guessed.

**What is kept for every message** (in `import.json`, with the SHA-256 of the recording):
- the header stamp, which is the time the driver claims;
- the recorder's log time and the publish time;
- the topic;
- the declared clock source and uncertainty of that topic.

**What it writes for the monitor.** The importer writes a configuration and a scenario for `cg_host_sim`:
- capture time = header stamp;
- send time = log time;
- uncertainty = the declared per-topic value;
- sequence = log order, because ROS 2 headers have no sequence.

**Recorder losses.** Some losses are known only as totals (rosbag2 statistics, `--declared-loss TOPIC:N`). They stay aggregate losses of the topic and are never assigned to a frame.

## Comparison with header-only pairing

`compare` pairs the two topics by header stamps alone, as ROS `message_filters` ApproximateTime does: each message is used at most once, in order, and pairs must lie within a maximum interval. This is a simplified two-topic re-implementation, not the ROS code. Each pair is then put next to the CHRONOGATE window of the same reference message.

On the synthetic recording (test `mcap_import`), `/camera` runs at 30 Hz and its driver stamps up to 8 ms away from the real exposure; `/imu` runs at 200 Hz.

| Declared camera uncertainty | Header pairs within 3 ms | CHRONOGATE |
|---|---|---|
| 8 ms (true) | 297 | all INDETERMINATE (SKEW_UNCERTAIN): for example, \|Δ\| 1.95 ms by headers, but the true skew is only known to lie in [0, 10.05] ms against `max_skew` 5 ms |
| 1 ms (optimistic) | 297 | 283 PASS; 14 camera messages refused as FUTURE_TIMESTAMP, because their stamp lies after their own arrival |

Header proximity cannot tell these two situations apart. What is known about the clocks decides.

This is not yet a test on a real robot recording. The next step is a short recording of real sensors with known synchronisation; see the corpus in `docs/corpus.md` and research program 3.
