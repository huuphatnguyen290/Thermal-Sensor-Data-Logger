#pragma once

#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace thermolog::backend::api {

// Streaming JSON builder. Separators are inserted automatically; the caller
// only has to balance begin/end calls. Non-finite doubles become null, and
// doubles use the shortest representation that round-trips.
class JsonWriter {
public:
    JsonWriter& begin_object() { return open('{'); }
    JsonWriter& end_object() { return close('}'); }
    JsonWriter& begin_array() { return open('['); }
    JsonWriter& end_array() { return close(']'); }

    JsonWriter& key(std::string_view name) {
        separator();
        append_string(name);
        out_ += ':';
        after_key_ = true;
        return *this;
    }

    JsonWriter& value(std::string_view text) {
        separator();
        append_string(text);
        return *this;
    }
    JsonWriter& value(const char* text) { return value(std::string_view(text)); }
    JsonWriter& value(const std::string& text) { return value(std::string_view(text)); }
    JsonWriter& value(bool b) {
        separator();
        out_ += b ? "true" : "false";
        return *this;
    }
    JsonWriter& value(std::int64_t n) {
        separator();
        out_ += std::to_string(n);
        return *this;
    }
    JsonWriter& value(int n) { return value(static_cast<std::int64_t>(n)); }
    JsonWriter& value(std::uint64_t n) {
        separator();
        out_ += std::to_string(n);
        return *this;
    }
    JsonWriter& value(double d) {
        separator();
        if (!std::isfinite(d)) {
            out_ += "null";
            return *this;
        }
        char buf[32];
        const auto r = std::to_chars(buf, buf + sizeof(buf), d);
        out_.append(buf, r.ptr);
        return *this;
    }
    JsonWriter& null() {
        separator();
        out_ += "null";
        return *this;
    }
    // Inserts an already-serialised JSON value verbatim (it must be valid).
    JsonWriter& raw(std::string_view json) {
        separator();
        out_ += json;
        return *this;
    }

    template <typename T>
    JsonWriter& field(std::string_view name, const T& v) {
        key(name);
        return value(v);
    }

    const std::string& str() const { return out_; }
    std::string take() { return std::move(out_); }

    static void escape_into(std::string& out, std::string_view text) {
        static constexpr char kHex[] = "0123456789abcdef";
        for (const char ch : text) {
            const auto c = static_cast<unsigned char>(ch);
            switch (c) {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (c < 0x20) {
                        out += "\\u00";
                        out += kHex[c >> 4];
                        out += kHex[c & 0xF];
                    } else {
                        out += ch;
                    }
            }
        }
    }

private:
    JsonWriter& open(char c) {
        separator();
        out_ += c;
        first_.push_back(true);
        return *this;
    }
    JsonWriter& close(char c) {
        out_ += c;
        first_.pop_back();
        return *this;
    }
    void separator() {
        if (after_key_) {
            after_key_ = false;
            return;
        }
        if (!first_.empty()) {
            if (!first_.back()) {
                out_ += ',';
            }
            first_.back() = false;
        }
    }
    void append_string(std::string_view text) {
        out_ += '"';
        escape_into(out_, text);
        out_ += '"';
    }

    std::string out_;
    std::vector<bool> first_;
    bool after_key_ = false;
};

}  // namespace thermolog::backend::api
