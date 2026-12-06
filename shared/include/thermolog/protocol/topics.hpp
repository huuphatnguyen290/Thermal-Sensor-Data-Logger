#pragma once

#include <string>
#include <string_view>

namespace thermolog {

// Versioned MQTT topic tree:
//   thermolog/v1/devices/{deviceId}/{samples|status|health|ack|faults|config}
enum class TopicKind {
    Samples,  // Device -> backend, binary batches (QoS 1, not retained).
    Status,   // Device -> backend, online/offline (retained, also the LWT).
    Health,   // Device -> backend, periodic diagnostics JSON (QoS 0).
    Ack,      // Backend -> device, binary cumulative acknowledgments (QoS 1).
    Faults,   // Backend -> subscribers, fault transitions JSON (QoS 1).
    Config,   // Operator -> device, configuration JSON (retained).
};

inline constexpr std::string_view kTopicPrefix = "thermolog/v1/devices/";

const char* topic_suffix(TopicKind kind);

// Returns an empty string if device_id is not a valid device identifier.
std::string make_topic(std::string_view device_id, TopicKind kind);

// Subscription filter matching `kind` for every device, e.g.
// "thermolog/v1/devices/+/samples".
std::string wildcard_topic(TopicKind kind);

// Parses a concrete topic; returns false for anything outside the tree.
bool parse_topic(std::string_view topic, std::string& device_id, TopicKind& kind);

}  // namespace thermolog
