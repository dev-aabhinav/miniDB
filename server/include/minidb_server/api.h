#pragma once

// The HTTP API (M7). Endpoints, all JSON unless noted (full reference: docs/API.md):
//
//   GET  /api/health                  liveness and a few numbers
//   POST /api/session                 new visitor -> {"token": ...} (send it as X-Visitor-Token)
//   POST /api/query                   body = one SQL statement (text) -> result / error
//   GET  /api/tables                  shared tables + the visitor's own, with columns, indexes, rows
//   GET  /api/tree?index=NAME         the nodes of a B+ tree index (breadth-first, capped)
//   GET  /api/tree/path?index=&key=   the pages a lookup of `key` visits, root to leaf
//   GET  /api/bufferpool              every frame: page, pins, dirty, page kind; hit/miss counters
//   GET  /api/wal?limit=N             the last log records, described
//   GET  /api/metrics                 all counters
//   GET  /api/events                  Server-Sent Events: a batch every 250 ms (counters + new events)
//   POST /api/crashlab/run            start a crash test (needs a visitor token)
//   GET  /api/crashlab                the current / last crash test
//   POST /api/loadtest?workload=      start a load test, read | mixed (needs a visitor token)
//   GET  /api/loadtest                the current / last load test
//
// Rules enforced here: request bodies of at most 16 KB (413), a valid
// visitor token where needed (401), each visitor's rate limit (429), one
// request at a time per visitor (409), at most 32 event streams (503).
// CORS allows the configured dashboard origin.
//
// cpp-httplib runs each request on a thread from a fixed pool (ADR 0004);
// an open event stream occupies one, so the pool is larger than the
// stream cap.

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

#include "minidb/database.h"
#include "minidb_server/crash_lab.h"
#include "minidb_server/load_test.h"
#include "minidb_server/visitors.h"

namespace httplib {
class Server;
struct Request;
struct Response;
}  // namespace httplib

namespace minidb {
namespace server {

struct ApiOptions {
    std::string allowed_origin = "*";      // CORS: the dashboard's origin
    bool trust_forwarded_for = false;      // behind a proxy: client IP from X-Forwarded-For
    std::size_t max_body_bytes = 16 * 1024;
    int max_event_streams = 32;
    std::chrono::milliseconds event_interval{250};
    int threads = 48;
};

class ApiServer {
public:
    ApiServer(Database* db, VisitorManager* visitors, CrashLab* crash_lab, LoadTest* load_test,
              ApiOptions options = {});
    ~ApiServer();

    ApiServer(const ApiServer&) = delete;
    ApiServer& operator=(const ApiServer&) = delete;

    // Binds to `port` (0 = any free port); returns the port, or -1.
    int Bind(const std::string& host, int port);
    // Serves until Stop(). Blocks.
    void Serve();
    void Stop();

    int OpenEventStreams() const { return open_streams_.load(); }

private:
    void Routes();
    std::string ClientIp(const httplib::Request& req) const;
    // The request's visitor, or nullptr after writing the error response.
    std::shared_ptr<Visitor> Authorize(const httplib::Request& req, httplib::Response& res);
    std::string MetricsJson() const;
    // An index this request may see (its visitor's own, or shared), or nullptr.
    IndexInfo* VisibleIndex(const httplib::Request& req, const std::string& name) const;

    Database* db_;
    VisitorManager* visitors_;
    CrashLab* crash_lab_;
    LoadTest* load_test_;   // may be null (no load test endpoint)
    ApiOptions options_;
    std::unique_ptr<httplib::Server> http_;
    std::atomic<int> open_streams_{0};
    std::atomic<bool> stopping_{false};
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

}  // namespace server
}  // namespace minidb
