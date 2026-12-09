#pragma once

// The crash lab (M7, ADR 0033): a REAL crash, shown live, that touches
// nobody's data.
//
// One run:
//   1. start `minidb_crashlab work <lab db>`: a separate process doing bank
//      transfers in SQL transactions on its own database;
//   2. once it has committed something, wait a random 0.3-1.5 s, then
//      SIGKILL it: no destructor, no flush, no checkpoint;
//   3. start `minidb_crashlab recover <lab db>`: opening the database runs
//      ARIES recovery; it prints what recovery did and verifies that the
//      total of all balances is exactly what it was (20,000) and that the
//      table and its index agree;
//   4. the server keeps every line, so the dashboard can show the run.
// One run at a time, with a cooldown, because it is a shared, visible demo.
//
// Children are created with fork + exec. Between fork and exec the child
// only calls async-signal-safe functions (dup2, close, prctl, execv), as
// required in a multithreaded parent. PR_SET_PDEATHSIG makes the kernel
// kill a worker if the server itself dies, so no orphan keeps running.

#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "minidb/events.h"

namespace minidb {
namespace server {

struct CrashLabOptions {
    std::string worker_path;                 // the minidb_crashlab binary
    std::string db_prefix;                   // the lab's own database files
    std::chrono::milliseconds min_delay{300};
    std::chrono::milliseconds max_delay{1500};
    std::chrono::seconds cooldown{10};
};

class CrashLab {
public:
    enum class Phase { kIdle, kStarting, kRunning, kRecovering, kDone, kFailed };
    static const char* ToString(Phase p);

    struct Status {
        int run = 0;                       // runs started so far
        Phase phase = Phase::kIdle;
        std::vector<std::string> log;      // what happened, in order (timestamps in ms since start)
        std::int64_t committed_before_kill = 0;
        double ran_ms = 0;                 // how long the worker ran before the kill
        double recovery_ms = 0;            // recovery's own measurement
        std::int64_t losers = 0;
        std::int64_t undo_logical = 0;
        std::int64_t undo_physical = 0;
        bool torn_tail = false;
        std::int64_t total = 0;            // sum of balances after recovery
        bool verified = false;             // total exact and table/index consistent
        int runs_verified = 0;             // over all runs since the server started
        int runs_failed = 0;
    };

    CrashLab(CrashLabOptions options, EventLog* events);
    ~CrashLab();

    CrashLab(const CrashLab&) = delete;
    CrashLab& operator=(const CrashLab&) = delete;

    // Starts a run in the background. False (and why) if one is running, the
    // cooldown has not passed, or the worker program is missing.
    bool Start(std::string* reason);

    Status GetStatus() const;

    // Waits for the current run (if any) to finish. Tests and shutdown.
    void Wait();

private:
    void RunOnce(int run);
    void Log(const std::string& line);

    CrashLabOptions options_;
    EventLog* events_;
    mutable std::mutex mu_;
    Status status_;
    std::thread runner_;
    std::chrono::steady_clock::time_point run_start_;
    std::chrono::steady_clock::time_point last_end_;
    bool ever_ran_ = false;
};

}  // namespace server
}  // namespace minidb
