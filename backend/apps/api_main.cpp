// thermolog-api: read-only HTTP monitoring API over the ingestion database.
// It never writes: ingestion stays the single writer, and this process can be
// restarted or scaled independently of it.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

#include "thermolog/backend/api/monitoring_api.hpp"
#include "thermolog/backend/log.hpp"

namespace {

std::atomic<bool> g_stop{false};

void handle_signal(int /*signal*/) {
    g_stop.store(true);
}

std::string env_or(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::string(value) : fallback;
}

void usage() {
    std::cerr << "usage: thermolog-api [--db PATH] [--bind ADDR] [--port N] [--workers N]\n"
                 "                     [--benchmarks-dir DIR] [--health-stale-after S]\n"
                 "                     [--log-level debug|info|warn|error]\n"
                 "Environment: THERMOLOG_DB, THERMOLOG_API_BIND, THERMOLOG_API_PORT,\n"
                 "             THERMOLOG_BENCHMARKS_DIR\n"
                 "Binds to 127.0.0.1 by default; there is no authentication, so expose it\n"
                 "beyond the host only behind something that provides it.\n";
}

}  // namespace

int main(int argc, char** argv) {
    using namespace thermolog::backend;
    using namespace thermolog::backend::api;

    MonitoringApiConfig api;
    api.database_path = env_or("THERMOLOG_DB", "thermolog.db");
    api.benchmarks_dir = env_or("THERMOLOG_BENCHMARKS_DIR", "");
    HttpServerConfig server;
    server.bind_address = env_or("THERMOLOG_API_BIND", "127.0.0.1");

    try {
        server.port = std::stoi(env_or("THERMOLOG_API_PORT", "8080"));
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            auto value = [&]() -> std::string {
                if (i + 1 >= argc) {
                    throw std::invalid_argument(arg + " needs a value");
                }
                return argv[++i];
            };
            if (arg == "--db") {
                api.database_path = value();
            } else if (arg == "--bind") {
                server.bind_address = value();
            } else if (arg == "--port") {
                server.port = std::stoi(value());
            } else if (arg == "--workers") {
                server.workers = static_cast<std::size_t>(std::stoul(value()));
            } else if (arg == "--benchmarks-dir") {
                api.benchmarks_dir = value();
            } else if (arg == "--health-stale-after") {
                api.health_stale_after_us =
                    static_cast<std::int64_t>(std::stod(value()) * 1'000'000);
            } else if (arg == "--log-level") {
                const std::string level = value();
                if (level != "debug" && level != "info" && level != "warn" && level != "error") {
                    throw std::invalid_argument("unknown log level " + level);
                }
                set_log_level(level == "debug"  ? LogLevel::Debug
                              : level == "warn"  ? LogLevel::Warn
                              : level == "error" ? LogLevel::Error
                                                 : LogLevel::Info);
            } else if (arg == "--help" || arg == "-h") {
                usage();
                return 0;
            } else {
                throw std::invalid_argument("unknown argument " + arg);
            }
        }
        if (server.port < 0 || server.port > 65535 || server.workers == 0 ||
            server.workers > 64) {
            throw std::invalid_argument("port must be 0..65535 and workers 1..64");
        }
    } catch (const std::exception& e) {
        std::cerr << "thermolog-api: " << e.what() << "\n";
        usage();
        return 2;
    }

    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    HttpServer http(server, [api] { return std::make_unique<MonitoringApi>(api); });
    try {
        http.start();
    } catch (const std::exception& e) {
        log_error("api_start_failed", {{"error", e.what()}});
        return 1;
    }
    log_info("api_started", {{"bind", server.bind_address},
                             {"port", http.port()},
                             {"db", api.database_path},
                             {"workers", static_cast<std::uint64_t>(server.workers)}});

    auto last_report = std::chrono::steady_clock::now();
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (std::chrono::steady_clock::now() - last_report >= std::chrono::seconds(60)) {
            last_report = std::chrono::steady_clock::now();
            const auto& s = http.stats();
            log_info("api_metrics", {{"connections", s.connections.load()},
                                     {"requests", s.requests.load()},
                                     {"rejected_busy", s.rejected_busy.load()},
                                     {"bad_requests", s.bad_requests.load()},
                                     {"handler_errors", s.handler_errors.load()}});
        }
    }
    log_info("api_stopping");
    http.stop();
    log_info("api_stopped");
    return 0;
}
