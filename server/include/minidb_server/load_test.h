#pragma once

// The load test (M8): a short, bounded workload run INSIDE the server's own
// engine, so the dashboard can show throughput and latency of the real thing
// (and the buffer pool, log and locks reacting to it in the live views).
//
// One run:
//   - `threads` worker threads, each with its own SQL session, for `duration`;
//   - workload "read":  SELECT name FROM users WHERE id = <random>   (shared table)
//     workload "mixed": the same, plus 10% INSERTs into a private table
//                       (v_lt_items, invisible to visitors, recreated per run),
//                       at most `max_inserts` per run: every insert grows the
//                       write-ahead log, which is not truncated yet;
//   - every `window` the runner collects what each thread did and records
//     ops/s and p50 / p99 latency for that window; at the end, the totals.
// Latency is measured around Session::Execute: parse, plan, execute and the
// autocommit (an INSERT's commit includes its fsync).
//
// One run at a time with a cooldown, because it is a shared, visible demo and
// it loads the machine on purpose.

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "minidb/database.h"

namespace minidb {
namespace server {

struct LoadTestOptions {
    int threads = 4;
    std::chrono::milliseconds duration{5000};
    std::chrono::milliseconds window{250};
    std::chrono::seconds cooldown{30};
    int max_inserts = 1000;
};

class LoadTest {
public:
    enum class Phase { kIdle, kRunning, kDone, kFailed };
    static const char* ToString(Phase p);

    struct Window {
        double t_ms = 0;          // end of the window, since the start of the run
        double ops_per_s = 0;
        double p50_us = 0;
        double p99_us = 0;
        std::int64_t reads = 0;
        std::int64_t writes = 0;
    };
    struct Status {
        int run = 0;
        Phase phase = Phase::kIdle;
        std::string workload;
        int threads = 0;
        double duration_ms = 0;
        std::vector<Window> series;
        // Totals over the whole run.
        std::int64_t ops = 0;
        std::int64_t writes = 0;
        std::int64_t errors = 0;
        double ops_per_s = 0;
        double p50_us = 0;
        double p99_us = 0;
        double max_us = 0;
        std::uint64_t pool_hits = 0;     // buffer pool hits / misses during the run
        std::uint64_t pool_misses = 0;
        std::string error;               // why it failed
    };

    LoadTest(Database* db, LoadTestOptions options = {});
    ~LoadTest();

    LoadTest(const LoadTest&) = delete;
    LoadTest& operator=(const LoadTest&) = delete;

    static bool ValidWorkload(const std::string& w) { return w == "read" || w == "mixed"; }

    // Starts a run in the background. False (and why) if one is running or
    // the cooldown has not passed.
    bool Start(const std::string& workload, std::string* reason);
    Status GetStatus() const;
    void Wait();   // until the current run (if any) has finished

private:
    void Run(int run, std::string workload);

    Database* db_;
    LoadTestOptions options_;
    mutable std::mutex mu_;
    Status status_;
    std::thread runner_;
    bool ever_ran_ = false;
    std::chrono::steady_clock::time_point last_end_;
};

}  // namespace server
}  // namespace minidb
