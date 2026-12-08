#pragma once

// A deterministic transactional workload for crash tests.
//
// Transaction number i is fully determined by (seed, i): which keys it
// inserts or removes and whether it commits or aborts. So after a crash, the
// test only needs to know HOW MANY transactions finished to compute exactly
// what the tree must contain, by replaying the plan against a std::map.
//
// Used by engine/tests/crash_recovery_test.cpp and engine/tools/crash_test.cpp.

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "minidb/b_plus_tree.h"
#include "minidb/database.h"

namespace minidb {
namespace crashtest {

struct Op {
    bool insert;
    std::int64_t key;
};

struct TxnPlan {
    bool abort;
    std::vector<Op> ops;
};

constexpr std::int64_t kKeySpace = 1500;

// Value stored for `key` by transaction `index`: checkable, and different
// for re-inserts by later transactions.
inline std::int64_t ValueOf(std::int64_t key, std::uint64_t index) {
    return key * 1000 + static_cast<std::int64_t>(index % 1000);
}

inline TxnPlan PlanTxn(std::uint64_t seed, std::uint64_t index) {
    std::mt19937_64 rng(seed * 1000003ULL + index);
    std::uniform_int_distribution<int> percent(0, 99);
    std::uniform_int_distribution<std::int64_t> key(0, kKeySpace - 1);

    TxnPlan plan;
    plan.abort = percent(rng) < 20;                        // 20% roll back
    int n = (percent(rng) < 10) ? 40 : 1 + percent(rng) % 12;   // some big ones
    for (int i = 0; i < n; ++i) {
        plan.ops.push_back({percent(rng) < 65, key(rng)});
    }
    return plan;
}

// Contents after transactions [0, n) have finished.
inline std::map<std::int64_t, std::int64_t> ExpectedAfter(std::uint64_t seed, std::uint64_t n) {
    std::map<std::int64_t, std::int64_t> state;
    for (std::uint64_t i = 0; i < n; ++i) {
        TxnPlan plan = PlanTxn(seed, i);
        if (plan.abort) continue;
        for (const Op& op : plan.ops) {
            if (op.insert) {
                state.emplace(op.key, ValueOf(op.key, i));   // no-op if present, like the tree
            } else {
                state.erase(op.key);
            }
        }
    }
    return state;
}

inline void RunTxn(Database& db, BPlusTree& tree, std::uint64_t seed, std::uint64_t index) {
    TxnPlan plan = PlanTxn(seed, index);
    Transaction* txn = db.Begin();
    for (const Op& op : plan.ops) {
        if (op.insert) {
            tree.Insert(op.key, ValueOf(op.key, index), txn);
        } else {
            tree.Remove(op.key, txn);
        }
    }
    if (plan.abort) {
        db.Abort(txn);
    } else {
        db.Commit(txn);
    }
}

inline std::map<std::int64_t, std::int64_t> ReadAll(const BPlusTree& tree) {
    std::map<std::int64_t, std::int64_t> out;
    for (auto it = tree.Begin(); it.Valid(); it.Next()) {
        out.emplace(it.Key(), it.Value());
    }
    return out;
}

// Copies a file and fsyncs the copy. The fsync matters for measurements:
// without it the copy sits dirty in the OS cache, and the first fsync that
// recovery itself issues would pay for writing the whole copy out, making
// recovery look slower the longer the log is.
inline void CopyFile(const std::string& from, const std::string& to) {
    {
        std::ifstream in(from, std::ios::binary);
        std::ofstream out(to, std::ios::binary | std::ios::trunc);
        if (in) out << in.rdbuf();
    }
    int fd = ::open(to.c_str(), O_RDONLY);
    if (fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
}

inline void RemoveDatabaseFiles(const std::string& prefix) {
    for (const char* ext : {".db", ".wal", ".master", ".master.tmp"}) {
        std::remove((prefix + ext).c_str());
    }
}

inline void CopyDatabaseFiles(const std::string& from, const std::string& to) {
    RemoveDatabaseFiles(to);
    for (const char* ext : {".db", ".wal", ".master"}) {
        CopyFile(from + ext, to + ext);
    }
}

// Opens the database in a child process, runs fn(db), then kills the child
// with SIGKILL while the database is STILL OPEN: no destructor, no
// checkpoint, no flush, exactly like `kill -9`. (The Database is created on
// the heap and deliberately never deleted; if it were a local inside fn, its
// destructor would run a clean shutdown before the kill and the test would
// not test a crash at all.)
//
// The crash can also happen earlier, inside the Database constructor (i.e.
// during recovery) or inside fn, via an append observer that kills the
// process at an exact log record.
//
// Returns true if the child really died from SIGKILL (false = it failed some
// other way, e.g. an exception -> SIGABRT, which the test must report).
inline bool RunInChildAndCrash(const std::string& prefix, const DatabaseOptions& options,
                               const std::function<void(Database&)>& fn) {
    std::fflush(nullptr);   // do not let the child re-print buffered output
    pid_t pid = ::fork();
    if (pid == 0) {
        Database* db = new Database(prefix, options);
        fn(*db);
        ::kill(::getpid(), SIGKILL);
        ::_exit(99);   // unreachable
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL;
}

// For append observers: make the log durable, then die on the spot.
[[noreturn]] inline void FlushLogAndDie(LogManager* log) {
    log->FlushAll();
    ::kill(::getpid(), SIGKILL);
    ::_exit(99);
}



// ---------------------------------------------------------------
// The randomized kill loop (used by the unit test and tools/crash_test)
// ---------------------------------------------------------------

// Lives in shared memory (mmap MAP_SHARED before fork), so the parent can
// read what the child published right up to the moment it was killed.
struct SharedProgress {
    std::atomic<std::uint64_t> completed;     // transactions [0, completed) are decided
    std::atomic<std::uint64_t> durable_end;   // log bytes known to be fsynced
};

struct CrashLoopOptions {
    int iterations = 30;
    bool power_loss = false;      // also lose a random part of the unsynced log tail after each kill
    std::uint64_t seed = 1;
    int max_delay_us = 25000;     // each child is killed after a random 0..max_delay_us
    std::size_t child_pool_frames = 16;
    int leaf_max = 6;
    int internal_max = 6;
    int checkpoint_every = 15;    // transactions
};

struct CrashLoopResult {
    int kills = 0;
    std::uint64_t transactions = 0;           // decided transactions at the end
    std::uint64_t in_flight_committed = 0;    // kills where the unacknowledged txn had committed
    std::uint64_t recoveries_with_losers = 0;
    std::uint64_t recoveries_with_physical_undo = 0;   // killed in the middle of an operation
    std::uint64_t recoveries_with_torn_tail = 0;
    std::vector<double> recovery_ms;          // one per verification
    std::vector<double> recovery_log_bytes;   // log bytes scanned by each verification recovery
    std::string error;                        // empty = every check passed
};

[[noreturn]] inline void CrashLoopChild(const std::string& prefix, page_id_t header,
                                        const CrashLoopOptions& opt, std::uint64_t start,
                                        SharedProgress* shared) {
    DatabaseOptions o;
    o.pool_frames = opt.child_pool_frames;
    o.durable_observer = [shared](lsn_t end) { shared->durable_end.store(end); };
    Database db(prefix, o);
    BPlusTree tree(db.Bpm(), header);
    for (std::uint64_t i = start;; ++i) {
        RunTxn(db, tree, opt.seed, i);
        shared->completed.store(i + 1);
        if (static_cast<int>(i % opt.checkpoint_every) == opt.checkpoint_every - 1) {
            db.Checkpoint();
        }
    }
}

// After every kill the parent recovers a COPY of the files (so the original
// keeps its crashed state for the next child, which recovers it itself and
// may be killed while doing so) and checks contents and tree integrity.
inline CrashLoopResult RunCrashLoop(const std::string& prefix, const CrashLoopOptions& opt) {
    CrashLoopResult result;
    RemoveDatabaseFiles(prefix);
    const std::string verify = prefix + "_verify";

    page_id_t header;
    {
        Database db(prefix);
        Transaction* txn = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, opt.leaf_max, opt.internal_max, txn);
        header = tree.HeaderPageId();
        db.Commit(txn);
    }

    auto* shared = static_cast<SharedProgress*>(::mmap(nullptr, sizeof(SharedProgress),
                                                       PROT_READ | PROT_WRITE,
                                                       MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    new (shared) SharedProgress{};
    {
        std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
        shared->durable_end.store(static_cast<std::uint64_t>(wal.tellg()));
    }

    std::mt19937_64 rng(opt.seed);
    std::uniform_int_distribution<int> delay_us(0, opt.max_delay_us);
    std::uint64_t start = 0;

    for (int it = 0; it < opt.iterations && result.error.empty(); ++it) {
        shared->completed.store(start);

        std::fflush(nullptr);
        pid_t pid = ::fork();
        if (pid == 0) {
            CrashLoopChild(prefix, header, opt, start, shared);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
            result.error = "iteration " + std::to_string(it) + ": child died some other way (status " +
                           std::to_string(status) + ")";
            break;
        }
        ++result.kills;

        if (opt.power_loss) {
            // Bytes before durable_end were fsynced and survive. Of the bytes
            // after it (written to the OS but not synced), a power cut may keep
            // any prefix: cut the file at a random point in between. A cut
            // inside a record leaves a torn tail for recovery to detect.
            std::uint64_t durable = shared->durable_end.load();
            std::ifstream wal(prefix + ".wal", std::ios::binary | std::ios::ate);
            std::uint64_t size = static_cast<std::uint64_t>(wal.tellg());
            wal.close();
            std::uint64_t cut = durable;
            if (size > durable) {
                cut = std::uniform_int_distribution<std::uint64_t>(durable, size)(rng);
            }
            if (::truncate((prefix + ".wal").c_str(), static_cast<off_t>(cut)) != 0) {
                result.error = "truncate failed";
                break;
            }
        }

        std::uint64_t done = shared->completed.load();
        CopyDatabaseFiles(prefix, verify);
        {
            Database db(verify);
            const RecoveryStats& rs = db.LastRecovery();
            result.recovery_ms.push_back(rs.total_ms);
            result.recovery_log_bytes.push_back(static_cast<double>(rs.log_bytes_scanned));
            if (std::getenv("CRASH_DEBUG") != nullptr && it % 50 == 0) {
                std::fprintf(stderr, "it %d: a %.1f r %.1f u %.1f ms, scanned %llu B, redo %llu, undo log %llu phys %llu, db pages %d\n",
                             it, rs.analysis_ms, rs.redo_ms, rs.undo_ms,
                             static_cast<unsigned long long>(rs.log_bytes_scanned),
                             static_cast<unsigned long long>(rs.redo_applied + rs.redo_skipped),
                             static_cast<unsigned long long>(rs.undo_logical),
                             static_cast<unsigned long long>(rs.undo_physical), db.Disk()->NumPages());
            }
            if (rs.losers > 0) ++result.recoveries_with_losers;
            if (rs.undo_physical > 0) ++result.recoveries_with_physical_undo;
            if (rs.torn_tail) ++result.recoveries_with_torn_tail;

            BPlusTree tree(db.Bpm(), header);
            std::string integrity = tree.CheckIntegrity();
            if (!integrity.empty()) {
                result.error = "iteration " + std::to_string(it) + ": tree invalid: " + integrity;
                break;
            }
            auto actual = ReadAll(tree);
            if (actual == ExpectedAfter(opt.seed, done)) {
                start = done;
            } else if (actual == ExpectedAfter(opt.seed, done + 1)) {
                start = done + 1;
                ++result.in_flight_committed;
            } else {
                result.error = "iteration " + std::to_string(it) + ": contents match neither " +
                               std::to_string(done) + " nor " + std::to_string(done + 1) +
                               " finished transactions";
                break;
            }
        }
        result.transactions = start;
    }

    ::munmap(shared, sizeof(SharedProgress));
    RemoveDatabaseFiles(verify);
    RemoveDatabaseFiles(prefix);
    return result;
}

}  // namespace crashtest
}  // namespace minidb
