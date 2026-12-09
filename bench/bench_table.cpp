// Tables and secondary indexes (M5).
//
//   ./build/bench_table [rows=100000] [reps=3]
//
// One table  users(id INTEGER NOT NULL, city VARCHAR(16), age INTEGER, note VARCHAR(40)),
// rows of ~70 bytes, one thread, fsync OFF (the cost of indexes, not of the
// disk; with fsync each commit adds one fsync), 1000 rows per transaction.
//
// 1. Insert throughput with 0, 1 and 2 secondary indexes
//      (by_id UNIQUE on id; by_city on (city, age)).
// 2. Point lookup  WHERE id = k:  index scan vs full table scan.
// 3. Range query   WHERE age BETWEEN a AND b on an index on (age), for
//    selectivities 0.1% .. 100%: index scan (one heap fetch per row, in index
//    order) vs full scan (every row, in heap order). This is the trade-off the
//    M6 planner (EXPLAIN) has to make.
// Pool: 1024 frames (4 MB) in a first run, 64 frames (256 KB, the table does
// not fit, so heap fetches go to the OS page cache) in a second.
// Each cell: median of `reps` runs.

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "../engine/tests/crash_workload.h"
#include "bench_util.h"
#include "minidb/database.h"
#include "minidb/table_manager.h"

using namespace minidb;

