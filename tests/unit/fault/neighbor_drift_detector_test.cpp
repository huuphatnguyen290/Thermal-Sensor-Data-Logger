#include "thermolog/fault/neighbor_drift_detector.hpp"

#include <fstream>
#include <sstream>

#include <gtest/gtest.h>

namespace thermolog {
namespace {

constexpr std::size_t kInterior = 5;  // Neighbours 1, 4, 6, 9.

AcquisitionFrame uniform_frame(std::uint64_t sequence, std::int32_t mc = 25'000) {
    AcquisitionFrame frame;
    frame.sequence = sequence;
    frame.acquired_monotonic_us = static_cast<std::int64_t>(sequence) * 100'000;
    frame.temperatures_mc.fill(mc);
    frame.status.fill(SensorStatus::Valid);
    return frame;
}

// Feeds `n` frames starting at `first` where `channel` reads `offset_mc`
// above the uniform background; returns the last result.
DetectionResult feed(NeighborDriftDetector& detector, std::uint64_t first, std::uint64_t n,
                     std::size_t channel, std::int32_t offset_mc) {
    DetectionResult result;
    for (std::uint64_t s = first; s < first + n; ++s) {
        AcquisitionFrame frame = uniform_frame(s);
        frame.temperatures_mc[channel] += offset_mc;
        EXPECT_TRUE(detector.process(frame, result));
    }
    return result;
}

TEST(DetectionConfig, DefaultGridIsFourConnected) {
    const auto config = FaultDetectionConfig::default_grid();
    const auto& corner = config.channels[0];
    ASSERT_EQ(corner.neighbor_count, 2);
    EXPECT_TRUE(corner.has_neighbor(1));
    EXPECT_TRUE(corner.has_neighbor(4));
    EXPECT_EQ(corner.minimum_valid_neighbors, 2);

    const auto& edge = config.channels[1];
    EXPECT_EQ(edge.neighbor_count, 3);
    EXPECT_EQ(edge.minimum_valid_neighbors, 3);

    const auto& interior = config.channels[kInterior];
    ASSERT_EQ(interior.neighbor_count, 4);
    for (int n : {1, 4, 6, 9}) {
        EXPECT_TRUE(interior.has_neighbor(static_cast<std::uint8_t>(n)));
    }
    EXPECT_FALSE(interior.has_neighbor(10));
    std::string error;
    EXPECT_TRUE(config.validate(error)) << error;
}

TEST(DetectionConfig, LoadsDefaultsAndChannelOverrides) {
    JsonParseError perr;
    const JsonValue doc = parse_json(R"({
        "defaults": {"driftThresholdCelsius": 2.5, "detectionPersistenceFrames": 5,
                     "minimumValidNeighbors": 4},
        "channels": [
            {"channelId": 5, "neighbors": [0, 1, 2, 4, 6, 8, 9, 10], "minimumValidNeighbors": 5,
             "baselineOffsetCelsius": 0.4},
            {"channelId": 15, "enabled": false}
        ]})",
                                     perr);
    ASSERT_FALSE(perr.failed);
    auto config = FaultDetectionConfig::default_grid();
    std::string error;
    ASSERT_TRUE(config.load_json(doc, error)) << error;
    EXPECT_DOUBLE_EQ(config.channels[0].drift_threshold_celsius, 2.5);
    EXPECT_EQ(config.channels[0].detection_persistence_frames, 5U);
    EXPECT_EQ(config.channels[0].minimum_valid_neighbors, 2) << "capped at neighbour count";
    EXPECT_EQ(config.channels[1].minimum_valid_neighbors, 3);
    EXPECT_EQ(config.channels[kInterior].neighbor_count, 8);
    EXPECT_EQ(config.channels[kInterior].minimum_valid_neighbors, 5);
    EXPECT_DOUBLE_EQ(config.channels[kInterior].baseline_offset_celsius, 0.4);
    EXPECT_FALSE(config.channels[15].enabled);
}

