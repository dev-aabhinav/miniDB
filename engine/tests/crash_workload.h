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
#include <sys/stat.h>
#include <stdexcept>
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

// With several workload threads, thread t uses keys [t * kKeySpace, (t+1) * kKeySpace)
// and its own seed, so threads never touch each other's keys (no isolation
// until M4) but DO share pages, splits and merges.
inline std::int64_t KeyBase(int thread) { return static_cast<std::int64_t>(thread) * kKeySpace; }
inline std::uint64_t ThreadSeed(std::uint64_t seed, int thread) {
    return seed + static_cast<std::uint64_t>(thread) * 7919;   // thread 0 keeps `seed`
}

// Contents after transactions [0, n) have finished.
inline std::map<std::int64_t, std::int64_t> ExpectedAfter(std::uint64_t seed, std::uint64_t n,
                                                          std::int64_t key_base = 0) {
    std::map<std::int64_t, std::int64_t> state;
    for (std::uint64_t i = 0; i < n; ++i) {
        TxnPlan plan = PlanTxn(seed, i);
        if (plan.abort) continue;
        for (const Op& op : plan.ops) {
            std::int64_t key = key_base + op.key;
            if (op.insert) {
                state.emplace(key, ValueOf(key, i));   // no-op if present, like the tree
            } else {
                state.erase(key);
            }
        }
    }
    return state;
}

