// SQL layer (M6): does the planner pick the faster plan, and what does SQL cost?
//
//   ./build/bench_sql [rows=100000] [reps=5]
//
// 1. Range predicates `age BETWEEN 0 AND x` of growing selectivity on a
//    table with an index on age. For each: the plan the planner picks
//    (EXPLAIN), and the measured time of BOTH alternatives, run directly
//    through the storage layer (TableManager): an index range scan and a full
//    scan, each counting the matching rows. The planner is "right" when its
//    choice is within 10% of the faster one. The SQL query's own time is
//    shown too.
// 2. A selective join, in a database with an index on the join column
//    (index nested loop possible) and in one without (nested loop).
// 3. What SQL costs: point lookups and single-row INSERTs per second
//    (parse + bind + plan + execute, autocommit).
// One thread, fsync off, 16 MB pool (the tables fit); medians of `reps` runs.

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
#include "minidb/sql/session.h"

using namespace minidb;

namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

sql::QueryResult Must(sql::Session& s, const std::string& q) {
    sql::QueryResult r = s.Execute(q);
    if (!r.ok) {
        std::fprintf(stderr, "FAILED: %s\n  %s\n", q.c_str(), r.error.c_str());
        std::exit(1);
    }
    return r;
}

void Load(sql::Session& s, std::int64_t rows, bool indexes) {
    Must(s, "CREATE TABLE users (id INTEGER NOT NULL, age INTEGER, city VARCHAR(12), note VARCHAR(30))");
    Must(s, "CREATE TABLE orders (id INTEGER NOT NULL, user_id INTEGER, amount INTEGER)");
    Must(s, "CREATE UNIQUE INDEX users_id ON users (id)");
    if (indexes) {
        Must(s, "CREATE INDEX users_age ON users (age)");
        Must(s, "CREATE INDEX orders_user ON orders (user_id)");
    }
    std::mt19937_64 rng(1);
    static const char* kCities[] = {"pune", "delhi", "mumbai", "goa"};
    std::string batch;
    for (std::int64_t i = 0; i < rows; ++i) {
        batch += (batch.empty() ? "" : ", ") + std::string("(") + std::to_string(i) + ", " +
                 std::to_string(rng() % 1000) + ", '" + kCities[rng() % 4] + "', 'row " + std::to_string(i) + "')";
        if (batch.size() > 20000 || i == rows - 1) {
            Must(s, "INSERT INTO users VALUES " + batch);
            batch.clear();
        }
    }
    for (std::int64_t i = 0; i < rows; ++i) {
        batch += (batch.empty() ? "" : ", ") + std::string("(") + std::to_string(i) + ", " +
                 std::to_string(rng() % static_cast<std::uint64_t>(rows)) + ", " + std::to_string(rng() % 500) + ")";
        if (batch.size() > 20000 || i == rows - 1) {
            Must(s, "INSERT INTO orders VALUES " + batch);
            batch.clear();
        }
    }
    Must(s, "ANALYZE");
}

template <typename F>
double Median(int reps, F fn) {
    std::vector<double> runs;
    for (int r = 0; r < reps; ++r) {
        auto t = Clock::now();
        fn();
        runs.push_back(MsSince(t));
    }
    return bench::Median(runs);
}

// The leaf of an EXPLAIN plan, without estimates: "IndexScan users_age on users".
std::string AccessOf(sql::Session& s, const std::string& q) {
    std::string plan = Must(s, "EXPLAIN " + q).plan;
    std::size_t pos = plan.rfind("-> ");
    std::string line = pos == std::string::npos ? plan.substr(0, plan.find('\n')) : plan.substr(pos + 3);
    return line.substr(0, line.find("  "));
}

}  // namespace


