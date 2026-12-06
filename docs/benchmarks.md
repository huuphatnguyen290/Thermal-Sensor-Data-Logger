# Benchmarks

Every number on this page was measured; the raw results are in `benchmarks/results/`. Each result is labelled by kind:

| Kind | Meaning |
|---|---|
| **host measurement** | Real code on real hardware (the benchmark PC), synthetic input |
| **accelerated simulation** | The real device and backend code with a simulated sensor, on a compressed timeline |
| **physical hardware** | Measured on an ESP32 logger. **No physical-hardware results exist yet.** |

**Benchmark host:**
- AMD Ryzen 7 7800X3D (8 cores, 16 threads), 15 GiB visible to the container.
- Windows 11 running Docker Desktop (WSL2 kernel 6.18).
- The `thermolog-dev` container: Ubuntu 24.04, GCC 13.3, `RelWithDebInfo`.
- Databases and journals live on the container's own file system (`/tmp`), not on the bind-mounted repository.

## SQLite ingestion (host measurement)

```bash
./scripts/run-ingest-bench.sh     # writes benchmarks/results/ingestion_sqlite.json
```

The benchmark drives the real `IngestionPipeline` in process: batch decode, SQLite transaction, then ack. MQTT is not involved.

- **Workload:** 4 devices × 18,000 frames, 50 frames per batch, 16 channels per frame. That is 72,000 frames and 1,152,000 measurements per configuration.
- **Throughput:** all batches are queued, then drained.
- **Ack latency:** measured separately with one batch in flight. It is the time from submit to the ack callback, over 200 samples.

| `synchronous` | Batches per tx | Frames/s | Measurements/s | Ack p50 | Ack p99 |
|---|---|---|---|---|---|
| FULL | 1 | 30,368 | 485,885 | 2.20 ms | 3.38 ms |
| FULL | 4 | 35,778 | 572,449 | 3.23 ms | 9.57 ms |
| FULL | 16 | 38,624 | 617,979 | 3.28 ms | 6.07 ms |
| FULL | 64 | 43,327 | 693,237 | 3.11 ms | 8.46 ms |
| NORMAL | 1 | 42,064 | 673,031 | 0.82 ms | 1.20 ms |
| NORMAL | 4 | 45,216 | 723,449 | 0.90 ms | 1.29 ms |
| NORMAL | 16 | 55,750 | 891,992 | 0.91 ms | 1.13 ms |
| NORMAL | 64 | 54,018 | 864,280 | 0.96 ms | 1.64 ms |

How to read this:
- One device at 10 Hz produces 10 frames/s. Even the slowest durable configuration is about 3,000 times that.
- `synchronous=FULL` (the default) syncs the WAL on every commit, and that sync dominates single-batch latency.
- Grouping several batches into one transaction raises throughput, at the cost of a longer worst-case transaction: 349 ms at 64 batches.
- `NORMAL` can lose the last transactions on power loss. Because the device re-sends anything not acknowledged, that would cost only a re-send. ThermoLog still defaults to `FULL`, so an ack always means the data is on disk.

## Outage replay ladder (accelerated simulation)

```bash
./scripts/run-endurance-bench.sh ladder   # writes benchmarks/results/replay_ladder.json
```

The harness (`benchmarks/endurance/outage_harness.py`) runs Mosquitto, `thermolog-ingest` and one `thermolog-virtual-device` together:
- **Timeline:** the device runs at **60× real time**, so acquisition produces 600 frames per wall-clock second.
- **Outages:** the device's own fault schedule takes the network down for 30 s, 1, 5, 15, 30 and 60 minutes of device time. Each outage is followed by 30 minutes of normal operation.
- **Uplink:** batches of 50 frames, at most 50 batches/s, 4 batches in flight.
- **Sampling:** device health is sampled every 0.25 s (wall clock).

Backlog is "cleared" when the unacknowledged count first drops to the steady state seen before the first outage (106 frames).

| Outage (device time) | Peak backlog (frames) | Reconnected after (wall) | Cleared after (wall) | Replay rate (frames/s) |
|---|---|---|---|---|
| 30 s | 1,220 | 1.26 s | 2.01 s | 1,206 |
| 1 min | 1,236 | 1.26 s | 2.01 s | 1,214 |
| 5 min | 3,646 | 1.26 s | 3.78 s | 1,565 |
| 15 min | 9,534 | 1.26 s | 7.81 s | 1,820 |
| 30 min | 18,588 | 1.26 s | 13.85 s | 1,942 |
| 60 min | 36,582 | 1.26 s | 26.68 s | 1,971 |

**Reconciliation:** 192,900 frames acquired and 192,900 stored. Sequences 0–192,899 are all present, with 3,086,400 measurements. There were no gap records, CRC conflicts, ack timeouts or republished records.

