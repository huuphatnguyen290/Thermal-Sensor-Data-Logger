# ThermoLog

ThermoLog is an ESP32-based thermal data acquisition system written in C++. It collects temperature measurements from 16 thermocouples, persists them during network interruptions, and transmits buffered data through MQTT to a SQLite storage service. That service detects drifting sensors and serves the data over an HTTP API.

> **Project status**
> - The backend, simulator and shared data path are implemented and tested.
> - The ESP32-S3 firmware compiles in both configurations, but **has not been run on physical hardware**.
> - Every performance figure below comes from host measurements or accelerated simulation, and is labelled as such.

## Features

- **Acquisition.** 16 Type K channels at 10 Hz on absolute deadlines, with NIST ITS-90 conversion, cold-junction compensation and per-channel calibration. Each reading carries a status: open, short, saturated, out of range, stale, rate of change or communication error.
- **No silent loss.** Every frame is fsynced to a CRC-protected journal before it is sent. It stays there until the backend acknowledges a committed transaction. Skipped slots and storage refusals become explicit gap records.
- **At-least-once MQTT with idempotent storage.** Binary batches, cumulative acknowledgments, replay after any outage. Duplicates are dropped by frame identity `(device, boot, sequence)`.
- **Timestamps with uncertainty.** Monotonic time is mapped to UTC by an SNTP model. Each frame states its clock status and uncertainty.
- **Sensor fault detection.** Neighbour-median drift detection with persistence and hysteresis. It is replay-safe and restart-safe, and results go to SQLite and MQTT.
- **Monitoring API.** Devices, sensors, measurements (paged, downsampled, CSV), statistics, faults, device health and per-boot delivery reconciliation.
- **Simulator.** Virtual devices that run the same pipeline as the firmware, with a thermal scene, injected sensor faults and network outages, in real time or accelerated.

## Supported hardware

| Component | Part | Status |
|---|---|---|
| MCU | ESP32-S3 (ESP-IDF v5.5) | Firmware builds; not flashed |
| ADC | 2 × TI ADS131M08, 24-bit simultaneous sampling | Driver implemented; not tested on a part |
| Cold junction | TI TMP117 (I2C) | Driver implemented; not tested on a part |
| Storage | microSD (SPI) or internal-flash FAT partition | Builds; not tested on a part |
| Sensors | Type K thermocouples | — |

There is also a firmware profile with a simulated sensor that needs only a bare ESP32-S3 board. Wiring, pins and the analog front end are in [docs/hardware.md](docs/hardware.md).

## Architecture

```text
 ESP32-S3 / virtual device                         backend
 acquisition ─▶ ring ─▶ journal ─▶ replay ─MQTT─▶ thermolog-ingest ─▶ SQLite ─▶ thermolog-api
      ▲                    ▲                          │      │
   ADS131M08          ack checkpoint ◀──── cumulative ack    └─ fault engine ─▶ MQTT faults
```

Firmware and simulator share one C++17 data path (`shared/`), so the host test suite exercises the code the device runs. See [docs/architecture.md](docs/architecture.md).

## Requirements

- Docker (with Compose v2). The dev image provides GCC 13, CMake, Ninja, GoogleTest, Paho MQTT C, SQLite and Mosquitto.
- For firmware: the `espressif/idf:v5.5.1` image, pulled automatically, plus a host ESP-IDF installation for flashing.
- Building natively instead: Ubuntu 24.04 with `build-essential cmake ninja-build libgtest-dev libgmock-dev libpaho-mqtt-dev libsqlite3-dev libssl-dev mosquitto`.

## Quick start

Start the broker, the ingest service, the API and two simulated devices:

```bash
docker compose up --build -d
curl -s localhost:8080/api/devices
curl -s 'localhost:8080/api/devices/sim-001/sensors'
curl -s 'localhost:8080/api/devices/sim-001/measurements?interval=10&channels=0-3'
```

To try an outage, stop the broker for a while and start it again. The devices keep acquiring into their journals and replay the backlog when it returns:

```bash
docker compose stop mosquitto
sleep 60
docker compose start mosquitto
curl -s 'localhost:8080/api/devices/sim-001/replay'    # frames, gaps, ack boundary, conflicts
```

`sim-001` also runs the example fault schedule (`configs/faults.example.json`), which injects an offset and a slow drift. `GET /api/devices/sim-001/faults` lists the incidents the detector confirmed.

## Building and testing

```bash
./scripts/dev.sh cmake --preset debug
./scripts/dev.sh cmake --build --preset debug
./scripts/dev.sh ctest --preset unit           # unit tests
./scripts/dev.sh ctest --preset integration    # end-to-end with a real Mosquitto
./scripts/dev.sh bash -c 'cmake --preset asan && cmake --build --preset asan && ctest --preset unit-asan'
```

