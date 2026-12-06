#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace thermolog {

// Small DOM-style JSON reader for configuration files (calibration tables,
// sensor adjacency maps, simulator scenarios). It is not used on any
// timing-sensitive path. Numbers are stored as double; integers are exact up
// to 2^53. Error reporting uses return values so it can be compiled without
// exceptions under ESP-IDF.
class JsonValue {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    using Array = std::vector<JsonValue>;
    using Object = std::map<std::string, JsonValue, std::less<>>;

    JsonValue() = default;
    static JsonValue make_bool(bool value);
    static JsonValue make_number(double value);
    static JsonValue make_string(std::string value);
    static JsonValue make_array(Array values);
    static JsonValue make_object(Object members);

    Type type() const { return type_; }
    bool is_null() const { return type_ == Type::Null; }
    bool is_bool() const { return type_ == Type::Bool; }
    bool is_number() const { return type_ == Type::Number; }
    bool is_string() const { return type_ == Type::String; }
    bool is_array() const { return type_ == Type::Array; }
    bool is_object() const { return type_ == Type::Object; }

    bool as_bool(bool fallback = false) const { return is_bool() ? bool_ : fallback; }
    double as_number(double fallback = 0.0) const { return is_number() ? number_ : fallback; }
    const std::string& as_string() const;
    const Array& as_array() const;
    const Object& as_object() const;

    // Member lookup; returns nullptr when absent or when this is not an object.
    const JsonValue* find(std::string_view key) const;

    // Typed member access with fallback. get_int also rejects non-integral
    // numbers by returning the fallback and setting *ok to false (if given).
    double get_number(std::string_view key, double fallback) const;
    std::int64_t get_int(std::string_view key, std::int64_t fallback, bool* ok = nullptr) const;
    bool get_bool(std::string_view key, bool fallback) const;
    std::string get_string(std::string_view key, std::string_view fallback) const;

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0.0;
    std::shared_ptr<const std::string> string_;
    std::shared_ptr<const Array> array_;
    std::shared_ptr<const Object> object_;
};

struct JsonParseError {
    bool failed = false;
    std::size_t offset = 0;
    std::string message;
};

// Parses a complete JSON document. On failure returns a Null value and fills
// `error`. Nesting depth is limited to guard the stack on small targets.
JsonValue parse_json(std::string_view text, JsonParseError& error);

inline constexpr int kMaxJsonDepth = 32;

}  // namespace thermolog
