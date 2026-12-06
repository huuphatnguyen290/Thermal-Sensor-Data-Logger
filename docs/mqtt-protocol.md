# MQTT protocol

Devices and the backend talk over MQTT 3.1.1. Sample data is binary; status, health and fault messages are JSON. Delivery is at-least-once end to end:
- the device keeps every frame in its journal until the backend acknowledges it;
- the backend stores frames idempotently, so a frame that arrives twice is stored once.

Source of truth: `shared/include/thermolog/protocol/` (`topics.hpp`, `batch_codec.hpp`, `record_codec.hpp`, `ack.hpp`).

## Topics

```text
thermolog/v1/devices/{deviceId}/{samples|status|health|ack|faults|config}
```

`deviceId` is 1–32 characters from `[A-Za-z0-9_-]`. The `v1` level versions the whole topic tree.

| Topic | Direction | QoS | Retained | Payload |
|---|---|---|---|---|
| `samples` | device → backend | 1 | no | binary batch (below) |
| `ack` | backend → device | 1 | no | binary cumulative ack (below) |
| `status` | device → backend | 1 | yes | `{"state":"online"}` / `{"state":"offline","reason":...}`; also the Last Will |
| `health` | device → backend | 0 | no | diagnostics JSON (latest value only) |
| `faults` | backend → subscribers | 1 | no | fault transition JSON |
| `config` | operator → device | — | — | reserved; nothing publishes or subscribes to it yet |

The backend (`thermolog-ingest`) subscribes to `+/samples` (QoS 1), `+/status` (QoS 1) and `+/health` (QoS 0). It uses a persistent session (`clean_session = false`), so the broker queues sample batches while the backend is down.

A device subscribes to its own `ack` topic. A batch whose embedded device id differs from the topic's device id is rejected, so a device can only write into its own topic.

## Sample batch (`samples`)

A batch carries up to 512 records from one device boot. All integers are little-endian.

```text
off  size  field
  0     4  magic "TLB1"
  4     1  batch version = 1
  5     1  device id length N (1..32)
  6     2  record count
  8     8  boot id (random per device start)
 16     N  device id (ASCII)
16+N    *  records
 end    4  CRC-32C over all preceding bytes
```

Each record carries its own CRC-32C. The device copies records byte-for-byte from its journal into the batch, so the CRC computed at acquisition time is the one the backend checks.

### Frame record (133 bytes)

One record per 100 ms acquisition slot, holding all 16 channels.

| Offset | Size | Field |
|---|---|---|
| 0 | 1 | type = `0x01` |
| 1 | 1 | format version = 1 |
| 2 | 1 | channel count = 16 |
| 3 | 2 | flags: bit 0 simulated, bit 1 deadline missed, bit 2 accelerated time |
| 5 | 8 | sequence (index of the scheduled slot since boot) |
| 13 | 8 | scheduled monotonic time, µs |
| 21 | 8 | acquired monotonic time, µs (estimated sample instant) |
| 29 | 8 | UTC, µs (`INT64_MIN` = unknown) |
| 37 | 4 | timestamp uncertainty, µs |
| 41 | 1 | clock status: 0 unsynchronized, 1 SNTP, 2 SNTP holdover, 3 external reference |
| 42 | 2 | on-device fault channel mask |
| 44 | 4 | cold junction, m°C (`INT32_MIN` = unknown) |
| 48 | 64 | 16 × temperature, m°C (`INT32_MIN` = no value) |
| 112 | 16 | 16 × sensor status |
| 128 | 1 | reserved |
| 129 | 4 | CRC-32C over bytes 0..128 |

Sensor status values: 0 valid, 1 disconnected, 2 open circuit, 3 short circuit, 4 out of range, 5 stale, 6 communication error, 7 drift detected, 8 saturated, 9 rate of change exceeded, 10 disabled, 11 missing.

A failed channel keeps its status; it is never filled with zero or the previous value.

### Gap record (19 bytes)

A gap record reports sequence numbers that will never be delivered, so the backend can acknowledge past them. It also lets operators tell acquisition or storage loss apart from transport loss.

```text
off  size  field
  0     1  type = 0x02
  1     1  format version = 1
  2     8  first sequence
 10     4  count
 14     1  reason: 1 acquisition missed, 2 queue overflow, 3 storage full, 4 storage error
 15     4  CRC-32C over bytes 0..14
```

## Acknowledgment (`ack`)

