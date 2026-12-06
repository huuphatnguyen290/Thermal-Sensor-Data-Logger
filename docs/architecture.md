# Architecture

```text
 device (ESP32-S3 firmware or thermolog-virtual-device)
 ┌───────────────────────────────────────────────────────────────┐
 │ acquisition ─▶ SPSC ring ─▶ storage ─▶ journal ─▶ uplink ──────┼──▶ MQTT broker
 │ (100 ms deadlines)  (64)    (fsync)    (SD/flash)  (replay)    │     (Mosquitto)
 │        ▲                                   ▲          ▲  │     │        │  ▲
 │   sensor driver                     checkpoint ◀── cumulative ack ◀──────┘  │
 └───────────────────────────────────────────────────────────────┘           │
                                                          samples, status,     │ ack, faults
                                                          health               │
                                                                ▼              │
                                     thermolog-ingest: decode ─▶ SQLite tx ─▶ ack
                                                                │
                                                     fault engine (neighbour drift)
                                                                │
                                     thermolog-api (read-only HTTP) ◀── SQLite (WAL)
```

## Principles

- **One data path for the firmware and the simulator.** `DevicePipeline` (`shared/`) chains scheduling, assembly, validation, the hand-off ring, the journal and replay. The ESP32 firmware and `thermolog-virtual-device` differ only in the sensor driver, the file system and the MQTT client. The host tests exercise the same code that runs on the device.
- **A frame is published only after it is durable.** The storage task appends to the journal and calls fsync. The replay reader sees only flushed records.
- **Delivery is at-least-once, and storage is idempotent.** Frame identity is `(device_id, boot_id, sequence)`. Duplicates are dropped by primary key, and the backend acknowledges only after commit.
- **Loss is explicit.** A sequence number is the index of a scheduled slot. A slot that is skipped, overflows the queue or is refused by full storage becomes a *gap record* rather than a renumbered sequence. A hole is never silent.
- **Acquisition never waits.** It does not block on storage or the network. Back-pressure ends as a counted gap, never as a stalled sampling loop.

## Device

| Stage | Class | Notes |
|---|---|---|
| Scheduling | `DeadlineScheduler` | Absolute 100 ms deadlines on the monotonic clock; overruns become `AcquisitionMissed` gaps |
| Sensor driver | `ISensorDriver` | ADS131M08 (firmware) or a simulated thermal scene; returns raw readings, flags and conversion counters |
| Assembly | `FrameAssembler`, `SensorValidator`, calibration | Type K conversion with cold-junction compensation, per-channel offset/gain, validity status |
| Time | `ClockSyncModel` | Monotonic time maps to UTC from SNTP observations. Each frame records clock status and uncertainty; holdover is flagged once synchronisation is stale |
| Hand-off | `SpscRing` (64 frames) | Lock-free; a full ring becomes a `QueueOverflow` gap |
| Journal | `PersistentJournal` | Segment files with CRC-32C per entry and A/B checkpoints; never overwrites unacknowledged data. See [persistent-storage.md](persistent-storage.md) |
| Uplink | `ReplayManager`, `ConnectionManager` | Batches of up to 50 records, at most 4 batches in flight, rate limit, ack timeout with rewind, reconnect backoff 1–60 s |

Firmware tasks:
- **Core 1:** `adc_reader` (DRDY), `acquisition` (GPTimer).
- **Core 0:** `storage`, `uplink` (Wi-Fi and MQTT), `monitor` (health).

Details are in [`firmware/README.md`](../firmware/README.md).

## Backend

**`thermolog-ingest`**

- **MQTT intake.** It uses Eclipse Paho C with a persistent session. When the connection drops, the client handle is recreated, so a broker restart cannot leave it stuck.
- **Single writer.** Callbacks push messages into a bounded queue. If the queue is full, the callback returns false and Paho redelivers the message. One writer thread gathers messages for up to `--batch-window-ms` and commits up to `--max-batches-per-tx` batches in one transaction.
- **Acks after commit.** Once a transaction commits, the writer publishes one cumulative ack per (device, boot). The boundary only advances over contiguous sequences.
- **Fault evaluation** then runs over the newly committed frames, in sequence order per boot.

**SQLite settings:** WAL journal, `synchronous=FULL`, foreign keys on. Schema migrations are versioned (`schema_version`, currently 3).

| Table | Content |
|---|---|
| `devices`, `boots` | Device registry; one row per boot with the contiguous ack boundary |
| `frames`, `measurements` | One row per frame and one per (frame, channel), m°C and status |
| `frame_gaps` | Explicitly reported missing ranges, with reason |
| `frame_conflicts` | Same identity received with a different CRC |
| `sensor_faults`, `fault_detector_state` | Fault incidents and per-boot detector cursor |
| `device_telemetry` | Latest health JSON and online/offline status per device |

**`thermolog-api`** is a read-only HTTP/1.1 server with no external dependencies:
- An accept thread feeds a bounded queue (a full queue answers 503) and a worker pool (`--workers`).
- Each worker has its own read-only SQLite connection, and each request runs in one read transaction, so a response is consistent even while ingest commits.
- It listens on `127.0.0.1:8080` by default.

| Endpoint | Description |
|---|---|
| `GET /health`, `GET /ready` | Liveness; database reachable and schema current |
| `GET /api/devices` | Devices (`limit`, `offset`) |
| `GET /api/devices/{id}` | Device, boots and totals |
| `GET /api/devices/{id}/sensors` | Channels, latest reading, active faults |
| `GET /api/devices/{id}/measurements` | `from`, `to`, `channels`, `boot`; keyset paging (`limit` ≤ 5000, `cursor`), or downsampling with `interval`; `format=csv` |
| `GET /api/devices/{id}/statistics` | Per-channel count, min, max, mean (default: the last hour of data) |
| `GET /api/devices/{id}/faults` | Fault incidents (`status=active\|resolved`, `channels`, time range); CSV |
| `GET /api/devices/{id}/health` | Latest device health and online status; flagged stale after 60 s |
| `GET /api/devices/{id}/replay` | Per-boot delivery reconciliation: frames, gaps, ack boundary, conflicts |
| `GET /api/benchmarks` | Benchmark result files shipped with the image |

API conventions:
- Times are UTC ISO 8601 (`2026-12-06T10:00:00Z`) or integer microseconds.
- `channels` takes lists and ranges (`0,3,5-7`).
- Unknown or repeated parameters, or a limit above the maximum, return 400. Nothing is clamped silently.
- Aggregating queries span at most 7 days.

Example:

```bash
curl 'http://127.0.0.1:8080/api/devices/sim-001/measurements?from=2026-12-06T10:00:00Z&to=2026-12-06T11:00:00Z&interval=60&channels=0-3'
```

## Repository layout

```text
shared/        portable C++17 core used by firmware, simulator and backend
firmware/      ESP-IDF application and components (ESP32-S3)
simulator/     thermal scene, fault injection, thermolog-virtual-device
backend/       ingest service, SQLite repository, fault engine, monitoring API
tests/         unit tests (GoogleTest) and end-to-end tests with a real broker
benchmarks/    ingestion, fault detection and outage benchmarks; results/
configs/       example scene, calibration, fault and detection configurations
docker/        development and runtime images
infrastructure/ Mosquitto configuration
scripts/       build, test and benchmark entry points
```
