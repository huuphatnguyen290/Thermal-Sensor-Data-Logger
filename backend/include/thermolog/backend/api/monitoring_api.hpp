#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "thermolog/backend/api/http_server.hpp"
#include "thermolog/backend/sqlite.hpp"

namespace thermolog::backend::api {

struct MonitoringApiConfig {
    std::string database_path;
    // Directory of benchmark result JSON files served by /api/benchmarks
    // (empty: the endpoint returns an empty list).
    std::string benchmarks_dir;

    // A health snapshot older than this is reported as stale.
    std::int64_t health_stale_after_us = 60'000'000;

    // Query limits. Paged endpoints clamp nothing silently: a larger
    // requested limit is a 400, not a truncated answer.
    std::int64_t default_frame_limit = 500;
    std::int64_t max_frame_limit = 5000;
    std::int64_t default_list_limit = 100;
    std::int64_t max_list_limit = 1000;
    std::int64_t max_buckets = 10'000;
    // Longest time range an aggregating query (statistics, downsampled
    // measurements) may scan.
    std::int64_t max_aggregate_range_us = 7LL * 24 * 3600 * 1'000'000;
    // Default window for statistics: this much data before the newest frame.
    std::int64_t default_statistics_window_us = 3600LL * 1'000'000;
};

// Read-only HTTP API over the ingestion database. One instance per server
// worker thread; each owns a read-only SQLite connection and runs every
// request inside one read transaction, so a response is a consistent
// snapshot even while ingestion commits.
//
//   GET /health                               process liveness
//   GET /ready                                database reachable, schema current
//   GET /api/devices                          list (limit, offset)
//   GET /api/devices/{id}                     device, boots, totals
//   GET /api/devices/{id}/sensors             channels, latest reading, active faults
//   GET /api/devices/{id}/measurements        frames by time; paging or downsampling; CSV
//   GET /api/devices/{id}/statistics          per-channel aggregates over a time range
//   GET /api/devices/{id}/faults              detected sensor faults; CSV
//   GET /api/devices/{id}/health              latest device-reported health and status
//   GET /api/devices/{id}/replay              per-boot delivery reconciliation
//   GET /api/benchmarks                       recorded benchmark result files
class MonitoringApi final : public IRequestHandler {
public:
    explicit MonitoringApi(MonitoringApiConfig config);
    ~MonitoringApi() override;

    HttpResponse handle(const HttpRequest& request) override;

private:
    Database& database();

    MonitoringApiConfig config_;
    std::unique_ptr<Database> db_;
};

}  // namespace thermolog::backend::api