The integration tests cover:
- every frame stored once, with no gaps;
- a broker restart, an ingest crash, a device crash and a network outage, each with no loss and no duplicates;
- telemetry storage;
- the monitoring API.

All builds use `-Werror` and `-Wconversion`.

## Firmware

```bash
./scripts/build-firmware.sh                                   # simulated sensor, internal flash
./scripts/build-firmware.sh -B build-hardware -D SDKCONFIG=build-hardware/sdkconfig \
    -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.hardware" build   # ADS131M08 + SD card
idf.py -C firmware -p <PORT> flash monitor                    # from a host ESP-IDF install
```

Set the device id, Wi-Fi, broker, SNTP and pins under `idf.py menuconfig` → **ThermoLog**. Tasks, configurations and limitations are in [firmware/README.md](firmware/README.md).

## Running the services

| Program | Purpose | Key options |
|---|---|---|
| `thermolog-ingest` | MQTT → SQLite, acks, fault detection | `--db`, `--broker`, `--fault-config`, `--batch-window-ms`, `--max-batches-per-tx` |
| `thermolog-api` | Read-only HTTP API | `--db`, `--bind` (default 127.0.0.1), `--port` (8080), `--workers` |
| `thermolog-virtual-device` | Simulated logger | `--device-id`, `--scene`, `--faults`, `--calibration`, `--mode realtime\|accelerated`, `--speed` |

Every program reads `THERMOLOG_BROKER`, `THERMOLOG_MQTT_USERNAME`, `THERMOLOG_MQTT_PASSWORD` and `THERMOLOG_MQTT_CA_FILE` (TLS). Example configurations are in `configs/`.

The API has no authentication. Keep it on loopback or behind a reverse proxy.

## MQTT communication

Topics are `thermolog/v1/devices/{deviceId}/{samples|ack|status|health|faults}`:
- **Samples** are CRC-checked binary batches of 133-byte frame records.
- **Acks** are cumulative: "everything below sequence N of this boot is committed."
- **Status** is retained and doubles as the Last Will.

Formats and guarantees are in [docs/mqtt-protocol.md](docs/mqtt-protocol.md).

## Offline buffering and replay

The journal is a set of segment files with a CRC-32C on every entry and A/B checkpoints of the acknowledged position. It refuses new data when full rather than overwriting unacknowledged frames, and each refusal is reported as a gap. Sizes and recovery behaviour are in [docs/persistent-storage.md](docs/persistent-storage.md).

## Sensor fault detection

Each channel is compared with the median of its configured physical neighbours:
- A deviation above 2.0 °C for 10 consecutive frames confirms a fault.
- Recovery requires the deviation to stay below 1.5 °C for 20 frames.
- A channel without enough healthy neighbours is reported as unjudgeable rather than healthy.

Details are in [docs/fault-detection.md](docs/fault-detection.md).

## Measured performance

Full conditions and raw results are in [docs/benchmarks.md](docs/benchmarks.md).

| Result | Value | Kind |
|---|---|---|
| SQLite ingestion, `synchronous=FULL`, 1–64 batches per transaction | 30,000–43,000 frames/s | host measurement |
| Ack latency for one 50-frame batch, `synchronous=FULL` | 2.2–3.3 ms median | host measurement |
| Replay after a 60-minute outage (36,582 frames backlog) | cleared 26.7 s after reconnecting, ~1,970 frames/s | accelerated simulation (60×) |
| Replay ladder, 30 s to 60 min outages | 192,900 / 192,900 frames stored, 0 duplicates or conflicts | accelerated simulation |
| 24 h endurance with network, broker (15 min) and backend (1 h) kills | 864,000 / 864,000 frames stored; 639 re-sent records dropped as duplicates | accelerated simulation (60×) |
| Drift detection, holdout seeds | 20/20 runs, precision 1.00, recall 1.00 | accelerated simulation |

No physical-hardware results exist yet. Timestamp accuracy, acquisition jitter under Wi-Fi load and thermocouple accuracy still need to be measured on the logger.

## Known limitations

- The firmware has not been run on hardware. The ADC, SD card and timing behaviour are untested.
- The device has no MQTT TLS. The bundled Mosquitto configuration is for local development: anonymous access, no TLS.
- UTC accuracy depends on SNTP. The uncertainty of each SNTP observation is a configured assumption, not a measurement.
- Drift detection needs sensors that are spatially correlated and a configured neighbour map. It cannot see common-mode errors.
- The internal-flash journal holds about 18 minutes at 10 Hz; longer outages need an SD card.
- The `config` topic is reserved; devices are configured at build time.

## License

MIT, see [LICENSE](LICENSE).
