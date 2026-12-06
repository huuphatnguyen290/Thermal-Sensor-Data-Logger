// thermolog-fault-bench: seeded drift-detection benchmark.
//
// Each run builds a thermal scene and a fault schedule from (scenario, seed),
// acquires frames through the shared pipeline (simulated driver ->
// calibration -> validation -> frame assembly) on an accelerated timeline,
// and feeds them to the same NeighborDriftDetector the backend uses. The
// injected faults are the ground truth; every reported number is computed
// from the detector's actual output for that run.
//
// Two disjoint seed sets exist: "calibration" (for exploring settings) and
// "acceptance" (for the final evaluation, run once with fixed settings).

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "thermolog/acquisition/frame_assembler.hpp"
#include "thermolog/fault/neighbor_drift_detector.hpp"
#include "thermolog/sim/fault_injection.hpp"
#include "thermolog/sim/random.hpp"

namespace {

using namespace thermolog;
using namespace thermolog::sim;

constexpr double kPeriodS = 0.1;
constexpr double kDurationS = 300.0;
constexpr double kWarmupS = 60.0;  // Fault-free; used to learn baseline offsets.
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

enum class Scenario {
    OffsetPositive,
    OffsetNegative,
    GradualDrift,
    ExactThreshold,
    NoiseSpike,
    StaticGradient,
    CommonModeHeating,
    Recovery,
    MultipleFaults,
    MissingNeighbors,
};
constexpr int kScenarioCount = 10;

const char* scenario_name(Scenario s) {
    switch (s) {
        case Scenario::OffsetPositive:
            return "single_offset_plus_2_5";
        case Scenario::OffsetNegative:
            return "single_offset_minus_3";
        case Scenario::GradualDrift:
            return "gradual_drift_to_5";
        case Scenario::ExactThreshold:
            return "exact_2_0_deviation";
        case Scenario::NoiseSpike:
            return "brief_noise_spike";
        case Scenario::StaticGradient:
            return "normal_thermal_gradient";
        case Scenario::CommonModeHeating:
            return "common_mode_heating";
        case Scenario::Recovery:
            return "sensor_recovery";
        case Scenario::MultipleFaults:
            return "multiple_faults";
        case Scenario::MissingNeighbors:
            return "missing_neighbors";
    }
    return "unknown";
}

const char* expected_behavior(Scenario s) {
    switch (s) {
        case Scenario::OffsetPositive:
        case Scenario::OffsetNegative:
            return "detect";
        case Scenario::GradualDrift:
            return "detect_after_qualification";
        case Scenario::ExactThreshold:
            return "do_not_trigger";
        case Scenario::NoiseSpike:
            return "suppress";
        case Scenario::StaticGradient:
            return "no_false_fault";
        case Scenario::CommonModeHeating:
            return "no_widespread_false_faults";
        case Scenario::Recovery:
            return "detect_and_resolve";
        case Scenario::MultipleFaults:
            return "detect_all";
        case Scenario::MissingNeighbors:
            return "report_insufficient_reference";
    }
    return "unknown";
}

struct Expected {
    std::uint8_t channel = 0;
    std::string fault_type;
    double magnitude = 0.0;
    double onset_s = 0.0;
    double crossing_s = 0.0;  // When the injected error first exceeds the threshold.
    double end_s = -1.0;      // When the injected fault is removed (< 0: never).
};

struct RunSpec {
    Scenario scenario = Scenario::OffsetPositive;
    std::uint64_t seed = 0;
    ThermalModelConfig scene;
    FaultSchedule faults;
    std::vector<Expected> expected;    // Qualifying faults that must be detected.
    std::set<std::uint8_t> disturbed;  // Channels with injected non-qualifying disturbances.
};

struct DetectedIncident {
    std::uint8_t channel = 0;
    FaultIncident incident;
};

struct RunResult {
    RunSpec spec;
    std::vector<DetectedIncident> incidents;
    std::uint64_t insufficient_reference_frames = 0;
    // Matched per expected fault (-1 when missed).
    std::vector<double> detection_latency_s;
    std::vector<double> recovery_latency_s;
    std::uint32_t true_positives = 0;
    std::uint32_t false_positives = 0;  // Incidents not explained by a qualifying fault.
    std::uint32_t false_negatives = 0;
    std::uint32_t false_positive_channels = 0;
    std::vector<std::uint8_t> false_positive_channel_ids;
    bool passed = false;
    std::string note;
};

double rnd(std::uint64_t seed, std::uint64_t stream, double lo, double hi) {
    return lo + (hi - lo) * uniform(seed, stream, 0);
}

std::uint8_t rnd_channel(std::uint64_t seed, std::uint64_t stream) {
    return static_cast<std::uint8_t>(uniform(seed, stream, 0) * static_cast<double>(kChannelCount));
}

SensorFault make_fault(SensorFaultType type, std::uint8_t channel, double start, double duration,
                       double magnitude, double ramp = 0.0) {
    SensorFault f;
    f.type = type;
    f.channel = channel;
    f.start_s = start;
    f.duration_s = duration;
    f.magnitude_celsius = magnitude;
    f.ramp_s = ramp;
    return f;
}

RunSpec build_run(Scenario scenario, std::uint64_t seed, const FaultDetectionConfig& detection) {
    RunSpec run;
    run.scenario = scenario;
    run.seed = seed;
    ThermalModelConfig& scene = run.scene;
    scene.seed = seed;
    scene.ambient_celsius = std::floor(rnd(seed, 1, 18.0, 32.0)) + 0.25;
    scene.noise_stddev_celsius = rnd(seed, 2, 0.03, 0.08);
    scene.correlated_noise_stddev_celsius = 0.02;
    scene.gradient_x_celsius = rnd(seed, 3, -0.2, 0.2);
    scene.gradient_y_celsius = rnd(seed, 4, -0.2, 0.2);
    scene.cycle_amplitude_celsius = rnd(seed, 5, 0.0, 0.3);
    scene.cycle_period_s = 600.0;

    const double onset = std::round(rnd(seed, 10, 90.0, 150.0) * 10.0) / 10.0;
    const std::uint8_t channel = rnd_channel(seed, 11);
    auto expect = [&](std::uint8_t ch, const char* type, double magnitude, double crossing,
                      double end) {
        run.expected.push_back({ch, type, magnitude, onset, crossing, end});
    };

    switch (scenario) {
        case Scenario::OffsetPositive:
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Offset, channel, onset, -1.0, 2.5));
            expect(channel, "offset", 2.5, onset, -1.0);
            break;
        case Scenario::OffsetNegative:
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Offset, channel, onset, -1.0, -3.0));
            expect(channel, "offset", -3.0, onset, -1.0);
            break;
        case Scenario::GradualDrift: {
            const double ramp = 120.0;
            const double magnitude = 5.0;
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Drift, channel, onset, -1.0, magnitude, ramp));
            const double threshold = detection.channels[channel].drift_threshold_celsius;
            expect(channel, "drift", magnitude, onset + ramp * threshold / magnitude, -1.0);
            break;
        }
        case Scenario::ExactThreshold:
            // Noise-free so the deviation is exactly 2.000 C: with measurement
            // noise a true 2.0 C offset legitimately exceeds the threshold on
            // about half of all frames.
            scene.noise_stddev_celsius = 0.0;
            scene.correlated_noise_stddev_celsius = 0.0;
            scene.gradient_x_celsius = 0.0;
            scene.gradient_y_celsius = 0.0;
            scene.cycle_amplitude_celsius = 0.0;
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Offset, channel, onset, -1.0, 2.0));
            run.disturbed.insert(channel);
            break;
        case Scenario::NoiseSpike:
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Spike, channel, onset, 0.5, 8.0));
            run.disturbed.insert(channel);
            break;
        case Scenario::StaticGradient: {
            scene.gradient_x_celsius = 0.8;
            scene.gradient_y_celsius = 0.5;
            HeatSource source;
            source.x = rnd(seed, 12, 0.0, 3.0);
            source.y = rnd(seed, 13, 0.0, 3.0);
            source.radius = 1.5;
            source.peak_celsius = 2.5;
            source.start_s = -10'000.0;  // Present and settled before the run.
            source.time_constant_s = 30.0;
            scene.sources.push_back(source);
            break;
        }
        case Scenario::CommonModeHeating:
            scene.ramps.push_back({onset, onset + 150.0, 0.1});  // +15 C over 150 s
            break;
        case Scenario::Recovery: {
            const double duration = 60.0;
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Offset, channel, onset, duration, 3.0));
            expect(channel, "offset", 3.0, onset, onset + duration);
            break;
        }
        case Scenario::MultipleFaults: {
            // Three mutually non-adjacent channels, so each keeps healthy neighbours.
            std::vector<std::uint8_t> chosen;
            for (std::uint64_t k = 0; chosen.size() < 3 && k < 1000; ++k) {
                const std::uint8_t c = rnd_channel(seed, 100 + k);
                const bool clash = std::any_of(chosen.begin(), chosen.end(), [&](std::uint8_t o) {
                    return o == c || detection.channels[c].has_neighbor(o) ||
                           detection.channels[o].has_neighbor(c);
                });
                if (!clash) {
                    chosen.push_back(c);
                }
            }
            for (std::size_t i = 0; i < chosen.size(); ++i) {
                const double sign = uniform(seed, 200 + i, 0) < 0.5 ? -1.0 : 1.0;
                const double magnitude = sign * rnd(seed, 300 + i, 2.5, 4.0);
                run.faults.sensor_faults.push_back(
                    make_fault(SensorFaultType::Offset, chosen[i], onset, -1.0, magnitude));
                expect(chosen[i], "offset", magnitude, onset, -1.0);
            }
            break;
        }
        case Scenario::MissingNeighbors: {
            // An interior sensor drifts while two of its four neighbours stop
            // reporting: the reference cannot be formed and must be reported
            // as insufficient instead of guessed.
            constexpr std::uint8_t kInterior[] = {5, 6, 9, 10};
            const std::uint8_t target = kInterior[rnd_channel(seed, 14) % 4];
            run.faults.sensor_faults.push_back(
                make_fault(SensorFaultType::Offset, target, onset, -1.0, 3.0));
            const auto& cfg = detection.channels[target];
            for (std::uint8_t i = 0; i < 2 && i < cfg.neighbor_count; ++i) {
                run.faults.sensor_faults.push_back(
                    make_fault(SensorFaultType::Dropout, cfg.neighbors[i], onset - 5.0, -1.0, 0.0));
                run.disturbed.insert(cfg.neighbors[i]);
            }
            run.disturbed.insert(target);
            break;
        }
    }
    return run;
}