TEST(DetectionConfig, RejectsInvalidConfigurationAtomically) {
    const char* bad[] = {
        R"({"channels": [{"channelId": 3, "neighbors": [3]}]})",
        R"({"channels": [{"channelId": 3, "neighbors": [2, 2]}]})",
        R"({"channels": [{"channelId": 3, "neighbors": [16]}]})",
        R"({"channels": [{"channelId": 3, "minimumValidNeighbors": 4}]})",
        R"({"defaults": {"recoveryThresholdCelsius": 3.0}})",
        R"({"defaults": {"detectionPersistenceFrames": 0}})",
        R"({"channels": [{"channelId": 1}, {"channelId": 1}]})",
    };
    for (const char* text : bad) {
        JsonParseError perr;
        const JsonValue doc = parse_json(text, perr);
        ASSERT_FALSE(perr.failed) << text;
        auto config = FaultDetectionConfig::default_grid();
        std::string error;
        EXPECT_FALSE(config.load_json(doc, error)) << text;
        EXPECT_EQ(config.channels[3].neighbor_count, 2) << text;
        EXPECT_DOUBLE_EQ(config.channels[0].recovery_threshold_celsius, 1.5) << text;
    }
}

TEST(DetectionConfig, ExampleFileIsValid) {
    std::ifstream in(std::string(THERMOLOG_SOURCE_DIR) + "/configs/fault_detection.example.json");
    ASSERT_TRUE(in.good());
    std::stringstream text;
    text << in.rdbuf();
    JsonParseError perr;
    const JsonValue doc = parse_json(text.str(), perr);
    ASSERT_FALSE(perr.failed) << perr.message;
    auto config = FaultDetectionConfig::default_grid();
    std::string error;
    EXPECT_TRUE(config.load_json(doc, error)) << error;
    EXPECT_EQ(config.channels[0].minimum_valid_neighbors, 2);
}

TEST(NeighborReference, MedianOfOddAndEvenNeighbourSets) {
    const auto config = FaultDetectionConfig::default_grid();
    AcquisitionFrame frame = uniform_frame(0);
    frame.temperatures_mc[1] = 20'000;
    frame.temperatures_mc[4] = 21'000;
    frame.temperatures_mc[6] = 30'000;
    frame.temperatures_mc[9] = 22'001;
    double ref = 0.0;
    std::uint8_t valid = 0;
    ASSERT_TRUE(NeighborDriftDetector::neighbor_reference(config.channels[kInterior], frame, 0, ref,
                                                          valid));
    EXPECT_EQ(valid, 4);
    EXPECT_DOUBLE_EQ(ref, 21.5005);  // (21.000 + 22.001) / 2

    frame.status[6] = SensorStatus::OpenCircuit;
    ASSERT_TRUE(NeighborDriftDetector::neighbor_reference(config.channels[kInterior], frame, 0, ref,
                                                          valid));
    EXPECT_EQ(valid, 3);
    EXPECT_DOUBLE_EQ(ref, 21.0);

    // Excluding a neighbour (confirmed fault) leaves too few.
    EXPECT_FALSE(NeighborDriftDetector::neighbor_reference(
        config.channels[kInterior], frame, static_cast<std::uint16_t>(1U << 9), ref, valid));
    EXPECT_EQ(valid, 2);
}

TEST(NeighborDriftDetector, ExactlyTwoDegreesNeverTriggers) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    const auto r = feed(detector, 0, 100, kInterior, 2'000);
    EXPECT_EQ(r.channels[kInterior].outcome, ChannelEvaluation::Outcome::Evaluated);
    EXPECT_DOUBLE_EQ(r.channels[kInterior].deviation_celsius, 2.0);
    EXPECT_EQ(detector.machine(kInterior).state(), FaultState::Healthy);
}

TEST(NeighborDriftDetector, ExactThresholdWithNonRoundTemperatures) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 50; ++s) {
        AcquisitionFrame frame = uniform_frame(s, 25'123);
        frame.temperatures_mc[kInterior] = 27'123;
        ASSERT_TRUE(detector.process(frame, r));
    }
    EXPECT_EQ(detector.machine(kInterior).state(), FaultState::Healthy);
}

