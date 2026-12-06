// thermolog-ingest-bench: measures the ingestion pipeline's SQLite path
// in-process (no MQTT), so the numbers isolate decode + transaction +
// acknowledgment cost on the machine the benchmark runs on.
//
// Two measurements per configuration (transaction size x synchronous mode):
//   throughput  every batch submitted as fast as the queue accepts it
//   latency     one batch at a time: submit, wait for its ack (the
//               commit-to-ack round trip a device sees, minus MQTT)
//
// Output: one JSON document. Nothing here asserts a performance target.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "thermolog/backend/ingestion_pipeline.hpp"
#include "thermolog/backend/log.hpp"
#include "thermolog/protocol/batch_codec.hpp"
#include "thermolog/protocol/record_codec.hpp"

namespace {

using namespace thermolog;
using namespace thermolog::backend;
using Clock = std::chrono::steady_clock;

class WaitableAcks final : public IAckPublisher {
public:
    bool publish_ack(const std::string& /*device*/, const AckMessage& /*ack*/) override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++count_;
        cv_.notify_all();
        return true;
    }
    std::uint64_t count() {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_;
    }
    bool wait_for(std::uint64_t n, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_for(lock, timeout, [&] { return count_ >= n; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::uint64_t count_ = 0;
};

AcquisitionFrame make_frame(std::uint64_t seq) {
    AcquisitionFrame f;
    f.sequence = seq;
    f.scheduled_monotonic_us = static_cast<std::int64_t>(seq) * 100'000;
    f.acquired_monotonic_us = f.scheduled_monotonic_us + 150;
    f.utc_timestamp_us = 1'796'000'000'000'000 + f.acquired_monotonic_us;
    f.timestamp_uncertainty_us = 1000;
    f.clock_status = ClockSyncStatus::SntpSynchronized;
    f.flags = frame_flags::kSimulated;
    f.cold_junction_mc = 24'000;
    for (std::size_t ch = 0; ch < kChannelCount; ++ch) {
        f.temperatures_mc[ch] = 20'000 + static_cast<std::int32_t>(ch * 250 + seq % 97);
        f.status[ch] = SensorStatus::Valid;
    }
    return f;
}

struct Payload {
    std::string device;
    std::vector<std::uint8_t> bytes;
};

// `devices` interleaved, each sending `frames_per_device` frames in batches.
std::vector<Payload> make_payloads(int devices, std::uint64_t frames_per_device,
                                   std::uint64_t batch_frames, std::uint64_t boot_salt) {
    std::vector<Payload> out;
    for (std::uint64_t first = 0; first < frames_per_device; first += batch_frames) {
        const std::uint64_t n = std::min(batch_frames, frames_per_device - first);
        for (int d = 0; d < devices; ++d) {
            Payload p;
            p.device = "bench-" + std::to_string(d);
            p.bytes.resize(batch_overhead(p.device.size()) + n * kMaxRecordSize);
            BatchEncoder enc(p.bytes.data(), p.bytes.size(), p.device, boot_salt + 1);
            for (std::uint64_t s = first; s < first + n; ++s) {
                enc.add(Record::of(make_frame(s)));
            }
            p.bytes.resize(enc.finish());
            out.push_back(std::move(p));
        }
    }
    return out;
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    const auto idx = static_cast<std::size_t>(p * static_cast<double>(v.size() - 1) + 0.5);
    return v[std::min(idx, v.size() - 1)];
}

struct Result {
    std::size_t tx_size = 0;
    bool sync_full = true;
    std::uint64_t frames = 0;
    double seconds = 0.0;
    std::uint64_t transactions = 0;
    std::int64_t max_tx_us = 0;
    std::size_t queue_high_water = 0;
    std::vector<double> latency_ms;
    bool ok = true;
};

Result run(const std::string& dir, std::size_t tx_size, bool sync_full, int devices,
           std::uint64_t frames_per_device, std::uint64_t batch_frames, int latency_samples) {
    Result r;
    r.tx_size = tx_size;
    r.sync_full = sync_full;
    const std::string db = dir + "/ingest-" + std::to_string(tx_size) +
                           (sync_full ? "-full" : "-normal") + ".db";
    for (const char* suffix : {"", "-wal", "-shm"}) {
        std::filesystem::remove(db + suffix);
    }
    IngestionConfig config;
    config.database_path = db;
    config.database.synchronous_full = sync_full;
    config.max_messages_per_transaction = tx_size;
    config.gather_window = std::chrono::milliseconds(2);
    config.queue_capacity = 4096;
    config.fault_detection = false;  // Measure storage only.

    // Throughput: offer everything as fast as the queue takes it.
    {
        WaitableAcks acks;
        IngestionPipeline pipeline(config, acks);
        pipeline.start();
        const auto payloads = make_payloads(devices, frames_per_device, batch_frames, 0);
        const auto t0 = Clock::now();
        for (const Payload& p : payloads) {
            while (!pipeline.submit(p.device, p.bytes)) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        pipeline.stop();  // Drains and commits everything queued.
        r.seconds = std::chrono::duration<double>(Clock::now() - t0).count();
        const auto& m = pipeline.metrics();
        r.frames = m.frames_inserted.load();
        r.transactions = m.transactions.load();
        r.max_tx_us = m.max_transaction_us.load();
        r.queue_high_water = pipeline.queue_high_water();
        r.ok = r.frames == static_cast<std::uint64_t>(devices) * frames_per_device &&
               m.transaction_failures.load() == 0;
    }
    // Latency: one batch in flight at a time, new boots so every frame is new.
    {
        config.gather_window = std::chrono::milliseconds(0);
        WaitableAcks acks;
        IngestionPipeline pipeline(config, acks);
        pipeline.start();
        const auto payloads = make_payloads(1, batch_frames * static_cast<std::uint64_t>(latency_samples),
                                            batch_frames, 1000);
        for (const Payload& p : payloads) {
            const std::uint64_t before = acks.count();
            const auto t0 = Clock::now();
            pipeline.submit(p.device, p.bytes);
            if (!acks.wait_for(before + 1, std::chrono::seconds(10))) {
                r.ok = false;
                break;
            }
            r.latency_ms.push_back(
                std::chrono::duration<double, std::milli>(Clock::now() - t0).count());
        }
        pipeline.stop();
    }
    return r;
}

std::vector<std::size_t> parse_sizes(const std::string& text) {
    std::vector<std::size_t> out;
    std::stringstream in(text);
    std::string item;
    while (std::getline(in, item, ',')) {
        out.push_back(static_cast<std::size_t>(std::stoul(item)));
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    set_log_level(LogLevel::Error);
    std::string dir = "/tmp/thermolog-ingest-bench";
    std::string output;
    std::string git_sha = "unknown";
    std::string build_type = "unknown";
    std::vector<std::size_t> tx_sizes = {1, 4, 16, 64};
    int devices = 4;
    std::uint64_t frames_per_device = 18'000;  // 30 min of data per device at 10 Hz.
    std::uint64_t batch_frames = 50;
    int latency_samples = 200;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::cerr << arg << " needs a value\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--dir") {
            dir = value();
        } else if (arg == "--output") {
            output = value();
        } else if (arg == "--git-sha") {
            git_sha = value();
        } else if (arg == "--build-type") {
            build_type = value();
        } else if (arg == "--tx-sizes") {
            tx_sizes = parse_sizes(value());
        } else if (arg == "--devices") {
            devices = std::stoi(value());
        } else if (arg == "--frames-per-device") {
            frames_per_device = std::stoull(value());
        } else if (arg == "--latency-samples") {
            latency_samples = std::stoi(value());
        } else {
            std::cerr << "usage: thermolog-ingest-bench [--dir D] [--output F] [--git-sha S]\n"
                         "       [--build-type T] [--tx-sizes 1,4,16,64] [--devices N]\n"
                         "       [--frames-per-device N] [--latency-samples N]\n";
            return 2;
        }
    }
    std::filesystem::create_directories(dir);

    std::vector<Result> results;
    for (const bool full : {true, false}) {
        for (const std::size_t tx : tx_sizes) {
            std::cerr << "tx_size=" << tx << " synchronous=" << (full ? "FULL" : "NORMAL")
                      << " ..." << std::flush;
            results.push_back(
                run(dir, tx, full, devices, frames_per_device, batch_frames, latency_samples));
            const Result& r = results.back();
            std::cerr << " " << static_cast<long long>(static_cast<double>(r.frames) / r.seconds)
                      << " frames/s, p50 ack " << percentile(r.latency_ms, 0.5) << " ms\n";
        }
    }

    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&t));
    std::ostringstream json;
    json << "{\n  \"benchmark\": \"ingestion_sqlite\",\n"
         << "  \"kind\": \"host_measurement\",\n"
         << "  \"note\": \"In-process ingestion pipeline (decode, SQLite transaction, ack) on the "
            "benchmark host; no MQTT. Synthetic simulated frames.\",\n"
         << "  \"generatedAtUtc\": \"" << stamp << "\",\n"
         << "  \"gitCommit\": \"" << git_sha << "\",\n"
         << "  \"compiler\": \"" << __VERSION__ << "\",\n"
         << "  \"buildType\": \"" << build_type << "\",\n"
         << "  \"databaseDirectory\": \"" << dir << "\",\n"
         << "  \"workload\": {\"devices\": " << devices
         << ", \"framesPerDevice\": " << frames_per_device
         << ", \"framesPerBatch\": " << batch_frames << ", \"channelsPerFrame\": 16"
         << ", \"latencySamples\": " << latency_samples << "},\n  \"results\": [\n";
    bool all_ok = true;
    for (std::size_t i = 0; i < results.size(); ++i) {
        const Result& r = results[i];
        all_ok = all_ok && r.ok;
        const double fps = static_cast<double>(r.frames) / r.seconds;
        char line[768];
        std::snprintf(
            line, sizeof(line),
            "    {\"maxMessagesPerTransaction\": %zu, \"synchronous\": \"%s\", "
            "\"framesCommitted\": %llu, \"seconds\": %.3f, \"framesPerSecond\": %.0f, "
            "\"measurementsPerSecond\": %.0f, \"transactions\": %llu, "
            "\"meanBatchesPerTransaction\": %.2f, \"maxTransactionMs\": %.3f, "
            "\"queueHighWater\": %zu, \"singleBatchAckMs\": {\"p50\": %.3f, \"p95\": %.3f, "
            "\"p99\": %.3f, \"max\": %.3f}, \"status\": \"%s\"}%s\n",
            r.tx_size, r.sync_full ? "FULL" : "NORMAL", static_cast<unsigned long long>(r.frames),
            r.seconds, fps, fps * 16.0, static_cast<unsigned long long>(r.transactions),
            r.transactions > 0
                ? static_cast<double>(r.frames) / static_cast<double>(batch_frames) /
                      static_cast<double>(r.transactions)
                : 0.0,
            static_cast<double>(r.max_tx_us) / 1000.0, r.queue_high_water,
            percentile(r.latency_ms, 0.5), percentile(r.latency_ms, 0.95),
            percentile(r.latency_ms, 0.99), percentile(r.latency_ms, 1.0),
            r.ok ? "pass" : "fail", i + 1 < results.size() ? "," : "");
        json << line;
    }
    json << "  ],\n  \"status\": \"" << (all_ok ? "pass" : "fail") << "\"\n}\n";
    if (output.empty()) {
        std::cout << json.str();
    } else {
        std::ofstream(output) << json.str();
    }
    return all_ok ? 0 : 1;
}
