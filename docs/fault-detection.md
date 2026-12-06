# Sensor fault detection

ThermoLog flags a thermocouple that disagrees with its physical neighbours. A thermocouple that drifts (insulation breakdown, a degraded junction, a poor connection) still produces plausible temperatures. Range checks therefore miss it, but sensors mounted next to it keep reading what it should read.

Two layers are involved:
- **Per-reading validation on the device** (`SensorValidator`, ADC flags): open circuit, short circuit, saturation, out of range, rate of change, stale and communication errors. These become the sensor status in every frame (see [mqtt-protocol.md](mqtt-protocol.md)).
- **Neighbour drift detection in the backend** (`NeighborDriftDetector`, `shared/src/fault/`), described below. The code is allocation-free and fixed-size, so it could also run on the device. The firmware does not run it yet.

## Algorithm

For each frame and each enabled channel:

```text
reference = median(temperatures of valid neighbours not themselves in FAULT/RECOVERING)
deviation = temperature − reference − baseline_offset
candidate = |deviation| > drift_threshold          (strictly greater)
```

- A channel is never part of its own reference.
- A channel with a confirmed fault stops contributing to its neighbours' references. Several simultaneous faults are still found as long as each faulty channel keeps enough healthy neighbours.
- With fewer than `minimumValidNeighbors` usable neighbours, the channel is **not judged**: the frame counts as an insufficient reference, not as healthy or faulty.
- **Contaminated reference.** A candidate is held, like an insufficient reference, when at least half of its valid neighbours themselves deviate beyond the threshold in the opposite direction. Otherwise a healthy sensor surrounded by faulty ones would be blamed for their error (see the acceptance result below).

Each channel has a state machine:

```text
HEALTHY ──candidate──▶ SUSPECT ──N consecutive candidates──▶ FAULT
   ▲                      │                                    │ |deviation| < recovery threshold
   │                      └──not candidate──▶ HEALTHY          ▼
   └────────M consecutive frames below recovery threshold── RECOVERING
```

- A frame back above the recovery threshold during RECOVERING returns the channel to FAULT, so the recovery is aborted and the incident stays open.
- The hysteresis band (2.0 °C to detect, 1.5 °C to recover) stops a sensor near the threshold from flapping.
- Persistence suppresses single-frame spikes: by default 10 frames (1 s) to confirm and 20 frames (2 s) to recover.

## Ordering, replay and restarts

The detector processes a boot's frames in sequence order. Replays after an outage arrive late but in order, and:
- an older or repeated sequence is refused, so a duplicated or re-sent frame is never evaluated twice;
- a gap record advances the cursor without touching the persistence counters.

The backend stores the detector state per boot (`fault_detector_state`) and catches up after a restart on frames that were committed but not yet evaluated.

Each incident has a deterministic id, `device:boot:channel:onset_sequence`, so re-evaluation cannot create duplicate rows in `sensor_faults`. Transitions are also published on MQTT. An event is marked `historical` when the frame is more than 60 s old, as during a replay.

## Configuration

Adjacency is never inferred from channel numbers. The default is a 4×4 grid in row-major order with 4-connected neighbours:

```text
 0 ─  1 ─  2 ─  3
 │    │    │    │
 4 ─  5 ─  6 ─  7
 │    │    │    │
 8 ─  9 ─ 10 ─ 11
 │    │    │    │
12 ─ 13 ─ 14 ─ 15
```

Corners have two neighbours, so their minimum is two. Override any of it with `thermolog-ingest --fault-config FILE` (example: `configs/fault_detection.example.json`):

```json
{
  "defaults": {
    "driftThresholdCelsius": 2.0,
    "recoveryThresholdCelsius": 1.5,
    "detectionPersistenceFrames": 10,
    "recoveryPersistenceFrames": 20,
    "minimumValidNeighbors": 3
  },
  "channels": [
    { "channelId": 5, "neighbors": [1, 4, 6, 9], "baselineOffsetCelsius": 0.4 }
  ]
}
```

- `baselineOffsetCelsius` is the expected steady difference between a sensor and its neighbour median, for example from a known gradient across a heated plate. Measure it with every sensor healthy and set it per channel.
- `"enabled": false` excludes a channel.
- `--no-fault-detection` turns detection off.

## Evaluation (accelerated simulation)

`./scripts/run-fault-tests.sh --seed-set <set>` runs `thermolog-fault-bench`, which works as follows:
- Each run simulates the 16-channel scene for 300 s at 10 Hz with a per-run noise level.
- Baseline offsets are learned from a 60 s fault-free warm-up.
- One scenario is injected per run.
- The scenarios are single offsets of +2.5 and −3 °C, a gradual drift to 5 °C, sensor recovery, multiple simultaneous faults, a brief noise spike, an exact 2.0 °C deviation (must not trigger), common-mode heating, a normal thermal gradient, and missing neighbours.

**These are simulated sensors on an accelerated timeline, not hardware results.**

| Seed set | Detector | Runs passed | TP | FP | FN | Precision | Recall | Mean / worst detection latency |
|---|---|---|---|---|---|---|---|---|
| calibration (1001–1020) | original | 20/20 | 14 | 0 | 0 | 1.000 | 1.000 | 1.39 s / 4.1 s |
| acceptance (2001–2020) | original | **18/20** | 14 | 2 | 0 | 0.875 | 1.000 | 1.03 s / 2.1 s |
| holdout (3001–3020) | with contaminated-reference rule | 20/20 | 14 | 0 | 0 | 1.000 | 1.000 | 1.31 s / 3.6 s |

How these were produced:
- The thresholds were chosen on the calibration seeds.
- The acceptance seeds then failed two `multiple_faults` runs (2009 and 2019). In each, a healthy channel had a majority of faulty neighbours and was reported as drifting.
- The contaminated-reference rule was added in response.
- Because the acceptance seeds had then been used to design a fix, the fixed detector was evaluated on a fresh holdout set rather than re-scored on acceptance.

Raw per-run results are in `benchmarks/results/fault_detection_{calibration,acceptance,holdout}.json`.

Latency is measured from the first frame whose true deviation exceeds the threshold. For a gradual drift this is the threshold crossing, not the start of the drift.

## Limitations

- **Spatially correlated sensors are required.** The method relies on neighbours seeing nearly the same temperature. Sensors on parts with independent heat sources, or across a steep and changing gradient, need explicit neighbour lists and baseline offsets, or should be excluded.
- **Common-mode faults are invisible.** If every sensor in a neighbourhood drifts the same way, as with a cold-junction error, the median moves with them. Cold-junction health is checked separately (TMP117 validity).
- **Not validated on physical thermocouples.** The 2 °C threshold and the persistence counts were chosen in simulation.
