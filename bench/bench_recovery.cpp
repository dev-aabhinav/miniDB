// Recovery time vs. log size.
//
//   ./build/bench_recovery [sizes_mb=1,4,16,64] [reps=3] [loser_ops=1000]
//
// For each target size S:
//   1. A child process opens a fresh database (one checkpoint at open), then
//      commits transactions of 50 random inserts each until the log holds S MB
//      after that checkpoint, starts one more transaction with `loser_ops`
//      inserts that never commits, forces the log, and kills itself (SIGKILL).
//      The pool is large enough that no data page is ever written, so recovery
//      must redo everything since the checkpoint: the worst case.
//      (fsync is off while generating, only to make generation fast; the
//      written log survives SIGKILL because it is in the OS page cache.)
//   2. The parent recovers `reps` fresh copies of the crashed files and reports
//      the median time of each phase, with the OS page cache warm and with it
//      dropped (fadvise DONTNEED after fsync), so cold = log read from the device.

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "../engine/tests/crash_workload.h"
#include "bench_util.h"
#include "minidb/b_plus_tree.h"
#include "minidb/database.h"

using namespace minidb;

namespace {

void DropFromOsCache(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) return;
    ::fsync(fd);
    ::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    ::close(fd);
}

void Generate(const std::string& prefix, std::uint64_t target_bytes, int loser_ops) {
    crashtest::RemoveDatabaseFiles(prefix);
    page_id_t header;
    {
        Database db(prefix);
        Transaction* t = db.Begin();
        BPlusTree tree(db.Bpm(), kInvalidPageId, kLeafCapacity, kInternalCapacity, t);
        header = tree.HeaderPageId();
        db.Commit(t);
    }

    std::fflush(nullptr);
    pid_t pid = ::fork();
    if (pid == 0) {
        DatabaseOptions o;
        o.pool_frames = 65536;   // 256 MB: nothing is ever evicted
        o.fsync = false;
        auto* db = new Database(prefix, o);   // never deleted: we crash with it open
        BPlusTree tree(db->Bpm(), header);
        std::mt19937_64 rng(42);
        std::uniform_int_distribution<std::int64_t> key(0, 1LL << 40);
        lsn_t start = db->Log()->NextLsn();
        while (db->Log()->NextLsn() - start < target_bytes) {
            Transaction* t = db->Begin();
            for (int i = 0; i < 50; ++i) {
                std::int64_t k = key(rng);
                tree.Insert(k, k, t);
            }
            db->Commit(t);
        }
        Transaction* loser = db->Begin();
        for (int i = 0; i < loser_ops; ++i) {
            std::int64_t k = key(rng);
            tree.Insert(k, k, loser);
        }
        db->Log()->FlushAll();
        ::kill(::getpid(), SIGKILL);
    }
    int status;
    ::waitpid(pid, &status, 0);
}

struct Phase {
    std::vector<double> analysis, redo, undo, total;
};

}  // namespace


int main(int argc, char** argv) {
    std::vector<std::uint64_t> sizes_mb{1, 4, 16, 64};
    if (argc > 1) {
        sizes_mb.clear();
        std::stringstream ss(argv[1]);
        std::string item;
        while (std::getline(ss, item, ',')) sizes_mb.push_back(std::strtoull(item.c_str(), nullptr, 10));
    }
    const int reps = (argc > 2) ? std::atoi(argv[2]) : 3;
    const int loser_ops = (argc > 3) ? std::atoi(argv[3]) : 1000;

    std::printf("# bench_recovery: reps=%d (median reported), loser transaction of %d inserts, "
                "real node sizes, pool 1024 frames for recovery\n", reps, loser_ops);
    std::printf("# compiler %s, %s\n", __VERSION__,
#ifdef NDEBUG
                "NDEBUG (Release)"
#else
                "asserts ON (not a Release build!)"
#endif
    );
    // Log volume per operation (in-process, no crash): how many log bytes one
    // random insert costs with byte-range page logging.
    {
        const std::string vol = "bench_recovery_volume_" + std::to_string(::getpid());
        crashtest::RemoveDatabaseFiles(vol);
        {
            DatabaseOptions o;
            o.pool_frames = 65536;
            o.fsync = false;
            Database db(vol, o);
            Transaction* t = db.Begin();
            BPlusTree tree(db.Bpm(), kInvalidPageId, kLeafCapacity, kInternalCapacity, t);
            db.Commit(t);
            std::mt19937_64 rng(7);
            std::uniform_int_distribution<std::int64_t> key(0, 1LL << 40);
            const int n = 20000;
            std::uint64_t before = db.Log()->BytesAppended();
            std::uint64_t records_before = db.Log()->NumRecords();
            for (int i = 0; i < n; i += 50) {
                Transaction* txn = db.Begin();
                for (int j = 0; j < 50; ++j) {
                    std::int64_t k = key(rng);
                    tree.Insert(k, k, txn);
                }
                db.Commit(txn);
            }
            std::printf("# log volume: %.0f bytes and %.2f records per random insert (%d inserts in transactions of 50, %d keys/leaf max)\n",
                        static_cast<double>(db.Log()->BytesAppended() - before) / n,
                        static_cast<double>(db.Log()->NumRecords() - records_before) / n, n, kLeafCapacity);
        }
        crashtest::RemoveDatabaseFiles(vol);
    }

    std::printf("| log after checkpoint | records | pages redone | loser ops undone | OS cache | analysis ms | redo ms | undo ms | total ms |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|\n");

    const std::string prefix = "bench_recovery_" + std::to_string(::getpid());
    const std::string copy = prefix + "_copy";

    for (std::uint64_t mb : sizes_mb) {
        Generate(prefix, mb << 20, loser_ops);

        for (bool cold : {false, true}) {
            Phase p;
            RecoveryStats last;
            for (int r = 0; r < reps; ++r) {
                crashtest::CopyDatabaseFiles(prefix, copy);
                if (cold) {
                    for (const char* ext : {".db", ".wal", ".master"}) DropFromOsCache(copy + ext);
                }
                Database db(copy);
                last = db.LastRecovery();
                p.analysis.push_back(last.analysis_ms);
                p.redo.push_back(last.redo_ms);
                p.undo.push_back(last.undo_ms);
                p.total.push_back(last.total_ms);
            }
            std::printf("| %.1f MB | %llu | %llu | %llu | %s | %.1f | %.1f | %.1f | %.1f |\n",
                        static_cast<double>(last.log_bytes_scanned) / (1 << 20),
                        static_cast<unsigned long long>(last.records_scanned),
                        static_cast<unsigned long long>(last.redo_applied),
                        static_cast<unsigned long long>(last.undo_logical),
                        cold ? "dropped" : "warm",
                        bench::Median(p.analysis), bench::Median(p.redo),
                        bench::Median(p.undo), bench::Median(p.total));
            std::fflush(stdout);
        }
        crashtest::RemoveDatabaseFiles(copy);
    }
    crashtest::RemoveDatabaseFiles(prefix);
    return 0;
}