inline void RunTxn(Database& db, BPlusTree& tree, std::uint64_t seed, std::uint64_t index,
                   std::int64_t key_base = 0) {
    TxnPlan plan = PlanTxn(seed, index);
    Transaction* txn = db.Begin();
    for (const Op& op : plan.ops) {
        std::int64_t key = key_base + op.key;
        if (op.insert) {
            tree.Insert(key, ValueOf(key, index), txn);
        } else {
            tree.Remove(key, txn);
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

// Simulated power loss on a log file (crash tests). Bytes before `durable`
// (an LSN) were fsynced and survive; of the bytes after it, a power cut may
// keep any prefix: the file is cut at a random LSN in [durable, end]. A cut
// inside a record leaves a torn tail for recovery to find. Works in LSNs and
// converts to a file offset only for the cut, because since M9 a truncated
// log no longer has LSN = offset. Returns the LSN cut at; throws if the
// durable end is past the file's end (that would mean the log lost durable
// bytes, or the caller mixed up LSNs and offsets).
inline std::uint64_t SimulatePowerLoss(const std::string& wal, std::uint64_t durable, std::mt19937_64& rng) {
    std::uint64_t end = LogManager::EndLsnOf(wal);
    if (durable > end) {
        struct stat st {};
        ::stat(wal.c_str(), &st);
        throw std::runtime_error("durable end " + std::to_string(durable) + " is past the log's end " +
                                 std::to_string(end) + " (file size " + std::to_string(st.st_size) +
                                 ", base " + std::to_string(end - static_cast<std::uint64_t>(st.st_size) +
                                                            LogManager::kLogFileHeaderSize) + ")");
    }
    std::uint64_t cut = std::uniform_int_distribution<std::uint64_t>(durable, end)(rng);
    if (::truncate(wal.c_str(), static_cast<off_t>(LogManager::FileOffsetOf(wal, cut))) != 0) {
        throw std::runtime_error("truncate " + wal + " failed");
    }
    return cut;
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



// For a failed check: what the contents DO look like. Which transaction
// count (if any, near `done`) they match, sizes, the first differing key,
// and what recovery did.
inline std::string DescribeMismatch(const std::map<std::int64_t, std::int64_t>& actual, std::uint64_t seed,
                                    std::uint64_t done, std::int64_t key_base, const RecoveryStats& rs) {
    std::string out;
    std::uint64_t from = done >= 3 ? done - 3 : 0;
    for (std::uint64_t n = from; n <= done + 3; ++n) {
        if (actual == ExpectedAfter(seed, n, key_base)) out += "; matches " + std::to_string(n);
    }
    auto expected = ExpectedAfter(seed, done, key_base);
    out += "; keys actual " + std::to_string(actual.size()) + " expected(done) " + std::to_string(expected.size());
    auto a = actual.begin();
    auto e = expected.begin();
    while (a != actual.end() && e != expected.end() && *a == *e) { ++a; ++e; }
    if (a != actual.end() || e != expected.end()) {
        out += "; first difference: actual " +
               (a == actual.end() ? std::string("end") : std::to_string(a->first) + "=" + std::to_string(a->second)) +
               " expected " +
               (e == expected.end() ? std::string("end") : std::to_string(e->first) + "=" + std::to_string(e->second));
    }
    out += "; plan of txn " + std::to_string(done) + ": " + (PlanTxn(seed, done).abort ? "abort" : "commit") +
           ", " + std::to_string(PlanTxn(seed, done).ops.size()) + " ops";
    out += "; recovery: losers " + std::to_string(rs.losers) + ", undo logical " + std::to_string(rs.undo_logical) +
           ", physical " + std::to_string(rs.undo_physical) + ", torn tail " + (rs.torn_tail ? "yes" : "no");
    return out;
}


// ---------------------------------------------------------------
// The randomized kill loop (used by the unit test and tools/crash_test)
// ---------------------------------------------------------------

// Lives in shared memory (mmap MAP_SHARED before fork), so the parent can
// read what the child published right up to the moment it was killed.
constexpr int kMaxCrashThreads = 8;

struct SharedProgress {
    std::atomic<std::uint64_t> completed[kMaxCrashThreads];   // per thread: [0, completed) decided
    std::atomic<std::uint64_t> durable_end;                   // log bytes known to be fsynced
};

struct CrashLoopOptions {
    int iterations = 30;
    bool power_loss = false;      // also lose a random part of the unsynced log tail after each kill
    std::uint64_t seed = 1;
    int max_delay_us = 25000;     // each child is killed after a random 0..max_delay_us
    std::size_t child_pool_frames = 16;
    int leaf_max = 6;
    int internal_max = 6;
    int checkpoint_every = 15;    // transactions (of thread 0)
    int threads = 1;              // workload threads in the child (each with its own keys)

    // On every other iteration, wait until the child has finished at least one
    // transaction (at most 10 s) before the random delay starts. The other
    // iterations still kill at any moment, including during the child's
    // recovery. Without this, a slow machine (sanitizers, a loaded CI runner)
    // could kill every child before it did anything, and the test would
    // check nothing.
    bool ensure_progress = true;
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
                                        const CrashLoopOptions& opt, const std::uint64_t* start,
                                        SharedProgress* shared) {
    DatabaseOptions o;
    o.pool_frames = opt.child_pool_frames;
    o.durable_observer = [shared](lsn_t end) { shared->durable_end.store(end); };
    Database db(prefix, o);
    BPlusTree tree(db.Bpm(), header);

    auto worker = [&](int t) {
        for (std::uint64_t i = start[t];; ++i) {
            RunTxn(db, tree, ThreadSeed(opt.seed, t), i, KeyBase(t));
            shared->completed[t].store(i + 1);
            if (t == 0 && static_cast<int>(i % opt.checkpoint_every) == opt.checkpoint_every - 1) {
                db.Checkpoint();   // waits for the other threads' running operations
            }
        }
    };
    std::vector<std::thread> threads;
    for (int t = 1; t < opt.threads; ++t) {
        threads.emplace_back(worker, t);
    }
    worker(0);   // never returns: the parent kills the whole process
    std::abort();
}

// After every kill the parent recovers a COPY of the files (so the original
// keeps its crashed state for the next child, which recovers it itself and
// may be killed while doing so) and checks contents and tree integrity.
inline CrashLoopResult RunCrashLoop(const std::string& prefix, const CrashLoopOptions& opt) {
    CrashLoopResult result;
    if (opt.threads < 1 || opt.threads > kMaxCrashThreads) {
        result.error = "threads must be 1.." + std::to_string(kMaxCrashThreads);
        return result;
    }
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
    // An LSN, not a file offset: since M9 the log can be truncated, and LSN x
    // then sits at file offset header + (x - base).
    shared->durable_end.store(LogManager::EndLsnOf(prefix + ".wal"));

    std::mt19937_64 rng(opt.seed);
    std::uniform_int_distribution<int> delay_us(0, opt.max_delay_us);
    std::uint64_t start[kMaxCrashThreads] = {};

    for (int it = 0; it < opt.iterations && result.error.empty(); ++it) {
        for (int t = 0; t < opt.threads; ++t) {
            shared->completed[t].store(start[t]);
        }

        std::fflush(nullptr);
        pid_t pid = ::fork();
        if (pid == 0) {
            CrashLoopChild(prefix, header, opt, start, shared);
        }
        int status = 0;
        bool reaped = false;   // true if the child already exited on its own
        if (opt.ensure_progress && it % 2 == 1) {
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                bool progressed = false;
                for (int t = 0; t < opt.threads; ++t) {
                    progressed = progressed || shared->completed[t].load() > start[t];
                }
                if (progressed) {
                    break;
                }
                if (::waitpid(pid, &status, WNOHANG) == pid) {
                    reaped = true;   // keep its real exit status for the error message
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }
        if (!reaped) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
        if (!(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
            std::string how = WIFSIGNALED(status) ? "killed by signal " + std::to_string(WTERMSIG(status))
                            : WIFEXITED(status)   ? "exited with code " + std::to_string(WEXITSTATUS(status))
                                                  : "status " + std::to_string(status);
            result.error = "iteration " + std::to_string(it) + ": child died some other way (" + how +
                           "); SIGABRT (6) usually means an uncaught exception, see stderr";
            break;
        }
        ++result.kills;

        if (opt.power_loss) {
            // Bytes before durable_end were fsynced and survive. Of the bytes
            // after it (written to the OS but not synced), a power cut may keep
            // any prefix: cut the file at a random point in between. A cut
            // inside a record leaves a torn tail for recovery to detect.
            std::uint64_t cut = 0;
            try {
                cut = SimulatePowerLoss(prefix + ".wal", shared->durable_end.load(), rng);
            } catch (const std::exception& e) {
                result.error = e.what();
                break;
            }
            // After a real power failure, whatever survived IS on the disk: a
            // second failure cannot take it away. Without this, a child killed
            // before it even opens the log leaves the old durable end in place,
            // and the next cut could remove bytes this cut kept, e.g. the commit
            // of an in-flight transaction that the check below then counted as
            // done (seen once in 1,500 runs as "matches done - 1").
            shared->durable_end.store(cut);
        }

        std::uint64_t done[kMaxCrashThreads];
        for (int t = 0; t < opt.threads; ++t) {
            done[t] = shared->completed[t].load();
        }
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
            auto all = ReadAll(tree);
            // Each thread's keys are checked on their own: thread t may have had
            // one unacknowledged committed transaction, independently of the others.
            for (int t = 0; t < opt.threads && result.error.empty(); ++t) {
                std::map<std::int64_t, std::int64_t> actual(all.lower_bound(KeyBase(t)),
                                                             all.lower_bound(KeyBase(t + 1)));
                std::uint64_t seed_t = ThreadSeed(opt.seed, t);
                if (actual == ExpectedAfter(seed_t, done[t], KeyBase(t))) {
                    start[t] = done[t];
                } else if (actual == ExpectedAfter(seed_t, done[t] + 1, KeyBase(t))) {
                    start[t] = done[t] + 1;
                    ++result.in_flight_committed;
                } else {
                    result.error = "iteration " + std::to_string(it) + ", thread " + std::to_string(t) +
                                   ": contents match neither " + std::to_string(done[t]) + " nor " +
                                   std::to_string(done[t] + 1) + " finished transactions" +
                                   DescribeMismatch(actual, seed_t, done[t], KeyBase(t), rs);
                    // Keep the crashed files (not the recovered copy) for a post-mortem.
                    CopyDatabaseFiles(prefix, prefix + "_failed");
                }
            }
            if (!result.error.empty()) {
                break;
            }
        }
        result.transactions = 0;
        for (int t = 0; t < opt.threads; ++t) {
            result.transactions += start[t];
        }
    }

    ::munmap(shared, sizeof(SharedProgress));
    RemoveDatabaseFiles(verify);
    RemoveDatabaseFiles(prefix);
    return result;
}

}  // namespace crashtest
}  // namespace minidb
