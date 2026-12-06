#include "thermolog/backend/api/http_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "thermolog/backend/log.hpp"

namespace thermolog::backend::api {

namespace {

bool send_all(int fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

HttpResponse error_response(int status, const char* message) {
    HttpResponse r;
    r.status = status;
    r.body = std::string(R"({"error":{"status":)") + std::to_string(status) +
             R"(,"message":")" + message + "\"}}";
    return r;
}

void close_connection(int fd) {
    // Half-close first so the client sees the whole response before FIN.
    ::shutdown(fd, SHUT_WR);
    ::close(fd);
}

}  // namespace

HttpServer::HttpServer(HttpServerConfig config, HandlerFactory factory)
    : config_(std::move(config)), factory_(std::move(factory)) {
}

HttpServer::~HttpServer() {
    stop();
}

void HttpServer::start() {
    if (running_.load()) {
        return;
    }
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        throw std::runtime_error(std::string("socket: ") + std::strerror(errno));
    }
    const int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(config_.port));
    if (::inet_pton(AF_INET, config_.bind_address.c_str(), &addr.sin_addr) != 1) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("invalid bind address: " + config_.bind_address);
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 128) != 0) {
        const std::string error = std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("cannot listen on " + config_.bind_address + ":" +
                                 std::to_string(config_.port) + ": " + error);
    }
    socklen_t len = sizeof(addr);
    ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
    bound_port_ = ntohs(addr.sin_port);

    running_.store(true);
    const std::size_t n = config_.workers == 0 ? 1 : config_.workers;
    for (std::size_t i = 0; i < n; ++i) {
        workers_.emplace_back([this] { worker_loop(); });
    }
    acceptor_ = std::thread([this] { accept_loop(); });
}

void HttpServer::stop() {
    if (!running_.exchange(false)) {
        return;
    }
    if (acceptor_.joinable()) {
        acceptor_.join();
    }
    cv_.notify_all();
    for (auto& t : workers_) {
        t.join();
    }
    workers_.clear();
    for (const int fd : pending_) {
        ::close(fd);
    }
    pending_.clear();
    ::close(listen_fd_);
    listen_fd_ = -1;
}

void HttpServer::accept_loop() {
    while (running_.load()) {
        pollfd pfd{listen_fd_, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, 200);
        if (ready <= 0) {
            continue;
        }
        const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            continue;
        }
        stats_.connections.fetch_add(1, std::memory_order_relaxed);
        timeval tv{};
        tv.tv_sec = static_cast<time_t>(config_.io_timeout.count() / 1000);
        tv.tv_usec = static_cast<suseconds_t>((config_.io_timeout.count() % 1000) * 1000);
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (pending_.size() < config_.max_pending) {
                pending_.push_back(fd);
                queued = true;
            }
        }
        if (queued) {
            cv_.notify_one();
        } else {
            stats_.rejected_busy.fetch_add(1, std::memory_order_relaxed);
            HttpResponse busy = error_response(503, "server busy");
            busy.headers.emplace_back("Retry-After", "1");
            send_all(fd, serialize_response(busy, true));
            close_connection(fd);
        }
    }
}

void HttpServer::worker_loop() {
    std::unique_ptr<IRequestHandler> handler;
    try {
        handler = factory_();
    } catch (const std::exception& e) {
        log_error("api_handler_init_failed", {{"error", e.what()}});
    }
    while (true) {
        int fd = -1;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return !pending_.empty() || !running_.load(); });
            if (pending_.empty()) {
                return;  // Stopping and nothing left.
            }
            fd = pending_.front();
            pending_.pop_front();
        }
        if (handler) {
            serve(fd, *handler);
        } else {
            send_all(fd, serialize_response(error_response(503, "handler unavailable"), true));
            close_connection(fd);
        }
    }
}

void HttpServer::serve(int fd, IRequestHandler& handler) {
    std::string buffer;
    HttpRequest request;
    ParseResult parsed = ParseResult::Incomplete;
    char chunk[2048];
    while (parsed == ParseResult::Incomplete) {
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            // Timeout, reset or the client closed before a full request.
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && !buffer.empty()) {
                send_all(fd, serialize_response(error_response(408, "request timeout"), true));
            }
            close_connection(fd);
            return;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        parsed = parse_request(buffer, config_.max_head_bytes, request);
    }

    const auto started = std::chrono::steady_clock::now();
    HttpResponse response;
    bool include_body = true;
    switch (parsed) {
        case ParseResult::Ok:
            break;
        case ParseResult::TooLarge:
            response = error_response(431, "request head too large");
            break;
        case ParseResult::BadVersion:
            response = error_response(505, "only HTTP/1.0 and HTTP/1.1 are supported");
            break;
        default:
            response = error_response(400, "malformed request");
            break;
    }
    if (parsed != ParseResult::Ok) {
        stats_.bad_requests.fetch_add(1, std::memory_order_relaxed);
    } else if (request.method != "GET" && request.method != "HEAD") {
        response = error_response(405, "only GET and HEAD are supported");
        response.headers.emplace_back("Allow", "GET, HEAD");
    } else {
        stats_.requests.fetch_add(1, std::memory_order_relaxed);
        include_body = request.method == "GET";
        try {
            response = handler.handle(request);
        } catch (const std::exception& e) {
            stats_.handler_errors.fetch_add(1, std::memory_order_relaxed);
            log_error("api_handler_failed", {{"path", request.path}, {"error", e.what()}});
            response = error_response(500, "internal error");
        }
    }
    send_all(fd, serialize_response(response, include_body));
    close_connection(fd);
    log(LogLevel::Debug, "api_request",
        {{"method", request.method},
         {"path", request.path},
         {"status", response.status},
         {"bytes", static_cast<std::uint64_t>(response.body.size())},
         {"duration_us", static_cast<std::int64_t>(
                             std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count())}});
}

}  // namespace thermolog::backend::api
