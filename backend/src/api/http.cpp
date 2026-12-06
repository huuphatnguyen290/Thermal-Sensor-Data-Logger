#include "thermolog/backend/api/http.hpp"

#include <algorithm>
#include <cctype>

namespace thermolog::backend::api {

namespace {

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

std::string lower(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string_view trim(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

bool is_token_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
           std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool parse_query(std::string_view text, HttpRequest& out) {
    while (!text.empty()) {
        const std::size_t amp = text.find('&');
        const std::string_view pair = text.substr(0, amp);
        text = amp == std::string_view::npos ? std::string_view{} : text.substr(amp + 1);
        if (pair.empty()) {
            continue;
        }
        const std::size_t eq = pair.find('=');
        auto key = percent_decode(pair.substr(0, eq), true);
        auto value = percent_decode(
            eq == std::string_view::npos ? std::string_view{} : pair.substr(eq + 1), true);
        if (!key || !value || key->empty()) {
            return false;
        }
        out.query.emplace(std::move(*key), std::move(*value));
    }
    return true;
}

}  // namespace

std::optional<std::string> HttpRequest::param(std::string_view key) const {
    const auto it = query.find(key);
    if (it == query.end()) {
        return std::nullopt;
    }
    return it->second;
}

const char* reason_phrase(int status) {
    switch (status) {
        case 200:
            return "OK";
        case 204:
            return "No Content";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 408:
            return "Request Timeout";
        case 413:
            return "Content Too Large";
        case 414:
            return "URI Too Long";
        case 431:
            return "Request Header Fields Too Large";
        case 500:
            return "Internal Server Error";
        case 503:
            return "Service Unavailable";
        case 505:
            return "HTTP Version Not Supported";
        default:
            return "Unknown";
    }
}

std::optional<std::string> percent_decode(std::string_view text, bool plus_is_space) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '%') {
            if (i + 2 >= text.size()) {
                return std::nullopt;
            }
            const int hi = hex_value(text[i + 1]);
            const int lo = hex_value(text[i + 2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) {
                return std::nullopt;
            }
            out.push_back(static_cast<char>(hi * 16 + lo));
            i += 2;
        } else if (c == '+' && plus_is_space) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

ParseResult parse_request(std::string_view data, std::size_t max_head_bytes, HttpRequest& out) {
    const std::size_t end = data.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        return data.size() > max_head_bytes ? ParseResult::TooLarge : ParseResult::Incomplete;
    }
    if (end + 4 > max_head_bytes) {
        return ParseResult::TooLarge;
    }
    std::string_view head = data.substr(0, end);
    const std::size_t line_end = head.find("\r\n");
    const std::string_view line = head.substr(0, line_end);
    head = line_end == std::string_view::npos ? std::string_view{} : head.substr(line_end + 2);

    // request-line = method SP request-target SP HTTP-version
    const std::size_t sp1 = line.find(' ');
    const std::size_t sp2 = sp1 == std::string_view::npos ? sp1 : line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
        line.find(' ', sp2 + 1) != std::string_view::npos) {
        return ParseResult::BadRequest;
    }
    const std::string_view method = line.substr(0, sp1);
    const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view version = line.substr(sp2 + 1);
    if (method.empty() || !std::all_of(method.begin(), method.end(), is_token_char)) {
        return ParseResult::BadRequest;
    }
    if (version != "HTTP/1.1" && version != "HTTP/1.0") {
        return version.substr(0, 5) == "HTTP/" ? ParseResult::BadVersion : ParseResult::BadRequest;
    }
    if (target.empty() || target.front() != '/') {
        return ParseResult::BadRequest;  // Origin form only.
    }
    for (const char c : target) {
        if (static_cast<unsigned char>(c) <= 0x20 || c == 0x7f) {
            return ParseResult::BadRequest;
        }
    }

    HttpRequest request;
    request.method = std::string(method);
    request.target = std::string(target);
    const std::size_t q = target.find('?');
    const std::string_view raw_path = target.substr(0, q);
    auto path = percent_decode(raw_path, false);
    if (!path) {
        return ParseResult::BadRequest;
    }
    request.path = std::move(*path);
    if (q != std::string_view::npos) {
        std::string_view query = target.substr(q + 1);
        const std::size_t hash = query.find('#');
        if (!parse_query(query.substr(0, hash), request)) {
            return ParseResult::BadRequest;
        }
    }

    while (!head.empty()) {
        const std::size_t eol = head.find("\r\n");
        const std::string_view field = head.substr(0, eol);
        head = eol == std::string_view::npos ? std::string_view{} : head.substr(eol + 2);
        const std::size_t colon = field.find(':');
        if (colon == std::string_view::npos || colon == 0) {
            return ParseResult::BadRequest;
        }
        const std::string_view name = field.substr(0, colon);
        if (!std::all_of(name.begin(), name.end(), is_token_char)) {
            return ParseResult::BadRequest;  // Also rejects obsolete line folding.
        }
        request.headers[lower(name)] = std::string(trim(field.substr(colon + 1)));
    }
    out = std::move(request);
    return ParseResult::Ok;
}

std::string serialize_response(const HttpResponse& response, bool include_body) {
    std::string out;
    out.reserve(256 + (include_body ? response.body.size() : 0));
    out += "HTTP/1.1 ";
    out += std::to_string(response.status);
    out += ' ';
    out += reason_phrase(response.status);
    out += "\r\nContent-Type: ";
    out += response.content_type;
    out += "\r\nContent-Length: ";
    out += std::to_string(response.body.size());
    out +=
        "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n";
    for (const auto& [name, value] : response.headers) {
        out += name;
        out += ": ";
        out += value;
        out += "\r\n";
    }
    out += "\r\n";
    if (include_body) {
        out += response.body;
    }
    return out;
}

}  // namespace thermolog::backend::api
