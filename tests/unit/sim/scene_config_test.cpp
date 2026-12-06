#include "thermolog/sim/scene_config.hpp"

#include <fstream>
#include <sstream>

#include <gtest/gtest.h>

namespace thermolog::sim {
namespace {

JsonValue parse(const std::string& text) {
    JsonParseError error;
    JsonValue value = parse_json(text, error);
    EXPECT_FALSE(error.failed) << error.message;
    return value;
}

TEST(SceneConfig, LoadsAllSections) {
    ThermalModelConfig config;
    std::string error;
    ASSERT_TRUE(load_scene_config(parse(R"({
        "seed": 9, "ambientCelsius": 30,
        "gradientCelsius": {"x": 0.5},
        "noise": {"stddevCelsius": 0.1, "correlatedStddevCelsius": 0.02},
        "ramps": [{"startSeconds": 1, "endSeconds": 2, "rateCelsiusPerSecond": 3}],
        "steps": [{"atSeconds": 4, "deltaCelsius": -1}],
        "heatSources": [{"x": 1, "y": 2, "radius": 0.5, "peakCelsius": 7,
                         "startSeconds": 0, "durationSeconds": -1, "timeConstantSeconds": 5}],
        "positions": [{"channelId": 15, "x": 10, "y": 20}]
    })"),
                                  config, error))
        << error;
    EXPECT_EQ(config.seed, 9U);
    EXPECT_DOUBLE_EQ(config.ambient_celsius, 30.0);
    EXPECT_DOUBLE_EQ(config.gradient_x_celsius, 0.5);
    EXPECT_DOUBLE_EQ(config.gradient_y_celsius, 0.0);
    EXPECT_DOUBLE_EQ(config.noise_stddev_celsius, 0.1);
    ASSERT_EQ(config.ramps.size(), 1U);
    EXPECT_DOUBLE_EQ(config.ramps[0].rate_celsius_per_s, 3.0);
    ASSERT_EQ(config.steps.size(), 1U);
    ASSERT_EQ(config.sources.size(), 1U);
    EXPECT_DOUBLE_EQ(config.sources[0].peak_celsius, 7.0);
    EXPECT_DOUBLE_EQ(config.positions[15].x, 10.0);
    EXPECT_DOUBLE_EQ(config.positions[0].x, 0.0);
}

TEST(SceneConfig, RejectsInvalidValuesWithoutModifyingConfig) {
    const char* bad[] = {
        R"({"seed": -1})",
        R"({"noise": {"stddevCelsius": -0.1}})",
        R"({"ramps": [{"startSeconds": 5, "endSeconds": 1, "rateCelsiusPerSecond": 1}]})",
        R"({"ramps": {}})",
        R"({"positions": [{"channelId": 16, "x": 0, "y": 0}]})",
        R"({"ambientCelsius": "warm"})",
        R"([1, 2])",
    };
    for (const char* text : bad) {
        ThermalModelConfig config;
        config.ambient_celsius = 11.0;
        std::string error;
        EXPECT_FALSE(load_scene_config(parse(text), config, error)) << text;
        EXPECT_FALSE(error.empty()) << text;
        EXPECT_DOUBLE_EQ(config.ambient_celsius, 11.0) << text;
    }
}

TEST(SceneConfig, ExampleFileIsValid) {
    std::ifstream in(std::string(THERMOLOG_SOURCE_DIR) + "/configs/simulator.example.json");
    ASSERT_TRUE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    ThermalModelConfig config;
    std::string error;
    EXPECT_TRUE(load_scene_config(parse(text.str()), config, error)) << error;
    EXPECT_EQ(config.sources.size(), 1U);
}

}  // namespace
}  // namespace thermolog::sim
