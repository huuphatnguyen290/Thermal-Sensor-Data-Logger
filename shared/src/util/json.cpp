#include "thermolog/util/json.hpp"

#include <cmath>
#include <cstdlib>

namespace thermolog {

JsonValue JsonValue::make_bool(bool value) {
    JsonValue v;
    v.type_ = Type::Bool;
    v.bool_ = value;
    return v;
}

JsonValue JsonValue::make_number(double value) {
    JsonValue v;
    v.type_ = Type::Number;
    v.number_ = value;
    return v;
}

JsonValue JsonValue::make_string(std::string value) {
    JsonValue v;
    v.type_ = Type::String;
    v.string_ = std::make_shared<const std::string>(std::move(value));
    return v;
}

JsonValue JsonValue::make_array(Array values) {
    JsonValue v;
    v.type_ = Type::Array;
    v.array_ = std::make_shared<const Array>(std::move(values));
    return v;
}

JsonValue JsonValue::make_object(Object members) {
    JsonValue v;
    v.type_ = Type::Object;
    v.object_ = std::make_shared<const Object>(std::move(members));
    return v;
}

const std::string& JsonValue::as_string() const {
    static const std::string kEmpty;
    return is_string() ? *string_ : kEmpty;
}

const JsonValue::Array& JsonValue::as_array() const {
    static const Array kEmpty;
    return is_array() ? *array_ : kEmpty;
}

const JsonValue::Object& JsonValue::as_object() const {
    static const Object kEmpty;
    return is_object() ? *object_ : kEmpty;
}

const JsonValue* JsonValue::find(std::string_view key) const {
    if (!is_object()) {
        return nullptr;
    }
    const auto it = object_->find(key);
    return it == object_->end() ? nullptr : &it->second;
}

double JsonValue::get_number(std::string_view key, double fallback) const {
    const JsonValue* v = find(key);
    return v != nullptr && v->is_number() ? v->number_ : fallback;
}

std::int64_t JsonValue::get_int(std::string_view key, std::int64_t fallback, bool* ok) const {
    const JsonValue* v = find(key);
    if (v == nullptr) {
        return fallback;
    }
    const double n = v->as_number(std::nan(""));
    if (!v->is_number() || std::floor(n) != n || std::fabs(n) > 9007199254740992.0) {
        if (ok != nullptr) {
            *ok = false;
        }
        return fallback;
    }
    return static_cast<std::int64_t>(n);
}

bool JsonValue::get_bool(std::string_view key, bool fallback) const {
    const JsonValue* v = find(key);
    return v != nullptr && v->is_bool() ? v->bool_ : fallback;
}

std::string JsonValue::get_string(std::string_view key, std::string_view fallback) const {
    const JsonValue* v = find(key);
    return v != nullptr && v->is_string() ? *v->string_ : std::string(fallback);
}

namespace {

class Parser {
public:
    Parser(std::string_view text, JsonParseError& error) : text_(text), error_(error) {}

    JsonValue parse_document() {
        skip_whitespace();
        JsonValue value = parse_value(0);
        if (error_.failed) {
            return {};
        }
        skip_whitespace();
        if (pos_ != text_.size()) {
            fail("trailing characters after document");
            return {};
        }
        return value;
    }

private:
    void fail(const char* message) {
        if (!error_.failed) {
            error_.failed = true;
            error_.offset = pos_;
            error_.message = message;
        }
    }

    bool at_end() const { return pos_ >= text_.size(); }
    char peek() const { return at_end() ? '\0' : text_[pos_]; }

    void skip_whitespace() {
        while (!at_end()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                break;
            }
            ++pos_;
        }
    }

    bool consume_literal(std::string_view literal) {
        if (text_.substr(pos_, literal.size()) == literal) {
            pos_ += literal.size();
            return true;
        }
        return false;
    }

    JsonValue parse_value(int depth) {
        if (depth > kMaxJsonDepth) {
            fail("nesting too deep");
            return {};
        }
        switch (peek()) {
            case '{':
                return parse_object(depth);
            case '[':
                return parse_array(depth);
            case '"': {
                std::string s;
                if (!parse_string(s)) {
                    return {};
                }
                return JsonValue::make_string(std::move(s));
            }
            case 't':
                if (consume_literal("true")) {
                    return JsonValue::make_bool(true);
                }
                break;
            case 'f':
                if (consume_literal("false")) {
                    return JsonValue::make_bool(false);
                }
                break;
            case 'n':
                if (consume_literal("null")) {
                    return {};
                }
                break;
            default:
                if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
                    return parse_number();
                }
        }
        fail("unexpected character");
        return {};
    }