TEST(NeighborDriftDetector, OneMillidegreeAboveThresholdTriggersAfterPersistence) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    auto r = feed(detector, 0, 9, kInterior, 2'001);
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Suspect);
    r = feed(detector, 9, 1, kInterior, 2'001);
    EXPECT_EQ(r.channels[kInterior].transition, Transition::FaultDetected);
    EXPECT_EQ(r.fault_mask, 1U << kInterior);
    const FaultIncident& incident = detector.machine(kInterior).incident();
    EXPECT_EQ(incident.onset_sequence, 0U);
    EXPECT_EQ(incident.detected_sequence, 9U);
    EXPECT_EQ(incident.supporting_frames, 10U);
    EXPECT_EQ(incident.fault_class, FaultClass::SensorDrift);
    EXPECT_NEAR(incident.deviation_at_detection_celsius, 2.001, 1e-9);
}

TEST(NeighborDriftDetector, DetectsNegativeDrift) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    const auto r = feed(detector, 0, 10, 0, -3'000);  // Corner: two neighbours.
    EXPECT_EQ(r.channels[0].transition, Transition::FaultDetected);
    EXPECT_DOUBLE_EQ(detector.machine(0).incident().max_deviation_celsius, -3.0);
}

TEST(NeighborDriftDetector, BriefSpikeIsSuppressed) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    feed(detector, 0, 20, kInterior, 0);
    auto r = feed(detector, 20, 5, kInterior, 8'000);  // 0.5 s spike
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Suspect);
    r = feed(detector, 25, 1, kInterior, 0);
    EXPECT_EQ(r.channels[kInterior].transition, Transition::SuspicionCleared);
    feed(detector, 26, 100, kInterior, 0);
    EXPECT_EQ(detector.machine(kInterior).state(), FaultState::Healthy);
}

