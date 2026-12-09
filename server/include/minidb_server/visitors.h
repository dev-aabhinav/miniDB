#pragma once

// Visitors of the public demo (M7, ADR 0032).
//
// A visitor is one browser: it asks for a session (POST /api/session) and
// gets a random 128-bit TOKEN, which it sends with every request. The token
// is the only credential: it is never logged or shown, and nothing is stored
// on disk about it. Each visitor has
//   - its own sql::Session (so BEGIN ... COMMIT spans requests),
//   - its own table namespace (a random prefix, unrelated to the token),
//   - a mutex: one request at a time per visitor,
//   - a token bucket for rate limiting.
//
// A background sweeper (every few seconds):
//   - rolls back a transaction left open longer than txn_idle_timeout (an
//     open transaction keeps its locks and its log records needed for undo;
//     a visitor who closed the tab would hold them forever);
//   - forgets visitors idle longer than idle_timeout and DROPs their tables.
// At startup, tables left by visitors of a previous server run are dropped
// (tokens do not survive a restart, so nobody could reach them again).

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "minidb/database.h"
#include "minidb/sql/session.h"

namespace minidb {
namespace server {

struct VisitorLimits {
    std::size_t max_visitors = 200;
    std::chrono::seconds idle_timeout{30 * 60};
    std::chrono::seconds txn_idle_timeout{60};
    double requests_per_second = 10;      // token bucket refill rate
    double burst = 20;                    // token bucket capacity
    int sessions_per_ip_per_minute = 10;
    std::chrono::seconds session_rate_window{60};   // the "minute" above (shorter in tests)
    std::chrono::seconds sweep_interval{5};   // 0: no background sweeper (tests call Sweep)

    // What each visitor's SQL session may do (see sql::SessionPolicy).
    std::size_t max_tables = 5;
    std::int64_t max_rows_per_table = 10000;
    std::size_t max_result_rows = 1000;
    std::chrono::milliseconds statement_timeout{2000};
};

class Visitor {
public:
    std::mutex mu;                          // held for the duration of one request
    std::unique_ptr<sql::Session> session;
    std::string prefix;                     // its table namespace, e.g. "v_3fa94c1e_"

    // Rate limit: true if a request may go ahead now (takes one token).
    bool TakeToken(double rate, double burst);
    void Touch();
    std::chrono::steady_clock::time_point LastSeen() const;

private:
    mutable std::mutex state_mu_;
    double tokens_ = -1;   // -1: not initialised (full bucket on first use)
    std::chrono::steady_clock::time_point last_refill_;
    std::chrono::steady_clock::time_point last_seen_ = std::chrono::steady_clock::now();
};

class VisitorManager {
public:
    VisitorManager(Database* db, VisitorLimits limits);
    ~VisitorManager();

    VisitorManager(const VisitorManager&) = delete;
    VisitorManager& operator=(const VisitorManager&) = delete;

    // A new visitor. Returns its token, or nullopt with `*error` set (too many
    // visitors, or too many new sessions from this address).
    std::optional<std::string> Create(const std::string& client_ip, std::string* error);

    // The visitor with this token, or nullptr (unknown or expired).
    std::shared_ptr<Visitor> Find(const std::string& token);

    // One sweep (see the header comment). Called by the background thread.
    void Sweep();

    std::size_t Count() const;
    std::size_t TrackedAddresses() const;   // addresses in the per-IP limiter (tests)
    const VisitorLimits& Limits() const { return limits_; }

    // True if `table_name` (internal) belongs to some visitor.
    static bool IsVisitorTable(const std::string& table_name) { return table_name.rfind("v_", 0) == 0; }

private:
    void DropTablesWithPrefix(const std::string& prefix);
    bool PrefixInUse(const std::string& prefix) const;   // under mu_
    static std::string RandomHex(std::size_t bytes);

    Database* db_;
    VisitorLimits limits_;
    mutable std::mutex mu_;
    std::map<std::string, std::shared_ptr<Visitor>> by_token_;
    std::map<std::string, std::deque<std::chrono::steady_clock::time_point>> created_by_ip_;

    std::thread sweeper_;
    std::mutex stop_mu_;
    std::condition_variable stop_cv_;
    bool stop_ = false;
};

}  // namespace server
}  // namespace minidb