    JsonValue parse_object(int depth) {
        ++pos_;  // '{'
        JsonValue::Object members;
        skip_whitespace();
        if (peek() == '}') {
            ++pos_;
            return JsonValue::make_object(std::move(members));
        }
        while (true) {
            skip_whitespace();
            if (peek() != '"') {
                fail("expected object key");
                return {};
            }
            std::string key;
            if (!parse_string(key)) {
                return {};
            }
            skip_whitespace();
            if (peek() != ':') {
                fail("expected ':'");
                return {};
            }
            ++pos_;
            skip_whitespace();
            JsonValue value = parse_value(depth + 1);
            if (error_.failed) {
                return {};
            }
            if (members.find(key) != members.end()) {
                fail("duplicate object key");
                return {};
            }
            members.emplace(std::move(key), std::move(value));
            skip_whitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                return JsonValue::make_object(std::move(members));
            }
            fail("expected ',' or '}'");
            return {};
        }
    }

    JsonValue parse_array(int depth) {
        ++pos_;  // '['
        JsonValue::Array values;
        skip_whitespace();
        if (peek() == ']') {
            ++pos_;
            return JsonValue::make_array(std::move(values));
        }
        while (true) {
            skip_whitespace();
            values.push_back(parse_value(depth + 1));
            if (error_.failed) {
                return {};
            }
            skip_whitespace();
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                return JsonValue::make_array(std::move(values));
            }
            fail("expected ',' or ']'");
            return {};
        }
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(std::uint32_t& out) {
        if (text_.size() - pos_ < 4) {
            fail("truncated \\u escape");
            return false;
        }
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9') {
                value |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                value |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                value |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                fail("invalid \\u escape");
                return false;
            }
        }
        out = value;
        return true;
    }

    bool parse_string(std::string& out) {
        ++pos_;  // opening quote
        while (true) {
            if (at_end()) {
                fail("unterminated string");
                return false;
            }
            const char c = text_[pos_++];
            if (c == '"') {
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                fail("control character in string");
                return false;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (at_end()) {
                fail("unterminated escape");
                return false;
            }
            const char e = text_[pos_++];
            switch (e) {
                case '"':
                case '\\':
                case '/':
                    out.push_back(e);
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!parse_hex4(cp)) {
                        return false;
                    }
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        std::uint32_t low = 0;
                        if (!consume_literal("\\u") || !parse_hex4(low) || low < 0xDC00 ||
                            low > 0xDFFF) {
                            fail("invalid surrogate pair");
                            return false;
                        }
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        fail("unpaired low surrogate");
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    fail("invalid escape");
                    return false;
            }
        }
    }

    JsonValue parse_number() {
        const std::size_t start = pos_;
        if (peek() == '-') {
            ++pos_;
        }
        if (peek() == '0') {
            ++pos_;
        } else if (peek() >= '1' && peek() <= '9') {
            while (peek() >= '0' && peek() <= '9') {
                ++pos_;
            }
        } else {
            fail("invalid number");
            return {};
        }
        if (peek() == '.') {
            ++pos_;
            if (!(peek() >= '0' && peek() <= '9')) {
                fail("invalid fraction");
                return {};
            }
            while (peek() >= '0' && peek() <= '9') {
                ++pos_;
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            ++pos_;
            if (peek() == '+' || peek() == '-') {
                ++pos_;
            }
            if (!(peek() >= '0' && peek() <= '9')) {
                fail("invalid exponent");
                return {};
            }
            while (peek() >= '0' && peek() <= '9') {
                ++pos_;
            }
        }
        // strtod needs a NUL-terminated buffer; numbers are short.
        const std::string token(text_.substr(start, pos_ - start));
        char* end = nullptr;
        const double value = std::strtod(token.c_str(), &end);
        if (end != token.c_str() + token.size() || !std::isfinite(value)) {
            fail("number out of range");
            return {};
        }
        return JsonValue::make_number(value);
    }

    std::string_view text_;
    JsonParseError& error_;
    std::size_t pos_ = 0;
};

}  // namespace

JsonValue parse_json(std::string_view text, JsonParseError& error) {
    error = JsonParseError{};
    Parser parser(text, error);
    return parser.parse_document();
}

}  // namespace thermolog
