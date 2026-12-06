#pragma once

#include <string>

#include "thermolog/sim/thermal_model.hpp"
#include "thermolog/util/json.hpp"

namespace thermolog::sim {

// Parses a thermal scene description (see configs/simulator.example.json):
//
//   {"seed": 1, "ambientCelsius": 25,
//    "gradientCelsius": {"x": 0.2, "y": 0.1},
//    "cycle": {"amplitudeCelsius": 0.4, "periodSeconds": 900},
//    "noise": {"stddevCelsius": 0.05, "correlatedStddevCelsius": 0.02},
//    "ramps": [{"startSeconds": 60, "endSeconds": 360, "rateCelsiusPerSecond": 0.05}],
//    "steps": [{"atSeconds": 600, "deltaCelsius": -3}],
//    "heatSources": [{"x": 1.5, "y": 1.5, "radius": 0.9, "peakCelsius": 8,
//                     "startSeconds": 30, "durationSeconds": 300,
//                     "timeConstantSeconds": 40}],
//    "positions": [{"channelId": 0, "x": 0, "y": 0}, ...]}
//
// Every member is optional; absent members keep the values already in
// `config`. On error returns false, fills `error` and leaves `config` alone.
bool load_scene_config(const JsonValue& document, ThermalModelConfig& config, std::string& error);

}  // namespace thermolog::sim