int main(int argc, char** argv) {
    std::int64_t rows = argc > 1 ? std::atoll(argv[1]) : 100000;
    int reps = argc > 2 ? std::atoi(argv[2]) : 5;
    const std::string pa = "bench_sql_a_" + std::to_string(::getpid());
    const std::string pb = "bench_sql_b_" + std::to_string(::getpid());
    crashtest::RemoveDatabaseFiles(pa);
    crashtest::RemoveDatabaseFiles(pb);
    DatabaseOptions o;
    o.fsync = false;
    o.pool_frames = 4096;
    {
        Database da(pa, o), dbb(pb, o);
        sql::Session a(&da), b(&dbb);
        Load(a, rows, true);
        Load(b, rows, false);
        std::printf("# bench_sql: %lld rows per table, %d reps (median), fsync off, 1 thread, pool 4096 frames\n",
                    static_cast<long long>(rows), reps);

        TableInfo* users = da.Catalog()->GetTable("users");
        IndexInfo* by_age = da.Catalog()->GetIndex("users_age");
        TableManager tm(da.Catalog(), da.Locks());
        std::printf("users: %zu heap pages for %lld rows\n", users->heap->NumPages(), static_cast<long long>(rows));

        std::printf("\n## 1. Range predicate: the planner's choice vs both measured alternatives\n");
        std::printf("| WHERE age BETWEEN 0 AND x | rows | planner chose | index scan ms | full scan ms | right? | SQL query ms |\n");
        std::printf("|---|---|---|---|---|---|---|\n");
        int right = 0, total = 0;
        for (int hi : {0, 4, 19, 49, 99, 199, 299, 399, 599, 999}) {
            std::string q = "SELECT COUNT(*) FROM users WHERE age BETWEEN 0 AND " + std::to_string(hi);
            std::string choice = AccessOf(a, q);
            std::int64_t n1 = 0, n2 = 0;
            double t_index = Median(reps, [&] {
                Transaction* t = da.Begin();
                n1 = 0;
                tm.IndexScanEach(t, by_age, {Value::Integer(0)}, {Value::Integer(hi)}, [&](RID, const Row&) {
                    ++n1;
                    return true;
                });
                da.Commit(t);
            });
            double t_scan = Median(reps, [&] {
                Transaction* t = da.Begin();
                n2 = 0;
                tm.ScanEach(t, users, [&](RID, const Row& row) {
                    n2 += !row[1].is_null && row[1].integer >= 0 && row[1].integer <= hi;
                    return true;
                });
                da.Commit(t);
            });
            double t_sql = Median(reps, [&] { Must(a, q); });
            bool chose_index = choice.rfind("IndexScan", 0) == 0;
            double chosen = chose_index ? t_index : t_scan;
            bool ok = chosen <= std::min(t_index, t_scan) * 1.10;
            right += ok;
            ++total;
            std::printf("| %d | %lld | %s | %.2f | %.2f | %s | %.2f |\n", hi, static_cast<long long>(n1),
                        chose_index ? "index scan" : "full scan", t_index, t_scan, ok ? "yes" : "NO", t_sql);
            if (n1 != n2) std::printf("WRONG: %lld vs %lld\n", static_cast<long long>(n1), static_cast<long long>(n2));
        }
        std::printf("\nPlanner's choice within 10%% of the faster alternative: %d / %d\n", right, total);

        std::printf("\n## 2. Join: users with a selective filter, joined to orders\n");
        std::printf("| WHERE u.age BETWEEN 0 AND x | plan with an index on orders.user_id | ms | plan without | ms |\n");
        std::printf("|---|---|---|---|---|\n");
        for (int ages : {0, 9, 99}) {
            std::string q = "SELECT COUNT(*) FROM users u JOIN orders o ON u.id = o.user_id WHERE u.age BETWEEN 0 AND " +
                            std::to_string(ages);
            auto join_kind = [&](sql::Session& s) {
                std::string p = Must(s, "EXPLAIN " + q).plan;
                return p.find("IndexNestedLoopJoin") != std::string::npos ? "IndexNestedLoopJoin" : "NestedLoopJoin";
            };
            int jr = std::max(1, reps / 2);
            std::printf("| %d | %s | %.2f | %s | %.2f |\n", ages, join_kind(a), Median(jr, [&] { Must(a, q); }),
                        join_kind(b), Median(jr, [&] { Must(b, q); }));
        }

        std::printf("\n## 3. What SQL costs (one thread, autocommit)\n| measurement | result |\n|---|---|\n");
        std::mt19937_64 rng(5);
        const int lookups = 5000;
        double us = Median(reps, [&] {
            for (int i = 0; i < lookups; ++i) {
                Must(a, "SELECT * FROM users WHERE id = " + std::to_string(rng() % static_cast<std::uint64_t>(rows)));
            }
        }) * 1000.0 / lookups;
        std::printf("| SELECT * FROM users WHERE id = k (parse, bind, plan, execute), us per query | %.1f |\n", us);
        int base = 0;
        double ms = Median(reps, [&] {
            for (int i = 0; i < 2000; ++i) {
                Must(a, "INSERT INTO users VALUES (" + std::to_string(rows * 10 + base++) + ", 5, 'goa', 'x')");
            }
        });
        std::printf("| single-row INSERT statements per second (table with 2 indexes) | %.0f |\n", 2000.0 / (ms / 1000.0));
    }
    crashtest::RemoveDatabaseFiles(pa);
    crashtest::RemoveDatabaseFiles(pb);
    return 0;
}