How to read this:
- **Wall-clock quantities are real.** Reconnect, clearance and replay rate are measured on the wall clock, so they reflect the real broker, backend and replay logic. Only the acquisition timeline is compressed.
- **Short outages are dominated by reconnect backoff.** The initial backoff is 1 s, during which 600 frames per second keep accumulating. The peak backlog for the 30 s and 1 min outages therefore exceeds the outage itself.
- **The replay rate includes live acquisition.** It is (peak backlog + frames acquired during clearance) ÷ clearance time. For long outages it approaches the configured publish limit of 2,500 frames/s, so the limit is the bottleneck, not SQLite.
- **Implication for a real device at 10 Hz:** at that rate, a 60-minute outage is 36,000 frames. At the rate measured here it would replay in about 18 s, provided the link sustains the 2,500 frames/s limit. That was not measured over Wi-Fi.

## 24-hour endurance (accelerated simulation)

```bash
./scripts/run-endurance-bench.sh endurance   # writes benchmarks/results/endurance_24h.json
```

The setup is the same harness: 24 hours of device time at 60× (24 minutes of wall time), with health sampled every 1 s. The interruptions were:

| Interruption | Device time | How |
|---|---|---|
| Network 30 s, 5 min, 30 min | 1 h, 3 h, 6 h | Device drops its MQTT connection |
| Ten 5 s network outages, 2 min apart | 9 h | Device drops its MQTT connection |
| Broker down 15 min | 12 h | `SIGKILL` to Mosquitto, restarted after 15 s wall |
| Backend down 1 h | 16 h | `SIGKILL` to `thermolog-ingest`, restarted after 60 s wall |

**Reconciliation:**
- **Frames:** 864,000 acquired and 864,000 stored, so every sequence from 0 to 863,999 is present exactly once with 13,824,000 measurements. There were no gap records and no CRC conflicts.
- **Re-sends:** the device re-sent 639 records after 3 ack timeouts. All arrived as duplicates and were dropped by the primary key.
- **Processes:** no unexpected process exits, and no error lines in the ingest log.

| Interruption | Peak backlog | Reconnected after (wall) | Cleared after (wall) | Replay rate |
|---|---|---|---|---|
| Network 30 s | 1,215 | 2.0 s | 2.0 s | 1,207 frames/s |
| Network 5 min | 3,633 | 2.0 s | 5.0 s | 1,325 frames/s |
| Network 30 min | 18,668 | 2.0 s | 15.0 s | 1,842 frames/s |
| Broker 15 min | 14,692 | 9.3 s | 20.3 s | 1,322 frames/s |
| Backend 1 h | 35,984 | (stayed connected) | 24.9 s | 2,046 frames/s |

How to read this:
- **Sampling resolution.** Times are measured from the end of the interruption at 1 s sampling resolution.
- **Brief outages.** A 5 s outage lasts 83 ms of wall time at 60×, well below the sampling interval, so per-outage figures for the ten brief outages are not meaningful. Their effect shows only in the reconciliation above, which was lossless. Their per-event entries in the raw JSON should be ignored.
- **Broker outage.** The device's backoff had grown while the broker was down. It therefore reconnected 9.3 s after the broker returned, not immediately.
- **Backend outage.** The device stayed connected to the broker while the backend was down. The broker queued its batches for the ingest service's persistent session. Unacknowledged batches timed out, and the device re-sent them; that is the source of the duplicates. The longest acknowledgment wait in the run was 25.1 s, during this outage.

## Fault detection (accelerated simulation)

```bash
./scripts/run-fault-tests.sh --seed-set holdout
```

20 seeded runs per set across 10 scenarios. Details, and why there are three seed sets, are in [fault-detection.md](fault-detection.md).

| Seed set | Runs passed | Precision | Recall | Mean / worst detection latency |
|---|---|---|---|---|
| calibration | 20/20 | 1.000 | 1.000 | 1.39 s / 4.1 s |
| acceptance (before the contaminated-reference fix) | 18/20 | 0.875 | 1.000 | 1.03 s / 2.1 s |
| holdout (after the fix) | 20/20 | 1.000 | 1.000 | 1.31 s / 3.6 s |

## Not yet measured

These need the physical logger and an independent reference, so no numbers are given for them:

- **Timestamp accuracy.** UTC error against a GNSS PPS reference, and the inter-channel sampling skew.
- **Acquisition jitter on the ESP32 under Wi-Fi load.** The firmware reports maximum and mean wake latency in its health message, ready for this measurement.
- **Thermocouple accuracy and noise against a calibrated reference.**
- **Journal write endurance and replay over a real Wi-Fi link.**
