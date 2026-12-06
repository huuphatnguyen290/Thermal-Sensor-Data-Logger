#include "health_report.hpp"

#include <cinttypes>
#include <cstdio>

#include "thermolog/protocol/frame.hpp"
#include "thermolog/protocol/frame_json.hpp"
#include "thermolog/protocol/identity.hpp"

#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"

namespace thermolog::fw {

namespace {

class Json {
public:
    void open(const char* key = nullptr) {
        comma();
        if (key != nullptr) {
            name(key);
        }
        out_ += '{';
        first_ = true;
    }
    void close() {
        out_ += '}';
        first_ = false;
    }
    void str(const char* key, const char* value) {
        comma();
        name(key);
        append_json_string(out_, value);
    }
    void boolean(const char* key, bool value) {
        comma();
        name(key);
        out_ += value ? "true" : "false";
    }
    void num(const char* key, std::int64_t value) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%" PRId64, value);
        raw(key, buf);
    }
    void unum(const char* key, std::uint64_t value) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%" PRIu64, value);
        raw(key, buf);
    }
    void real(const char* key, double value) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.3f", value);
        raw(key, buf);
    }
    void null(const char* key) { raw(key, "null"); }
    std::string take() { return std::move(out_); }

private:
    void comma() {
        if (!first_) {
            out_ += ',';
        }
        first_ = false;
    }
    void name(const char* key) {
        append_json_string(out_, key);
        out_ += ':';
    }
    void raw(const char* key, const char* text) {
        comma();
        name(key);
        out_ += text;
    }

    std::string out_;
    bool first_ = true;
};

}  // namespace

std::string build_health_json(const HealthInputs& in) {
    char boot[kBootIdTextLength + 1];
    format_boot_id(in.boot_id, boot);
    const DevicePipelineStats& s = in.pipeline;
    Json j;
    j.open();
    j.str("deviceId", in.device_id);
    j.str("bootId", boot);
    j.boolean("simulated", in.simulated);
    j.boolean("accelerated", false);
    j.str("driver", in.driver);
    j.str("firmwareVersion", in.firmware_version);
    if (in.utc_us == kUtcUnknown) {
        j.null("timestampUs");
    } else {
        j.num("timestampUs", in.utc_us);
    }
    j.num("uptimeUs", esp_timer_get_time());
    j.str("resetReason", std::to_string(static_cast<int>(esp_reset_reason())).c_str());

    j.open("clock");
    j.boolean("synchronized", in.clock_synchronized);
    j.real("driftPpm", in.clock_drift_ppm);
    j.close();

    j.open("acquisition");
    j.unum("slots", s.slots_acquired);
    j.unum("skipped", s.slots_skipped);
    j.unum("late", s.late_frames);
    j.unum("lastSequence", s.last_sequence);
    j.unum("queueOverflows", s.ring_overflows);
    j.unum("queueHighWater", s.ring_high_water);
    j.unum("timerAlarms", in.timer_alarms);
    j.num("maxWakeLatencyUs", in.max_wake_latency_us);
    j.num("meanWakeLatencyUs", in.mean_wake_latency_us);
    j.close();

    if (in.adc_present) {
        j.open("adc");
        j.unum("conversions", in.adc_conversions);
        j.unum("missedDrdy", in.adc_missed_drdy);
        j.unum("crcErrors", in.adc_crc_errors);
        j.unum("spiErrors", in.adc_spi_errors);
        j.unum("coldJunctionErrors", in.cold_junction_errors);
        j.close();
    }

    j.open("storage");
    j.str("medium", in.storage_medium);
    j.unum("capacityBytes", s.journal.capacity_bytes);
    j.unum("usedBytes", s.journal.used_bytes);
    j.unum("freeBytes", in.storage_free_bytes);
    j.unum("segments", s.journal.segments);
    j.unum("framesJournaled", s.frames_journaled);
    j.unum("framesRejected", s.frames_rejected_by_journal);
    j.unum("pendingSequences", s.pending.pending_sequences);
    j.unum("ioErrors", s.journal.io_errors);
    j.close();

    j.open("uplink");
    j.boolean("connected", in.mqtt_connected);
    j.unum("connectAttempts", in.mqtt_connects);
    j.unum("disconnects", in.mqtt_disconnects);
    j.unum("enqueueRefused", in.mqtt_enqueue_refused);
    j.unum("ackDecodeErrors", in.mqtt_ack_decode_errors);
    j.unum("batchesPublished", s.replay.batches_published);
    j.unum("framesPublished", s.replay.frames_published);
    j.unum("republishedRecords", s.replay.republished_records);
    j.unum("ackTimeouts", s.replay.ack_timeouts);
    j.num("lastAckLatencyUs", s.replay.last_ack_latency_us);
    j.num("maxAckLatencyUs", s.replay.max_ack_latency_us);
    j.close();

    j.open("wifi");
    j.boolean("connected", in.wifi_connected);
    j.num("rssi", in.wifi_rssi);
    j.unum("attempts", in.wifi_attempts);
    j.unum("disconnects", in.wifi_disconnects);
    j.close();

    j.open("memory");
    j.unum("freeHeap", heap_caps_get_free_size(MALLOC_CAP_DEFAULT));
    j.unum("minFreeHeap", heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT));
    j.unum("largestFreeBlock", heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    j.close();

    j.open("stackFreeBytes");
    for (std::size_t i = 0; i < in.task_count; ++i) {
        j.unum(in.tasks[i].name, in.tasks[i].free_stack_bytes);
    }
    j.close();
    j.close();
    return j.take();
}

}  // namespace thermolog::fw