RunResult execute(const RunSpec& spec, const FaultDetectionConfig& base_detection) {
    RunResult result;
    result.spec = spec;
    const ThermalModel model(spec.scene);
    CalibrationTable calibration;
    const auto frames = static_cast<std::uint64_t>(kDurationS / kPeriodS);

    auto acquire_all = [&](std::uint64_t count, auto&& sink) {
        FaultInjectingDriver driver(model, spec.faults);
        driver.initialize();
        SensorValidator validator;
        FrameAssembler assembler(driver, calibration, validator);
        AcquisitionFrame frame;
        for (std::uint64_t k = 0; k < count; ++k) {
            DeadlineScheduler::Slot slot;
            slot.sequence = k;
            slot.scheduled_us = static_cast<std::int64_t>(k) * 100'000;
            assembler.assemble(slot, slot.scheduled_us, frame);
            sink(frame);
        }
    };

    // Learn baselines from the fault-free warm-up of this run only.
    FaultDetectionConfig detection = base_detection;
    BaselineEstimator estimator(detection);
    acquire_all(static_cast<std::uint64_t>(kWarmupS / kPeriodS),
                [&](const AcquisitionFrame& f) { estimator.add(f); });
    estimator.apply(detection, 100);

    NeighborDriftDetector detector(detection);
    DetectionResult r;
    acquire_all(frames, [&](const AcquisitionFrame& f) {
        detector.process(f, r);
        for (std::uint8_t ch = 0; ch < kChannelCount; ++ch) {
            const Transition t = r.channels[ch].transition;
            if (t == Transition::FaultDetected) {
                result.incidents.push_back({ch, detector.machine(ch).incident()});
            } else if (t == Transition::FaultResolved) {
                for (auto it = result.incidents.rbegin(); it != result.incidents.rend(); ++it) {
                    if (it->channel == ch && !it->incident.resolved) {
                        it->incident = detector.machine(ch).incident();
                        break;
                    }
                }
            }
        }
    });
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        result.insufficient_reference_frames += detector.insufficient_reference_frames(ch);
    }

    // Match incidents to qualifying faults: the first incident on the
    // injected channel at or after onset is the detection.
    std::vector<bool> used(result.incidents.size(), false);
    for (const Expected& e : spec.expected) {
        double latency = kNaN;  // NaN: not detected. Negative values are valid
                                // (detected before the injected error alone crossed).
        double recovery = -1.0;
        for (std::size_t i = 0; i < result.incidents.size(); ++i) {
            const auto& d = result.incidents[i];
            const double detected_s = static_cast<double>(d.incident.detected_sequence) * kPeriodS;
            if (used[i] || d.channel != e.channel || detected_s + 1e-9 < e.onset_s) {
                continue;
            }
            used[i] = true;
            latency = detected_s - e.crossing_s;
            if (e.end_s >= 0.0 && d.incident.resolved) {
                recovery = static_cast<double>(d.incident.resolved_sequence) * kPeriodS - e.end_s;
            }
            break;
        }
        result.detection_latency_s.push_back(latency);
        result.recovery_latency_s.push_back(recovery);
        if (std::isnan(latency)) {
            ++result.false_negatives;
        } else {
            ++result.true_positives;
        }
    }
    std::set<std::uint8_t> fp_channels;
    for (std::size_t i = 0; i < result.incidents.size(); ++i) {
        if (!used[i]) {
            ++result.false_positives;
            fp_channels.insert(result.incidents[i].channel);
        }
    }
    result.false_positive_channels = static_cast<std::uint32_t>(fp_channels.size());
    result.false_positive_channel_ids.assign(fp_channels.begin(), fp_channels.end());

    result.passed = result.false_negatives == 0 && result.false_positives == 0;
    if (spec.scenario == Scenario::Recovery) {
        const bool resolved =
            !result.recovery_latency_s.empty() && result.recovery_latency_s[0] >= 0.0;
        result.passed = result.passed && resolved;
        if (!resolved) {
            result.note = "incident not resolved after the fault was removed";
        }
    }
    if (spec.scenario == Scenario::MissingNeighbors) {
        const bool reported = result.insufficient_reference_frames > 0;
        result.passed = result.passed && reported;
        if (!reported) {
            result.note = "insufficient reference was not reported";
        }
    }
    return result;
}

