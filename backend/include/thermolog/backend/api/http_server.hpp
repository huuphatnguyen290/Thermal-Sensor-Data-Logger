#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "thermolog/backend/api/http.hpp"

namespace thermolog::backend::api {

class IRequestHandler {
public:
    virtual ~IRequestHandler() = default;
    // Called for GET and HEAD only. Exceptions become a 500 response.
    virtual HttpResponse handle(const HttpRequest& request) = 0;
};

// Called once on each worker thread, so a handler may own per-thread state
// such as a SQLite connection.
using HandlerFactory = std::function<std::unique_ptr<IRequestHandler>()>;

struct HttpServerConfig {
    std::string bind_address = "127.0.0.1";
    int port = 8080;  // 0 picks a free port (see HttpServer::port()).
    std::size_t workers = 4;
    // Accepted connections waiting for a worker; beyond this the server
    // answers 503 immediately instead of queueing without bound.
    std::size_t max_pending = 64;
    std::size_t max_head_bytes = 8192;
    std::chrono::milliseconds io_timeout{5000};
};

struct HttpServerStats {
    std::atomic<std::uint64_t> connections{0};
    std::atomic<std::uint64_t> requests{0};
    std::atomic<std::uint64_t> rejected_busy{0};
    std::atomic<std::uint64_t> bad_requests{0};
    std::atomic<std::uint64_t> handler_errors{0};
};

// Small blocking HTTP/1.1 server: one accept thread hands connections to a
// fixed pool of workers. One request per connection.
class HttpServer {
public:
    HttpServer(HttpServerConfig config, HandlerFactory factory);
    ~HttpServer();
    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    // Binds and starts serving. Throws std::runtime_error if the address
    // cannot be bound.
    void start();
    // Stops accepting, lets workers finish their current request, joins.
    void stop();

    int port() const { return bound_port_; }
    const HttpServerStats& stats() const { return stats_; }

private:
    void accept_loop();
    void worker_loop();
    void serve(int fd, IRequestHandler& handler);

    HttpServerConfig config_;
    HandlerFactory factory_;
    int listen_fd_ = -1;
    int bound_port_ = 0;
    std::atomic<bool> running_{false};
    std::thread acceptor_;
    std::vector<std::thread> workers_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<int> pending_;
    HttpServerStats stats_;
};

}  // namespace thermolog::backend::api