The backend publishes an ack after the SQLite transaction holding the batch commits. It sends one ack per (device, boot) per transaction.

```text
off  size  field
  0     4  magic "TLA1"
  4     1  version = 1
  5     3  reserved (0)
  8     8  boot id
 16     8  next expected sequence
 24     4  CRC-32C over bytes 0..23
```

The ack is **cumulative**: every sequence below `next expected sequence` is committed, either as a frame or as a gap. The boundary only advances across a contiguous range. A batch that arrives early is stored, but it is not acknowledged until the hole before it is filled.

Because acks are cumulative, they are safe to lose, duplicate or reorder. The device moves its replay checkpoint forward only, and a lost ack just causes a re-send that is stored idempotently and acknowledged again.

## Delivery guarantees

| Situation | Outcome |
|---|---|
| Duplicate frame, same CRC | Ignored (primary key `(boot, sequence)`); acked again |
| Same `(boot, sequence)`, different CRC | First copy kept; the second is recorded in `frame_conflicts` and logged |
| Malformed batch (bad magic, CRC, length, version) | Rejected and counted; not acknowledged, so the device re-sends it |
| Backend down | Broker queues batches for the persistent session; the device keeps re-sending unacked batches after an ack timeout |
| Broker down | The device journals locally and reconnects with exponential backoff (1 s to 60 s) |
| Device restart | A new boot id starts sequence 0; journal records from the old boot are still replayed under their own boot id |

The device has at most 4 batches in flight and a configurable batches-per-second limit (`ReplayManager`). When a batch is not acknowledged in time, everything from the oldest unacknowledged sequence is sent again.

## Status

`status` is retained and doubles as the Last Will:

```json
{"state":"online","simulated":true,"bootId":"8f3a9c21d07b4e65"}
{"state":"offline","reason":"connection_lost"}
{"state":"offline","reason":"shutdown"}
```

The backend stores the latest state per device in `device_telemetry`. The monitoring API reports it.

## Health

Health is published at QoS 0 (simulator default every 10 s, firmware every `CONFIG_THERMOLOG_HEALTH_INTERVAL_S`). Only the latest report per device is kept. Example from the simulator:

```json
{"deviceId":"sim-001","bootId":"8f3a9c21d07b4e65","simulated":true,"accelerated":false,
 "timestampUs":1796551200000000,
 "acquisition":{"slots":6000,"skipped":0,"late":0,"lastSequence":5999,"queueOverflows":0,"queueHighWater":2},
 "storage":{"capacityBytes":268435456,"usedBytes":81920,"segments":1,"framesJournaled":6000,
            "framesRejected":0,"pendingSequences":3,"ioErrors":0},
 "uplink":{"connected":true,"connectAttempts":1,"disconnects":0,"batchesPublished":120,
           "framesPublished":6000,"republishedRecords":0,"ackTimeouts":0,
           "lastAckLatencyUs":2100,"maxAckLatencyUs":9800}}
```

The firmware report adds heap, task stack watermarks, acquisition wake latency and ADC error counters.

## Faults

When neighbour-drift detection confirms or resolves a fault, the backend publishes a transition on `faults` (QoS 1). The database is the record of truth; this topic is for dashboards and alerting.

```json
{"faultId":"sim-001:8f3a9c21d07b4e65:6:1215","deviceId":"sim-001","bootId":"8f3a9c21d07b4e65",
 "channelId":6,"event":"fault_detected","faultType":"sensor_drift","status":"active",
 "historical":false,"onsetSequence":1215,"detectedSequence":1224,"detectedAtUs":1796551321400000,
 "temperatureCelsius":27.41,"referenceCelsius":24.32,"deviationCelsius":3.09,
 "maxDeviationCelsius":3.12,"supportingFrames":10}
```

`event` is `fault_detected` or `fault_resolved`; resolved events add `resolvedSequence`, `resolvedAtUs` and `durationUs`. `historical` is true when the frame is older than the live window, for example during replay after an outage.

## Security

- The backend and simulator read `THERMOLOG_MQTT_USERNAME`, `THERMOLOG_MQTT_PASSWORD` and `THERMOLOG_MQTT_CA_FILE` (TLS when set).
- The firmware takes a username and password from menuconfig, but does not support TLS yet.
- The bundled Mosquitto configuration (`infrastructure/mosquitto/mosquitto.conf`) is for local development: anonymous access, no TLS, port 1883 published by Compose so devices on the LAN can reach it. Before using it on a shared network, add a password file or client certificates and a TLS listener.