TEST(NeighborDriftDetector, HysteresisPreventsFlapping) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    feed(detector, 0, 10, kInterior, 3'000);
    ASSERT_EQ(detector.machine(kInterior).state(), FaultState::Fault);

    // Hovering between the recovery (1.5) and drift (2.0) thresholds keeps the
    // incident open instead of toggling.
    auto r = feed(detector, 10, 100, kInterior, 1'800);
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Fault);

    // Dipping into the recovery band and back out aborts the recovery.
    r = feed(detector, 110, 5, kInterior, 1'000);
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Recovering);
    r = feed(detector, 115, 1, kInterior, 1'600);
    EXPECT_EQ(r.channels[kInterior].transition, Transition::RecoveryAborted);

    // 20 consecutive frames inside the band resolve it.
    r = feed(detector, 116, 19, kInterior, 1'000);
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Recovering);
    r = feed(detector, 135, 1, kInterior, 1'000);
    EXPECT_EQ(r.channels[kInterior].transition, Transition::FaultResolved);
    const FaultIncident& incident = detector.machine(kInterior).incident();
    EXPECT_TRUE(incident.resolved);
    EXPECT_EQ(incident.resolved_sequence, 135U);
    EXPECT_DOUBLE_EQ(incident.max_abs_deviation_celsius, 3.0);
}

TEST(NeighborDriftDetector, CommonModeChangeRaisesNoFault) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 300; ++s) {
        // Whole fixture heats 0.1 C per frame (60 C over 30 s).
        ASSERT_TRUE(
            detector.process(uniform_frame(s, 25'000 + static_cast<std::int32_t>(s) * 100), r));
        EXPECT_EQ(r.fault_mask, 0);
        EXPECT_EQ(r.transitions, 0);
    }
}

TEST(NeighborDriftDetector, MissingNeighboursReportInsufficientReference) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 30; ++s) {
        AcquisitionFrame frame = uniform_frame(s);
        frame.temperatures_mc[kInterior] += 5'000;
        frame.status[1] = SensorStatus::Disconnected;
        frame.status[4] = SensorStatus::CommunicationError;
        frame.temperatures_mc[4] = kNoTemperature;
        ASSERT_TRUE(detector.process(frame, r));
    }
    EXPECT_EQ(r.channels[kInterior].outcome, ChannelEvaluation::Outcome::InsufficientNeighbors);
    EXPECT_EQ(r.channels[kInterior].valid_neighbors, 2);
    EXPECT_EQ(r.channels[1].outcome, ChannelEvaluation::Outcome::SensorInvalid);
    EXPECT_EQ(detector.insufficient_reference_frames(kInterior), 30U);
    EXPECT_EQ(detector.machine(kInterior).state(), FaultState::Healthy);
}

TEST(NeighborDriftDetector, UnevaluableFramesHoldPersistenceCounters) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    feed(detector, 0, 6, kInterior, 3'000);
    DetectionResult r;
    AcquisitionFrame invalid = uniform_frame(6);
    invalid.status[kInterior] = SensorStatus::OpenCircuit;
    ASSERT_TRUE(detector.process(invalid, r));
    EXPECT_EQ(detector.machine(kInterior).state(), FaultState::Suspect);
    detector.skip_to(20);  // Frames 7..19 lost in transit/acquisition.
    r = feed(detector, 20, 3, kInterior, 3'000);
    EXPECT_EQ(r.channels[kInterior].state, FaultState::Suspect);
    r = feed(detector, 23, 1, kInterior, 3'000);
    EXPECT_EQ(r.channels[kInterior].transition, Transition::FaultDetected);
}

TEST(NeighborDriftDetector, MultipleFaultsWithEnoughHealthyNeighbours) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 15; ++s) {
        AcquisitionFrame frame = uniform_frame(s);
        frame.temperatures_mc[5] += 3'000;
        frame.temperatures_mc[10] -= 4'000;
        frame.temperatures_mc[3] += 2'500;
        ASSERT_TRUE(detector.process(frame, r));
    }
    EXPECT_EQ(r.fault_mask, (1U << 5) | (1U << 10) | (1U << 3));
    EXPECT_EQ(detector.machine(5).incident().fault_class, FaultClass::SensorDrift);
    EXPECT_EQ(detector.machine(10).incident().fault_class, FaultClass::SensorDrift);
}

// Regression: acceptance seeds 2009 and 2019 of the fault benchmark. A healthy
// sensor whose neighbours are mostly faulty must not be blamed for the shift
// of its (corrupted) median reference.
TEST(NeighborDriftDetector, HealthySensorWithMostlyFaultyNeighboursIsNotBlamed) {
    struct Case {
        std::array<std::size_t, 3> faulty;
        std::size_t bystander;
    };
    for (const Case& c : {Case{{1, 6, 15}, 2}, Case{{1, 14, 4}, 0}}) {
        NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
        DetectionResult r;
        for (std::uint64_t s = 0; s < 100; ++s) {
            AcquisitionFrame frame = uniform_frame(s);
            for (std::size_t ch : c.faulty) {
                frame.temperatures_mc[ch] += 3'000;
            }
            ASSERT_TRUE(detector.process(frame, r));
        }
        for (std::size_t ch : c.faulty) {
            EXPECT_TRUE(detector.machine(ch).has_incident()) << "channel " << ch;
        }
        EXPECT_FALSE(detector.machine(c.bystander).has_incident()) << "bystander " << c.bystander;
        EXPECT_EQ(r.fault_mask, (1U << c.faulty[0]) | (1U << c.faulty[1]) | (1U << c.faulty[2]));
    }
}

TEST(NeighborDriftDetector, LargeFaultDoesNotImplicateCornerNeighbour) {
    // Corner 0 references only channels 1 and 4; a +5 C fault on 1 moves
    // that two-point median by 2.5 C.
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    const auto r = feed(detector, 0, 100, 1, 5'000);
    EXPECT_TRUE(detector.machine(1).has_incident());
    EXPECT_FALSE(detector.machine(0).has_incident());
    EXPECT_EQ(r.fault_mask, 1U << 1);
}

TEST(NeighborDriftDetector, FaultedSensorIsExcludedFromNeighbourReferences) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    feed(detector, 0, 10, 5, 10'000);
    ASSERT_EQ(detector.machine(5).state(), FaultState::Fault);
    // Channel 1 (edge, neighbours 0, 2, 5) now references only 0 and 2,
    // which is below its minimum of three.
    DetectionResult r;
    ASSERT_TRUE(detector.process(uniform_frame(10), r));
    EXPECT_EQ(r.channels[1].outcome, ChannelEvaluation::Outcome::InsufficientNeighbors);
    EXPECT_EQ(r.channels[6].outcome, ChannelEvaluation::Outcome::Evaluated);
    EXPECT_EQ(r.channels[6].valid_neighbors, 3);
}

TEST(NeighborDriftDetector, LocalHotSpotIsClassifiedAsAnomaly) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    DetectionResult r;
    for (std::uint64_t s = 0; s < 12; ++s) {
        AcquisitionFrame frame = uniform_frame(s);
        frame.temperatures_mc[5] += 6'000;
        frame.temperatures_mc[6] += 4'000;  // Neighbour shares the heating.
        ASSERT_TRUE(detector.process(frame, r));
    }
    ASSERT_TRUE(detector.machine(5).has_incident());
    EXPECT_EQ(detector.machine(5).incident().fault_class, FaultClass::LocalizedAnomaly);
}

TEST(NeighborDriftDetector, RefusesOutOfOrderAndRepeatedFrames) {
    NeighborDriftDetector detector(FaultDetectionConfig::default_grid());
    feed(detector, 0, 5, kInterior, 3'000);
    DetectionResult r;
    AcquisitionFrame replayed = uniform_frame(3);
    replayed.temperatures_mc[kInterior] += 3'000;
    EXPECT_FALSE(detector.process(replayed, r));
    EXPECT_FALSE(detector.process(uniform_frame(4), r));
    EXPECT_EQ(detector.machine(kInterior).counter(), 5U);
    EXPECT_EQ(detector.next_sequence(), 5U);
}

TEST(NeighborDriftDetector, SnapshotRestoreContinuesIdentically) {
    NeighborDriftDetector a(FaultDetectionConfig::default_grid());
    feed(a, 0, 7, kInterior, 3'000);
    NeighborDriftDetector b(FaultDetectionConfig::default_grid());
    b.restore(a.snapshot());
    const auto ra = feed(a, 7, 3, kInterior, 3'000);
    const auto rb = feed(b, 7, 3, kInterior, 3'000);
    EXPECT_EQ(ra.channels[kInterior].transition, Transition::FaultDetected);
    EXPECT_EQ(rb.channels[kInterior].transition, Transition::FaultDetected);
    EXPECT_EQ(b.machine(kInterior).incident().onset_sequence, 0U);
}

TEST(BaselineEstimator, LearnsStaticGradientOffsets) {
    const auto config = FaultDetectionConfig::default_grid();
    BaselineEstimator estimator(config);
    auto gradient_frame = [](std::uint64_t s) {
        AcquisitionFrame frame = uniform_frame(s);
        for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
            frame.temperatures_mc[ch] += static_cast<std::int32_t>(ch % 4) * 1'500;  // 1.5 C/column
        }
        return frame;
    };
    for (std::uint64_t s = 0; s < 200; ++s) {
        estimator.add(gradient_frame(s));
    }
    // Corner 3 (+4.5 C) has neighbours 2 (+3.0 C) and 7 (+4.5 C): median +3.75.
    EXPECT_NEAR(estimator.mean_offset(3), 0.75, 1e-9);
    EXPECT_NEAR(estimator.mean_offset(kInterior), 0.0, 1e-9);

    auto learned = config;
    EXPECT_EQ(estimator.apply(learned), kChannelCount);
    NeighborDriftDetector detector(learned);
    DetectionResult r;
    for (std::uint64_t s = 0; s < 100; ++s) {
        ASSERT_TRUE(detector.process(gradient_frame(s), r));
        ASSERT_EQ(r.fault_mask, 0);
    }
}

}  // namespace
}  // namespace thermolog
