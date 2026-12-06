# ThermoLog ESP32 firmware

This is the ESP-IDF v5.5 application for an ESP32-S3 logger with 16 Type K thermocouple channels. It acquires one 16-channel frame every 100 ms, makes each frame durable in a local journal, and replays the journal over MQTT until the backend acknowledges it.

> **Status:** the firmware compiles in both configurations with zero warnings. **It has not been flashed or validated on physical hardware.**
>
> Everything below that describes hardware behavior (ADC configuration, timing, cold-junction handling) comes from datasheets and design reasoning, not measurements. The host test suite covers the shared code that the firmware runs; the ESP-specific glue is only compiled.

## What runs on the device

The data path is the repository's shared C++ (`shared/`), the same code the simulator and the host tests use:

| Stage | Shared class | Firmware task |
|---|---|---|
| Deadline scheduling, gap reporting | `DeadlineScheduler` | `acquisition` |
| Calibration, validation, timestamps | `FrameAssembler`, `SensorValidator` | `acquisition` |
| Bounded hand-off queue | `SpscRing` (64 frames) | between `acquisition` and `storage` |
| Durable journal | `PersistentJournal` | `storage` |
| Replay, cumulative acks, backoff | `ReplayManager`, `ConnectionManager` | `uplink` |
| UTC mapping | `ClockSyncModel` | SNTP callback and `acquisition` |
| Averaging, cold-junction compensation | `ConversionWindow`, Type K tables | `acquisition` (physical driver) |
| ADS131M08 framing and CRC, TMP117 | `thermolog::ads131m08`, `thermolog::tmp117` | `adc_reader` |

`DevicePipeline` (`shared/include/thermolog/device/device_pipeline.hpp`) ties these stages together. The firmware's `app_main.cpp` only decides which task calls which pipeline method.

### Tasks

| Task | Core | Priority | Role |
|---|---|---|---|
| `adc_reader` | 1 | max − 2 | Woken by the ADS131M08 DRDY interrupt (~252 Hz). Reads both ADC frames over SPI into the conversion window. Physical driver only. |
| `acquisition` | 1 | max − 3 | Woken by a GPTimer alarm every 100 ms (hardware auto-reload, so no drift accumulates). Calls `DevicePipeline::acquire`. |
| `storage` | 0 | 10 | Appends queued frames to the journal and fsyncs. |
| `uplink` | 0 | 8 | Wi-Fi reconnect policy and `DevicePipeline::poll_uplink` (replay over MQTT). |
| `monitor` | 0 | 3 | Publishes a health report every 10 s: heap, stack watermarks, wake latency, ADC errors, journal, uplink. |

Interrupt handlers only timestamp and send a task notification. Acquisition never blocks on storage or the network:
- a full ring buffer becomes a `QueueOverflow` gap record;
- a missed deadline becomes an `AcquisitionMissed` gap record.

The task watchdog covers the acquisition, storage and uplink tasks.

## Configurations

| | Default (`sdkconfig.defaults`) | Hardware (`+ sdkconfig.hardware`) |
|---|---|---|
| Sensor driver | Simulated thermal scene, every frame flagged `simulated` | Two ADS131M08 + TMP117 |
| Journal | Internal flash `storage` partition, wear-levelled FAT, 1.5 MiB cap | microSD card over SPI, 256 MiB cap |
| Purpose | Runs on a bare ESP32-S3 dev board | Target hardware (`docs/hardware.md`) |

Other settings live under `idf.py menuconfig` → **ThermoLog**:
- device id
- Wi-Fi credentials
- broker URI
- SNTP server and the assumed SNTP uncertainty
- ADC clock and gain
- every pin

Without a Wi-Fi SSID the device journals offline only. Never commit real credentials. Put them in a local `sdkconfig`, which is ignored by git.

## Build

Builds run in the official ESP-IDF container, so no local toolchain is needed:

```bash
./scripts/build-firmware.sh                       # default profile
./scripts/build-firmware.sh -B build-hardware \
    -D SDKCONFIG=build-hardware/sdkconfig \
    -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.hardware" build
./scripts/build-firmware.sh menuconfig
```

Docker Desktop on Windows and macOS cannot pass a serial port through. Flash from a host ESP-IDF installation instead:

```bash
idf.py -C firmware -p <PORT> flash monitor
```

## Known limitations

- **No hardware validation.** The ADC register sequence, SPI mode, CRC handling and reset/sync timing follow the ADS131M08 datasheet, but no physical part has been tested.
- **SNTP uncertainty is assumed, not measured.** lwIP SNTP does not expose the request round trip, so each observation carries `CONFIG_THERMOLOG_SNTP_UNCERTAINTY_MS` (default 50 ms) as its uncertainty. UTC accuracy needs an independent reference to verify (see the spec's timestamp benchmark).
- **Timestamp model.** The sample time is the centre of the averaging window minus the sinc3 group delay (1.5 output periods). This is filter theory, and the 50 µs DRDY latency bound is a design estimate; both are still to be measured.
- **Wi-Fi-derived jitter has not been measured.** Acquisition runs on core 1 and Wi-Fi on core 0. The health report exposes the maximum and mean wake latency so this can be measured on hardware.
- **No MQTT TLS on the device yet** (plain `mqtt://`).
- **Small internal-flash journal.** About 18 minutes at 10 Hz; use an SD card for longer outages.
