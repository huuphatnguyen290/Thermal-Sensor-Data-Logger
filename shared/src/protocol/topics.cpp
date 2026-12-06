#include "thermolog/protocol/topics.hpp"

#include <array>

#include "thermolog/protocol/identity.hpp"

namespace thermolog {
namespace {

constexpr std::array<TopicKind, 6> kAllKinds = {TopicKind::Samples, TopicKind::Status,
                                                TopicKind::Health,  TopicKind::Ack,
                                                TopicKind::Faults,  TopicKind::Config};

}  // namespace

const char* topic_suffix(TopicKind kind) {
    switch (kind) {
        case TopicKind::Samples:
            return "samples";
        case TopicKind::Status:
            return "status";
        case TopicKind::Health:
            return "health";
        case TopicKind::Ack:
            return "ack";
        case TopicKind::Faults:
            return "faults";
        case TopicKind::Config:
            return "config";
    }
    return "";
}

std::string make_topic(std::string_view device_id, TopicKind kind) {
    if (!is_valid_device_id(device_id)) {
        return {};
    }
    std::string topic(kTopicPrefix);
    topic.append(device_id);
    topic.push_back('/');
    topic.append(topic_suffix(kind));
    return topic;
}

std::string wildcard_topic(TopicKind kind) {
    std::string topic(kTopicPrefix);
    topic.append("+/");
    topic.append(topic_suffix(kind));
    return topic;
}

bool parse_topic(std::string_view topic, std::string& device_id, TopicKind& kind) {
    if (topic.substr(0, kTopicPrefix.size()) != kTopicPrefix) {
        return false;
    }
    topic.remove_prefix(kTopicPrefix.size());
    const auto slash = topic.find('/');
    if (slash == std::string_view::npos) {
        return false;
    }
    const std::string_view id = topic.substr(0, slash);
    const std::string_view suffix = topic.substr(slash + 1);
    if (!is_valid_device_id(id)) {
        return false;
    }
    for (const TopicKind candidate : kAllKinds) {
        if (suffix == topic_suffix(candidate)) {
            device_id.assign(id);
            kind = candidate;
            return true;
        }
    }
    return false;
}

}  // namespace thermolog
