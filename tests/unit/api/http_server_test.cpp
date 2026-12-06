#include "thermolog/backend/api/http_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <stdexcept>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include "thermolog/backend/log.hpp"

namespace thermolog::backend::api {
namespace {

using namespace std::chrono_literals;

class EchoHandler final : public IRequestHandler {
public:
    explicit EchoHandler(std::atomic<int>& created) { created.fetch_add(1); }
    HttpResponse handle(const HttpRequest& request) override {
        if (request.path == "/throw") {
            throw std::runtime_error("boom");
        }
        HttpResponse r;
        r.content_type = "text/plain";
        r.body = request.method + " " + request.path + " " + request.param("q").value_or("-");
        return r;
    }
};

int connect_to(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string read_all(int fd) {
    std::string out;
    char buf[1024];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

std::string exchange(int port, const std::string& request) {
    const int fd = connect_to(port);
    if (fd < 0) {
        return "<connect failed>";
    }
    ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
    std::string response = read_all(fd);
    ::close(fd);
    return response;
}

std::string body_of(const std::string& response) {
    const auto pos = response.find("\r\n\r\n");
    return pos == std::string::npos ? std::string() : response.substr(pos + 4);
}

class HttpServerTest : public ::testing::Test {
protected:
    void SetUp() override { set_log_level(LogLevel::Error); }

    void start(HttpServerConfig config = {}) {
        config.port = 0;
        server_ = std::make_unique<HttpServer>(
            config, [this] { return std::make_unique<EchoHandler>(handlers_created_); });
        server_->start();
    }

    std::atomic<int> handlers_created_{0};
    std::unique_ptr<HttpServer> server_;
};

TEST_F(HttpServerTest, ServesGetWithDecodedPathAndQuery) {
    start();
    const std::string r = exchange(server_->port(), "GET /a%20b?q=x+y HTTP/1.1\r\nHost: t\r\n\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 200 OK\r\n", 0), 0U) << r;
    EXPECT_NE(r.find("Connection: close\r\n"), std::string::npos);
    EXPECT_EQ(body_of(r), "GET /a b x y");
}

TEST_F(HttpServerTest, HeadOmitsTheBodyButKeepsItsLength) {
    start();
    const std::string r = exchange(server_->port(), "HEAD /p HTTP/1.1\r\n\r\n");
    EXPECT_NE(r.find("Content-Length: 9\r\n"), std::string::npos) << r;  // "HEAD /p -"
    EXPECT_EQ(body_of(r), "");
}

TEST_F(HttpServerTest, RejectsOtherMethodsAndMalformedRequests) {
    start();
    const std::string post = exchange(server_->port(), "POST /p HTTP/1.1\r\n\r\n");
    EXPECT_EQ(post.rfind("HTTP/1.1 405", 0), 0U) << post;
    EXPECT_NE(post.find("Allow: GET, HEAD\r\n"), std::string::npos);
    const std::string bad = exchange(server_->port(), "GET nope HTTP/1.1\r\n\r\n");
    EXPECT_EQ(bad.rfind("HTTP/1.1 400", 0), 0U) << bad;
    const std::string version = exchange(server_->port(), "GET / HTTP/3\r\n\r\n");
    EXPECT_EQ(version.rfind("HTTP/1.1 505", 0), 0U) << version;
    EXPECT_EQ(server_->stats().bad_requests.load(), 2U);
}

TEST_F(HttpServerTest, OversizedHeadIsRefused) {
    HttpServerConfig config;
    config.max_head_bytes = 256;
    start(config);
    const std::string r = exchange(
        server_->port(), "GET / HTTP/1.1\r\nX-Pad: " + std::string(1024, 'a') + "\r\n\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 431", 0), 0U) << r;
}

TEST_F(HttpServerTest, HandlerExceptionBecomes500) {
    start();
    const std::string r = exchange(server_->port(), "GET /throw HTTP/1.1\r\n\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 500", 0), 0U) << r;
    EXPECT_EQ(body_of(r).find("boom"), std::string::npos) << "internal details must not leak";
    EXPECT_EQ(server_->stats().handler_errors.load(), 1U);
}

TEST_F(HttpServerTest, SlowClientTimesOut) {
    HttpServerConfig config;
    config.io_timeout = 200ms;
    start(config);
    const int fd = connect_to(server_->port());
    ASSERT_GE(fd, 0);
    const std::string partial = "GET / HTTP/1.1\r\n";
    ::send(fd, partial.data(), partial.size(), MSG_NOSIGNAL);
    const std::string r = read_all(fd);  // Server answers and closes.
    ::close(fd);
    EXPECT_EQ(r.rfind("HTTP/1.1 408", 0), 0U) << r;
}

TEST_F(HttpServerTest, AnswersBusyWhenTheQueueIsFull) {
    HttpServerConfig config;
    config.max_pending = 0;
    start(config);
    const std::string r = exchange(server_->port(), "GET / HTTP/1.1\r\n\r\n");
    EXPECT_EQ(r.rfind("HTTP/1.1 503", 0), 0U) << r;
    EXPECT_NE(r.find("Retry-After: 1\r\n"), std::string::npos);
}

TEST_F(HttpServerTest, OneHandlerPerWorkerAndConcurrentClients) {
    HttpServerConfig config;
    config.workers = 3;
    start(config);
    std::vector<std::thread> clients;
    std::atomic<int> ok{0};
    for (int i = 0; i < 24; ++i) {
        clients.emplace_back([&, i] {
            const std::string r = exchange(
                server_->port(), "GET /c?q=" + std::to_string(i) + " HTTP/1.1\r\n\r\n");
            if (body_of(r) == "GET /c " + std::to_string(i)) {
                ok.fetch_add(1);
            }
        });
    }
    for (auto& t : clients) {
        t.join();
    }
    EXPECT_EQ(ok.load(), 24);
    EXPECT_EQ(handlers_created_.load(), 3);
}

TEST_F(HttpServerTest, StopIsIdempotentAndFreesThePort) {
    start();
    const int port = server_->port();
    server_->stop();
    server_->stop();
    EXPECT_LT(connect_to(port), 0);
}

}  // namespace
}  // namespace thermolog::backend::api