std::string json_double(double v, int precision = 3) {
    if (!std::isfinite(v)) {
        return "null";
    }
    std::ostringstream out;
    out.setf(std::ios::fixed);
    out.precision(precision);
    out << v;
    return out.str();
}

std::string utc_now_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

void usage() {
    std::cerr
        << "usage: thermolog-fault-bench [--runs N] [--seed-set calibration|acceptance|holdout]\n"
           "                             [--config fault_detection.json] [--output FILE]\n"
           "                             [--git-sha SHA]\n";
}

}  // namespace

int main(int argc, char** argv) {
    int runs = 20;
    std::string seed_set = "acceptance";
    std::string config_path;
    std::string output_path;
    std::string git_sha = "unknown";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                usage();
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--runs") {
            runs = std::stoi(value());
        } else if (arg == "--seed-set") {
            seed_set = value();
        } else if (arg == "--config") {
            config_path = value();
        } else if (arg == "--output") {
            output_path = value();
        } else if (arg == "--git-sha") {
            git_sha = value();
        } else {
            usage();
            return arg == "--help" || arg == "-h" ? 0 : 2;
        }
    }
    if ((seed_set != "calibration" && seed_set != "acceptance" && seed_set != "holdout") ||
        runs <= 0 || runs > 1000) {
        usage();
        return 2;
    }
    // Disjoint seed ranges: calibration 1001.., acceptance 2001.., holdout 3001..
    // The holdout set was added after acceptance seeds 2009/2019 exposed a
    // detector defect; it evaluates the corrected detector on unseen seeds.
    const std::uint64_t seed_base = seed_set == "calibration"  ? 1000
                                    : seed_set == "acceptance" ? 2000
                                                               : 3000;

    FaultDetectionConfig detection = FaultDetectionConfig::default_grid();
    if (!config_path.empty()) {
        std::ifstream in(config_path);
        std::stringstream text;
        text << in.rdbuf();
        JsonParseError perr;
        const JsonValue doc = parse_json(text.str(), perr);
        std::string error;
        if (!in || perr.failed || !detection.load_json(doc, error)) {
            std::cerr << "invalid detection config " << config_path << ": " << perr.message << error
                      << "\n";
            return 2;
        }
    }

    const auto started = std::chrono::steady_clock::now();
    std::vector<RunResult> results;
    for (int i = 0; i < runs; ++i) {
        const auto scenario = static_cast<Scenario>(i % kScenarioCount);
        const std::uint64_t seed = seed_base + 1 + static_cast<std::uint64_t>(i);
        results.push_back(execute(build_run(scenario, seed, detection), detection));
    }
    const double wall_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    // Aggregate.
    std::uint64_t tp = 0, fp = 0, fn = 0, fp_channels = 0, negative_channels = 0;
    std::vector<double> latencies;
    std::vector<double> recoveries;
    int passed = 0;
    for (const RunResult& r : results) {
        tp += r.true_positives;
        fp += r.false_positives;
        fn += r.false_negatives;
        fp_channels += r.false_positive_channels;
        negative_channels += kChannelCount - r.spec.expected.size();
        for (double l : r.detection_latency_s) {
            if (!std::isnan(l)) {
                latencies.push_back(l);
            }
        }
        for (double l : r.recovery_latency_s) {
            if (l >= 0.0) {
                recoveries.push_back(l);
            }
        }
        passed += r.passed ? 1 : 0;
    }
    const double precision =
        tp + fp > 0 ? static_cast<double>(tp) / static_cast<double>(tp + fp) : kNaN;
    const double recall =
        tp + fn > 0 ? static_cast<double>(tp) / static_cast<double>(tp + fn) : kNaN;
    const double f1 = std::isfinite(precision) && std::isfinite(recall) && precision + recall > 0
                          ? 2 * precision * recall / (precision + recall)
                          : kNaN;
    const double fpr = negative_channels > 0 ? static_cast<double>(fp_channels) /
                                                   static_cast<double>(negative_channels)
                                             : kNaN;
    double mean_latency = kNaN;
    double worst_latency = kNaN;
    if (!latencies.empty()) {
        double sum = 0.0;
        for (double l : latencies) {
            sum += l;
        }
        mean_latency = sum / static_cast<double>(latencies.size());
        worst_latency = *std::max_element(latencies.begin(), latencies.end());
    }
    double worst_recovery =
        recoveries.empty() ? kNaN : *std::max_element(recoveries.begin(), recoveries.end());

    // Console table.
    std::printf("%-4s %-8s %-28s %-6s %-5s %-4s %-4s %-4s %-10s %s\n", "run", "seed", "scenario",
                "chans", "found", "fp", "fn", "pass", "latency_s", "note");
    for (std::size_t i = 0; i < results.size(); ++i) {
        const RunResult& r = results[i];
        std::string chans;
        for (const auto& e : r.spec.expected) {
            chans += (chans.empty() ? "" : ",") + std::to_string(e.channel);
        }
        std::string lat;
        for (double l : r.detection_latency_s) {
            lat += (lat.empty() ? "" : ",") +
                   (std::isnan(l) ? std::string("miss") : json_double(l, 1));
        }
        std::printf("%-4zu %-8llu %-28s %-6s %-5u %-4u %-4u %-4s %-10s %s\n", i + 1,
                    static_cast<unsigned long long>(r.spec.seed), scenario_name(r.spec.scenario),
                    chans.empty() ? "-" : chans.c_str(), r.true_positives, r.false_positives,
                    r.false_negatives, r.passed ? "yes" : "NO", lat.empty() ? "-" : lat.c_str(),
                    r.note.c_str());
    }
    std::printf(
        "\nruns %d  passed %d  TP %llu  FP %llu  FN %llu  precision %s  recall %s  F1 %s  "
        "FPR %s  mean latency %s s  worst latency %s s  (wall %.1f s)\n",
        runs, passed, static_cast<unsigned long long>(tp), static_cast<unsigned long long>(fp),
        static_cast<unsigned long long>(fn), json_double(precision).c_str(),
        json_double(recall).c_str(), json_double(f1).c_str(), json_double(fpr, 4).c_str(),
        json_double(mean_latency, 2).c_str(), json_double(worst_latency, 2).c_str(), wall_s);

    if (!output_path.empty()) {
        std::ofstream out(output_path);
        const auto& d = detection.channels[5];
        out << "{\n  \"benchmark\": \"fault_detection\",\n"
            << "  \"kind\": \"accelerated_simulation\",\n"
            << "  \"note\": \"Simulated sensors on an accelerated timeline; not a physical "
               "hardware result.\",\n"
            << "  \"generatedAtUtc\": \"" << utc_now_iso() << "\",\n"
            << "  \"gitCommit\": \"" << git_sha << "\",\n"
            << "  \"compiler\": \"" << __VERSION__ << "\",\n"
#ifdef NDEBUG
            << "  \"buildType\": \"release\",\n"
#else
            << "  \"buildType\": \"debug\",\n"
#endif
            << "  \"seedSet\": \"" << seed_set << "\",\n"
            << "  \"runDurationSeconds\": " << kDurationS << ",\n"
            << "  \"samplingHz\": 10,\n"
            << "  \"detector\": {\"driftThresholdCelsius\": " << d.drift_threshold_celsius
            << ", \"recoveryThresholdCelsius\": " << d.recovery_threshold_celsius
            << ", \"detectionPersistenceFrames\": " << d.detection_persistence_frames
            << ", \"recoveryPersistenceFrames\": " << d.recovery_persistence_frames
            << ", \"baselineWarmupSeconds\": " << kWarmupS << "},\n"
            << "  \"summary\": {\"runs\": " << runs << ", \"passed\": " << passed
            << ", \"truePositives\": " << tp << ", \"falsePositives\": " << fp
            << ", \"falseNegatives\": " << fn << ", \"precision\": " << json_double(precision, 4)
            << ", \"recall\": " << json_double(recall, 4) << ", \"f1\": " << json_double(f1, 4)
            << ", \"falsePositiveRate\": " << json_double(fpr, 5)
            << ", \"detectionRate\": " << json_double(recall, 4)
            << ", \"meanDetectionLatencySeconds\": " << json_double(mean_latency)
            << ", \"worstDetectionLatencySeconds\": " << json_double(worst_latency)
            << ", \"worstRecoveryLatencySeconds\": " << json_double(worst_recovery) << "},\n"
            << "  \"runs\": [\n";
        for (std::size_t i = 0; i < results.size(); ++i) {
            const RunResult& r = results[i];
            out << "    {\"run\": " << i + 1 << ", \"seed\": " << r.spec.seed
                << ", \"scenario\": \"" << scenario_name(r.spec.scenario) << "\", \"expected\": \""
                << expected_behavior(r.spec.scenario) << "\", \"noiseStddevCelsius\": "
                << json_double(r.spec.scene.noise_stddev_celsius, 4)
                << ", \"expectedQualifyingFaults\": " << r.spec.expected.size()
                << ", \"injected\": [";
            for (std::size_t k = 0; k < r.spec.expected.size(); ++k) {
                const Expected& e = r.spec.expected[k];
                out << (k ? ", " : "") << "{\"channel\": " << int{e.channel} << ", \"type\": \""
                    << e.fault_type << "\", \"magnitudeCelsius\": " << json_double(e.magnitude)
                    << ", \"onsetSeconds\": " << json_double(e.onset_s, 1)
                    << ", \"thresholdCrossingSeconds\": " << json_double(e.crossing_s, 1)
                    << ", \"detectionLatencySeconds\": "
                    << (std::isnan(r.detection_latency_s[k])
                            ? "null"
                            : json_double(r.detection_latency_s[k], 1))
                    << ", \"recoveryLatencySeconds\": "
                    << (r.recovery_latency_s[k] < 0.0 ? "null"
                                                      : json_double(r.recovery_latency_s[k], 1))
                    << "}";
            }
            out << "], \"disturbedChannels\": [";
            bool first = true;
            for (std::uint8_t c : r.spec.disturbed) {
                out << (first ? "" : ", ") << int{c};
                first = false;
            }
            out << "], \"falsePositiveChannels\": [";
            for (std::size_t k = 0; k < r.false_positive_channel_ids.size(); ++k) {
                out << (k ? ", " : "") << int{r.false_positive_channel_ids[k]};
            }
            out << "], \"detectedFaults\": " << r.incidents.size()
                << ", \"truePositives\": " << r.true_positives
                << ", \"falsePositives\": " << r.false_positives
                << ", \"falseNegatives\": " << r.false_negatives
                << ", \"insufficientReferenceFrames\": " << r.insufficient_reference_frames
                << ", \"status\": \"" << (r.passed ? "pass" : "fail") << "\"}"
                << (i + 1 < results.size() ? "," : "") << "\n";
        }
        out << "  ]\n}\n";
    }
    return passed == runs ? 0 : 1;
}
