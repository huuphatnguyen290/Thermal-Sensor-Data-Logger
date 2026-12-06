#pragma once

// Minimal HTTP/1.1 message handling for the read-only monitoring API.
// Only what that API needs: GET/HEAD requests without bodies, one request
// per connection, responses with a known length.

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace thermolog::backend::api {

struct HttpRequest {
    std::string method;
    std::string target;  // As received, e.g. "/api/devices?limit=10".
    std::string path;    // Percent-decoded path without the query.
    // Decoded query parameters. A repeated key keeps every value in order.
    std::multimap<std::string, std::string, std::less<>> query;
    std::map<std::string, std::string, std::less<>> headers;  // Names lower-cased.

    // First value of a query parameter, if present.
    std::optional<std::string> param(std::string_view key) const;
};

struct HttpResponse {
    int status = 200;
    std::string content_type = "application/json";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
};

const char* reason_phrase(int status);

// Decodes %XX escapes (and '+' as space when `plus_is_space`). Returns
// nothing for malformed escapes or an encoded NUL.
std::optional<std::string> percent_decode(std::string_view text, bool plus_is_space);

enum class ParseResult {
    Ok,
    Incomplete,     // Need more bytes: the header block has not ended yet.
    BadRequest,     // Malformed request line, header or escape.
    TooLarge,       // Header block over the limit.
    BadVersion,     // Not HTTP/1.0 or HTTP/1.1.
};

// Parses the request head (request line and headers) from `data`. Bodies are
// not supported: the API only serves GET and HEAD.
ParseResult parse_request(std::string_view data, std::size_t max_head_bytes, HttpRequest& out);

// Serialises a response. For HEAD requests pass `include_body = false`; the
// Content-Length still describes the body that GET would return.
std::string serialize_response(const HttpResponse& response, bool include_body);

}  // namespace thermolog::backend::api