namespace {

using Clock = std::chrono::steady_clock;

double Seconds(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

Schema UsersSchema() {
    return Schema({Column::Integer("id", false), Column::Varchar("city", 16), Column::Integer("age"),
                   Column::Varchar("note", 40)});
}

Row MakeRow(std::int64_t id, std::mt19937_64& rng) {
    static const char* kCities[] = {"pune", "delhi", "mumbai", "chennai", "kolkata", "jaipur", "indore", "surat"};
    return {Value::Integer(id), Value::Varchar(kCities[rng() % 8]), Value::Integer(static_cast<std::int64_t>(rng() % 1000)),
            Value::Varchar("note for row " + std::to_string(id))};
}

struct Loaded {
    std::string prefix;
    double insert_rows_per_sec;
};

// Creates a table with `indexes` indexes (0, 1 or 2, + age when `age_index`)
// and inserts `rows` rows; returns the insert rate.
double Load(const std::string& prefix, std::size_t pool, int indexes, bool age_index, std::int64_t rows) {
    crashtest::RemoveDatabaseFiles(prefix);
    DatabaseOptions o;
    o.pool_frames = pool;
    o.fsync = false;
    Database db(prefix, o);
    TableInfo* t = db.Catalog()->CreateTable("users", UsersSchema());
    if (indexes >= 1) db.Catalog()->CreateIndex("by_id", "users", {"id"}, true);
    if (indexes >= 2) db.Catalog()->CreateIndex("by_city", "users", {"city", "age"}, false);
    if (age_index) db.Catalog()->CreateIndex("by_age", "users", {"age"}, false);
    TableManager tm(db.Catalog(), db.Locks());
    std::mt19937_64 rng(42);
    auto start = Clock::now();
    for (std::int64_t i = 0; i < rows;) {
        Transaction* txn = db.Begin();
        for (int k = 0; k < 1000 && i < rows; ++k, ++i) tm.Insert(txn, t, MakeRow(i, rng));
        db.Commit(txn);
    }
    return static_cast<double>(rows) / Seconds(start);
}

}  // namespace


int main(int argc, char** argv) {
    std::int64_t rows = argc > 1 ? std::atoll(argv[1]) : 100000;
    int reps = argc > 2 ? std::atoi(argv[2]) : 3;
    const std::string prefix = "bench_table_" + std::to_string(::getpid());

    std::printf("# bench_table: %lld rows, %d reps (median), 1000 rows per transaction, fsync off, 1 thread\n",
                static_cast<long long>(rows), reps);

    // 1. Insert throughput.
    std::printf("\n## Insert throughput (pool 1024 frames)\n| secondary indexes | rows/sec |\n|---|---|\n");
    for (int indexes = 0; indexes <= 2; ++indexes) {
        std::vector<double> runs;
        for (int r = 0; r < reps; ++r) runs.push_back(Load(prefix, 1024, indexes, false, rows));
        std::printf("| %d | %.0f |\n", indexes, bench::Median(runs));
    }

    for (std::size_t pool : {std::size_t{1024}, std::size_t{64}}) {
        Load(prefix, pool, 1, true, rows);   // by_id and by_age
        DatabaseOptions o;
        o.pool_frames = pool;
        o.fsync = false;
        Database db(prefix, o);
        TableInfo* t = db.Catalog()->GetTable("users");
        IndexInfo* by_id = db.Catalog()->GetIndex("by_id");
        IndexInfo* by_age = db.Catalog()->GetIndex("by_age");
        TableManager tm(db.Catalog(), db.Locks());
        std::printf("\n## Pool %zu frames (%zu KB); table %zu heap pages\n", pool, pool * 4,
                    t->heap->NumPages());

        // 2. Point lookups.
        std::mt19937_64 rng(7);
        const int lookups = 2000;
        std::vector<double> idx_runs, scan_runs;
        for (int r = 0; r < reps; ++r) {
            Transaction* txn = db.Begin();
            auto start = Clock::now();
            std::size_t found = 0;
            for (int q = 0; q < lookups; ++q) {
                Value k = Value::Integer(static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(rows)));
                found += tm.IndexScan(txn, by_id, {k}, {k}).size();
            }
            idx_runs.push_back(Seconds(start) * 1e6 / lookups);
            if (found != static_cast<std::size_t>(lookups)) std::printf("WRONG: index lookups found %zu\n", found);

            start = Clock::now();
            const int scans = 5;
            for (int q = 0; q < scans; ++q) {
                std::int64_t k = static_cast<std::int64_t>(rng() % static_cast<std::uint64_t>(rows));
                std::size_t hits = 0;
                for (const auto& [rid, row] : tm.Scan(txn, t)) hits += row[0].integer == k;
                if (hits != 1) std::printf("WRONG: scan found %zu\n", hits);
            }
            scan_runs.push_back(Seconds(start) * 1e6 / scans);
            db.Commit(txn);
        }
        std::printf("\n| point lookup WHERE id = k | us per query |\n|---|---|\n");
        std::printf("| index scan on by_id | %.1f |\n| full table scan | %.0f |\n", bench::Median(idx_runs),
                    bench::Median(scan_runs));

        // 3. Range queries at several selectivities.
        std::printf("\n| WHERE age BETWEEN 0 AND x | rows | index scan ms | full scan ms | index/scan |\n|---|---|---|---|---|\n");
        for (std::int64_t hi : {0LL, 9LL, 99LL, 299LL, 999LL}) {   // ~0.1%, 1%, 10%, 30%, 100%
            std::vector<double> ir, sr;
            std::size_t n = 0;
            for (int r = 0; r < reps; ++r) {
                Transaction* txn = db.Begin();
                auto start = Clock::now();
                n = tm.IndexScan(txn, by_age, {Value::Integer(0)}, {Value::Integer(hi)}).size();
                ir.push_back(Seconds(start) * 1e3);
                start = Clock::now();
                std::size_t m = 0;
                for (const auto& [rid, row] : tm.Scan(txn, t)) m += row[2].integer >= 0 && row[2].integer <= hi;
                sr.push_back(Seconds(start) * 1e3);
                if (m != n) std::printf("WRONG: %zu vs %zu\n", n, m);
                db.Commit(txn);
            }
            std::printf("| %lld (%.1f%%) | %zu | %.2f | %.2f | %.2fx |\n", static_cast<long long>(hi),
                        100.0 * static_cast<double>(n) / static_cast<double>(rows), n, bench::Median(ir),
                        bench::Median(sr), bench::Median(ir) / bench::Median(sr));
        }
    }
    crashtest::RemoveDatabaseFiles(prefix);
    return 0;
}
