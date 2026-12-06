# Hardware

> **Status: reference design, not built.** The firmware for this hardware compiles, but no board has been assembled, flashed or measured. Pin assignments and register settings match the firmware; the analog front end below is design guidance taken from datasheets. Everything ThermoLog has actually measured comes from the simulator and the host (see [benchmarks.md](benchmarks.md)).

## Block diagram

```text
 16 × Type K ──▶ bias + RC filter ──▶ ADS131M08 A (ch 0–7)  ─┐
 thermocouples                       ADS131M08 B (ch 8–15) ─┤ SPI2 (shared SCLK/MOSI/MISO,
                                        ▲      ▲            │ CS_A, CS_B; DRDY of A)
                    8.192 MHz oscillator ┘      └ SYNC/RESET ─┤
                                                            ▼
 TMP117 at the terminal block ─── I2C ──────────────▶  ESP32-S3  ◀── SPI3 ── microSD (journal)
                                                       │ Wi-Fi
                                                       ▼
                                             MQTT broker ─▶ thermolog-ingest ─▶ SQLite
```

## Components

| Part | Role | Notes |
|---|---|---|
| ESP32-S3 module (4 MB flash or more) | MCU, Wi-Fi | Any module that leaves GPIO 4–18 free. Acquisition runs on core 1, Wi-Fi on core 0. |
| 2 × TI ADS131M08 | 8-channel, 24-bit, simultaneous-sampling ΔΣ ADC | Internal 1.2 V reference, PGA gain 16 (±75 mV full scale), OSR 16256 in high-resolution mode. |
| 8.192 MHz CMOS oscillator | Shared CLKIN | One clock for both ADCs keeps their conversions aligned. |
| TI TMP117 | Cold-junction reference | ±0.1 °C (datasheet) digital sensor. Mount it on the isothermal terminal block. |
| microSD socket + card | Persistent journal | Optional; without it the journal uses a 1.5 MiB internal-flash partition. |
| 16 × Type K thermocouples | Sensors | With the conversion range of −200 to 1372 °C. |
| 3.3 V low-noise LDO | ADC analog supply | Keep AVDD separate from the ESP32's switching rail. |

## Pin assignments (defaults)

Every pin can be changed in `idf.py menuconfig` → ThermoLog → Pins.

| Signal | GPIO | Bus |
|---|---|---|
| ADC SCLK | 12 | SPI2 |
| ADC MOSI (DIN) | 11 | SPI2 |
| ADC MISO (DOUT) | 13 | SPI2 |
| ADC A chip select (channels 0–7) | 10 | SPI2 |
| ADC B chip select (channels 8–15) | 9 | SPI2 |
| ADC A DRDY (falling edge interrupt) | 14 | — |
| SYNC/RESET (both ADCs) | 16 | — |
| TMP117 SDA | 8 | I2C0, 400 kHz |
| TMP117 SCL | 18 | I2C0 |
| SD SCLK | 5 | SPI3 |
| SD MOSI | 6 | SPI3 |
| SD MISO | 4 | SPI3 |
| SD chip select | 7 | SPI3 |

The defaults avoid the strapping pins (0, 3, 45, 46) and the flash/PSRAM pins (26–37).

Bus settings:
- **ADC SPI:** mode 1 (CPOL 0, CPHA 1), 8 MHz by default.
- **TMP117:** address 0x48 (ADD0 to GND). The firmware enables the internal pull-ups, but external 4.7 kΩ pull-ups are still required.

## ADC configuration

| Setting | Value | Consequence |
|---|---|---|
| CLKIN | 8.192 MHz | f_MOD = 4.096 MHz |
| OSR | 16256 | 252 conversions/s per channel |
| PGA gain | 16 | ±75 mV; Type K at 1372 °C is 54.9 mV |
| Sinc3 group delay | 1.5 / 252 Hz ≈ 5.95 ms | subtracted from the sample timestamp |

- **Synchronisation:** both ADCs are reset together by holding SYNC/RESET low for more than 2048 CLKIN periods. After configuration a short pulse re-aligns their filters, so all 16 channels sample simultaneously.
- **Data path:** only ADC A's DRDY drives the interrupt. Each DRDY reads both devices' frames, each with CRC-16-CCITT checked, and adds them to a conversion window.
- **Averaging:** every 100 ms the window's ~25 conversions are averaged per channel. The sample time is the centre of the window minus the group delay.

## Analog front end (design guidance)

Each differential input needs:

1. **Bias for open-thermocouple detection.** For example, a 10 MΩ pull-up from the positive lead to AVDD and a 10 MΩ pull-down from the negative lead to AGND. A broken thermocouple then drives the input to positive full scale. The firmware treats positive saturation as *open circuit* (`open_circuit_pulls_high = true`). With the resistors the other way round, that flag must change.
2. **Common mode inside the ADC input range.** Grounded-junction thermocouples on a conductive part need isolation or a common-mode path; check the ADS131M08 absolute input range for your wiring.
3. **A differential RC filter**, e.g. 1 kΩ per leg and 100 nF across the inputs, plus small capacitors to ground. It limits RF pickup on long leads. The modulator's own anti-alias rejection covers the rest.

Cold-junction accuracy depends on the TMP117 sitting at the same temperature as the terminal block. Use a copper pour, keep it away from the regulator and ESP32, and avoid airflow across the block.

## Electrical requirements

- 3.3 V for the ESP32-S3, ADC digital supply, TMP117 and SD card. Budget about 500 mA peak for Wi-Fi transmit.
- A separate, filtered 3.3 V for the ADC analog supply (AVDD), with the analog ground joined to digital ground at one point.
- Thermocouple extension wire (Type KX) up to the terminal block. Ordinary copper wire adds junction errors.

## Error budget (expected, not measured)

| Source | Size |
|---|---|
| Type K standard-limit tolerance | ±2.2 °C or ±0.75 % |
| NIST inverse polynomial | −0.05 to +0.06 °C |
| TMP117 cold junction | ±0.1 °C plus the block gradient |
| ADC gain / offset error | Datasheet values, before calibration |
| Per-channel calibration | `configs/calibration.example.json` (offset and gain) |

Sensor tolerance dominates. The per-channel offset and gain calibration exists to remove it against a reference.

## Limitations

- Not assembled or validated. The ADC register sequence, SPI timing and DRDY latency (assumed ≤ 50 µs) are from the datasheet only.
- No MQTT TLS on the device yet.
- The internal-flash journal holds about 18 minutes at 10 Hz. Use an SD card for longer outages.
- Only ADC A's DRDY is monitored. Nothing detects a timing skew of ADC B directly; it would show up only indirectly, as CRC or communication errors on channels 8–15.
