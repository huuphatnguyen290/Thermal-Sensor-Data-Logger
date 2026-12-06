#include "thermolog/backend/api/http.hpp"

#include <gtest/gtest.h>

#include "thermolog/backend/api/json_writer.hpp"

namespace thermolog::backend::api {
namespace {

constexpr std::size_t kLimit = 8192;

TEST(HttpParse, ParsesRequestLineQueryAndHeaders) {
    HttpRequest r;
    ASSERT_EQ(parse_request("GET /api/devices/dev%2D1/measurements?channels=1,2&format=csv&"
                            "x=a+b%20c HTTP/1.1\r\nHost: localhost\r\nAccept:  text/csv \r\n\r\n",
                            kLimit, r),
              ParseResult::Ok);
    EXPECT_EQ(r.method, "GET");
    EXPECT_EQ(r.path, "/api/devices/dev-1/measurements");
    EXPECT_EQ(r.param("channels"), "1,2");
    EXPECT_EQ(r.param("format"), "csv");
    EXPECT_EQ(r.param("x"), "a b c");
    EXPECT_FALSE(r.param("missing").has_value());
    EXPECT_EQ(r.headers.at("host"), "localhost");
    EXPECT_EQ(r.headers.at("accept"), "text/csv");
}

TEST(HttpParse, KeepsRepeatedParametersInOrder) {
    HttpRequest r;
    ASSERT_EQ(parse_request("GET /x?a=1&a=2&&b HTTP/1.0\r\n\r\n", kLimit, r), ParseResult::Ok);
    EXPECT_EQ(r.query.count("a"), 2U);
    EXPECT_EQ(r.param("a"), "1");
    EXPECT_EQ(r.param("b"), "");
}

TEST(HttpParse, WaitsForTheEndOfTheHeaderBlock) {
    HttpRequest r;
    EXPECT_EQ(parse_request("GET / HTTP/1.1\r\nHost: x\r\n", kLimit, r), ParseResult::Incomplete);
    EXPECT_EQ(parse_request(std::string(kLimit + 1, 'a'), kLimit, r), ParseResult::TooLarge);
}

TEST(HttpParse, RejectsMalformedRequests) {
    HttpRequest r;
    for (const char* bad : {
             "GET\r\n\r\n",
             "GET  / HTTP/1.1\r\n\r\n",
             "GET / HTTP/1.1 extra\r\n\r\n",
             "GET http://host/ HTTP/1.1\r\n\r\n",
             "GET /a%2 HTTP/1.1\r\n\r\n",
             "GET /a%00b HTTP/1.1\r\n\r\n",
             "GET /?x=%zz HTTP/1.1\r\n\r\n",
             "GET / HTTP/1.1\r\nNoColon\r\n\r\n",
             "GET / HTTP/1.1\r\n folded: value\r\n\r\n",
             "G(T / HTTP/1.1\r\n\r\n",
             "GET / FTP/1.0\r\n\r\n",
         }) {
        EXPECT_EQ(parse_request(bad, kLimit, r), ParseResult::BadRequest) << bad;
    }
    EXPECT_EQ(parse_request("GET / HTTP/2.0\r\n\r\n", kLimit, r), ParseResult::BadVersion);
}

TEST(HttpParse, PercentDecoding) {
    EXPECT_EQ(percent_decode("a%41%62+c", true), "aAb c");
    EXPECT_EQ(percent_decode("a+b", false), "a+b");
    EXPECT_FALSE(percent_decode("%4", true).has_value());
    EXPECT_FALSE(percent_decode("%", true).has_value());
    EXPECT_FALSE(percent_decode("%g1", true).has_value());
}

TEST(HttpSerialize, WritesStatusHeadersAndLength) {
    HttpResponse resp;
    resp.status = 404;
    resp.body = R"({"error":1})";
    resp.headers.emplace_back("X-Test", "yes");
    const std::string full = serialize_response(resp, true);
    EXPECT_EQ(full.rfind("HTTP/1.1 404 Not Found\r\n", 0), 0U);
    EXPECT_NE(full.find("Content-Length: 11\r\n"), std::string::npos);
    EXPECT_NE(full.find("X-Test: yes\r\n"), std::string::npos);
    EXPECT_EQ(full.substr(full.size() - 11), resp.body);
    const std::string head = serialize_response(resp, false);
    EXPECT_NE(head.find("Content-Length: 11\r\n"), std::string::npos);
    EXPECT_EQ(head.substr(head.size() - 4), "\r\n\r\n");
}

TEST(JsonWriterTest, NestsAndSeparates) {
    JsonWriter w;
    w.begin_object()
        .field("s", "a\"b\\c\n\x01")
        .field("i", std::int64_t{-3})
        .field("d", 21.5)
        .field("nan", std::nan(""))
        .field("t", true);
    w.key("arr").begin_array().value(1).value(2).begin_object().end_object().end_array();
    w.key("raw").raw(R"({"x":[1]})");
    w.key("n").null();
    w.end_object();
    EXPECT_EQ(w.str(),
              R"({"s":"a\"b\\c\n\u0001","i":-3,"d":21.5,"nan":null,"t":true,)"
              R"("arr":[1,2,{}],"raw":{"x":[1]},"n":null})");
}

TEST(JsonWriterTest, DoublesRoundTripShortest) {
    JsonWriter w;
    w.begin_array().value(0.1).value(23.456).value(-0.0005).value(1e21).end_array();
    // Shortest form may be exponential; both spellings are valid JSON.
    EXPECT_EQ(w.str(), "[0.1,23.456,-5e-04,1e+21]");
}

}  // namespace
}  // namespace thermolog::backend::api
