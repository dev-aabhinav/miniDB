// Differential testing of the SQL layer (M6).
//
// Random data (with NULLs) and hundreds of random queries. Every result is
// compared with a brute-force reference written independently here: its own
// three-valued logic, its own sorting, its own join. Whatever plan the planner
// picks (index ranges, sort elimination, row budgets, join order, index
// nested loops), the answer must be the reference's answer.

#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "crash_workload.h"
#include "minidb/database.h"
#include "minidb/sql/session.h"
#include "table_test_util.h"

namespace minidb {
namespace sql {
namespace {

using Int = std::optional<std::int64_t>;
using Str = std::optional<std::string>;

struct R1 {   // t1(id, a, b, s)
    std::int64_t id;
    Int a, b;
    Str s;
};
struct R2 {   // t2(id, t1_id, c)
    std::int64_t id;
    Int t1_id, c;
};

enum class T { kF, kT, kU };   // false, true, unknown

T And(T x, T y) {
    if (x == T::kF || y == T::kF) return T::kF;
    if (x == T::kU || y == T::kU) return T::kU;
    return T::kT;
}
T Or(T x, T y) {
    if (x == T::kT || y == T::kT) return T::kT;
    if (x == T::kU || y == T::kU) return T::kU;
    return T::kF;
}
T Not(T x) { return x == T::kU ? T::kU : (x == T::kT ? T::kF : T::kT); }

template <typename V>
T Cmp(const std::optional<V>& v, const std::string& op, const std::optional<V>& lit) {
    if (!v || !lit) return T::kU;
    bool r = op == "=" ? *v == *lit : op == "!=" ? *v != *lit : op == "<" ? *v < *lit
           : op == "<=" ? *v <= *lit : op == ">" ? *v > *lit : *v >= *lit;
    return r ? T::kT : T::kF;
}

// A random condition on t1 (or t2), as SQL text plus a reference evaluator.
struct Pred {
    std::string sql;
    std::function<T(const R1&)> eval1;
    std::function<T(const R2&)> eval2;
};

class Gen {
public:
    explicit Gen(std::uint64_t seed) : r_(seed) {}
    std::mt19937_64& Rng() { return r_; }
    int Pick(int n) { return static_cast<int>(r_() % static_cast<std::uint64_t>(n)); }

    Int SmallInt(int lo, int hi, int null_one_in) {
        if (null_one_in > 0 && Pick(null_one_in) == 0) return std::nullopt;
        return lo + Pick(hi - lo + 1);
    }
    Str SmallStr(int null_one_in) {
        static const char* kWords[] = {"", "a", "ab", "abc", "b", "ba", "bb", "z"};
        if (null_one_in > 0 && Pick(null_one_in) == 0) return std::nullopt;
        return std::string(kWords[Pick(8)]);
    }
    std::string Op() {
        static const char* kOps[] = {"=", "!=", "<", "<=", ">", ">="};
        return kOps[Pick(6)];
    }
    static std::string Lit(const Int& v) { return v ? std::to_string(*v) : "NULL"; }
    static std::string Lit(const Str& v) { return v ? "'" + *v + "'" : "NULL"; }

    // Conditions on t1's columns (prefix "t1." if qualified).
    Pred P1(int depth, const std::string& q = "") {
        int kind = depth <= 0 ? Pick(4) : Pick(8);
        switch (kind) {
            case 0: {   // a op lit
                std::string op = Op();
                Int lit = SmallInt(-6, 6, 12);
                return {q + "a " + op + " " + Lit(lit), [=](const R1& r) { return Cmp(r.a, op, lit); }, nullptr};
            }
            case 1: {   // b BETWEEN x AND y
                Int lo = SmallInt(-2, 22, 0), hi = SmallInt(-2, 22, 0);
                return {q + "b BETWEEN " + Lit(lo) + " AND " + Lit(hi),
                        [=](const R1& r) { return And(Cmp(r.b, ">=", lo), Cmp(r.b, "<=", hi)); }, nullptr};
            }
            case 2: {   // s op 'lit'
                std::string op = Op();
                Str lit = SmallStr(12);
                return {q + "s " + op + " " + Lit(lit), [=](const R1& r) { return Cmp(r.s, op, lit); }, nullptr};
            }
            case 3: {   // IS [NOT] NULL, or id range
                if (Pick(2) == 0) {
                    bool neg = Pick(2) == 0;
                    int col = Pick(3);
                    std::string name = col == 0 ? "a" : col == 1 ? "b" : "s";
                    return {q + name + (neg ? " IS NOT NULL" : " IS NULL"),
                            [=](const R1& r) {
                                bool is_null = col == 0 ? !r.a : col == 1 ? !r.b : !r.s;
                                return (neg ? !is_null : is_null) ? T::kT : T::kF;
                            },
                            nullptr};
                }
                std::string op = Op();
                Int lit = SmallInt(0, 300, 0);
                return {q + "id " + op + " " + Lit(lit),
                        [=](const R1& r) { return Cmp(Int(r.id), op, lit); }, nullptr};
            }
            case 4:
            case 5: {
                Pred x = P1(depth - 1, q), y = P1(depth - 1, q);
                return {"(" + x.sql + " AND " + y.sql + ")",
                        [=](const R1& r) { return And(x.eval1(r), y.eval1(r)); }, nullptr};
            }
            case 6: {
                Pred x = P1(depth - 1, q), y = P1(depth - 1, q);
                return {"(" + x.sql + " OR " + y.sql + ")",
                        [=](const R1& r) { return Or(x.eval1(r), y.eval1(r)); }, nullptr};
            }
            default: {
                Pred x = P1(depth - 1, q);
                return {"NOT (" + x.sql + ")", [=](const R1& r) { return Not(x.eval1(r)); }, nullptr};
            }
        }
    }

    Pred P2(const std::string& q) {   // a simple condition on t2.c
        std::string op = Op();
        Int lit = SmallInt(0, 10, 10);
        return {q + "c " + op + " " + Lit(lit), nullptr, [=](const R2& r) { return Cmp(r.c, op, lit); }};
    }

private:
    std::mt19937_64 r_;
};

// MINIDB_SQL_SEED shifts every seed, for long runs over many random cases:
//   for i in $(seq 1 100); do MINIDB_SQL_SEED=$i ./build/unit_tests --gtest_filter='SqlDifferential*'; done
std::uint64_t Seed(std::uint64_t base) {
    const char* env = std::getenv("MINIDB_SQL_SEED");
    return base + (env != nullptr ? std::strtoull(env, nullptr, 10) * 1000003ULL : 0);
}

// Reference ordering: NULL first ascending, last descending.
template <typename V>
int CmpNull(const std::optional<V>& x, const std::optional<V>& y) {
    if (!x || !y) return (x ? 1 : 0) - (y ? 1 : 0);
    return *x < *y ? -1 : (*y < *x ? 1 : 0);
}


class SqlDifferentialTest : public ::testing::Test {
protected:
    void SetUp() override {
        prefix_ = "sql_diff_" + std::to_string(::getpid()) + "_" +
                  ::testing::UnitTest::GetInstance()->current_test_info()->name();
        crashtest::RemoveDatabaseFiles(prefix_);
        DatabaseOptions o;
        o.pool_frames = 128;
        db_ = std::make_unique<Database>(prefix_, o);
        s_ = std::make_unique<Session>(db_.get());
    }
    void TearDown() override {
        s_.reset();
        db_.reset();
        crashtest::RemoveDatabaseFiles(prefix_);
    }
    QueryResult Ok(const std::string& sql) {
        QueryResult r = s_->Execute(sql);
        EXPECT_TRUE(r.ok) << sql << " -> " << r.error;
        return r;
    }
    static std::string Show(const Value& v) { return v.ToString(); }

    void Load(Gen& g, int n1, int n2, bool indexes) {
        Ok("CREATE TABLE t1 (id INTEGER NOT NULL, a INTEGER, b INTEGER, s VARCHAR(4))");
        Ok("CREATE TABLE t2 (id INTEGER NOT NULL, t1_id INTEGER, c INTEGER)");
        if (indexes) {
            Ok("CREATE UNIQUE INDEX t1_id ON t1 (id)");
            Ok("CREATE INDEX t1_ab ON t1 (a, b)");
            Ok("CREATE INDEX t1_s ON t1 (s)");
            Ok("CREATE INDEX t1_b ON t1 (b)");
            Ok("CREATE INDEX t2_t1 ON t2 (t1_id)");
        }
        for (int i = 0; i < n1; ++i) {
            R1 r{i, g.SmallInt(-5, 5, 8), g.SmallInt(0, 20, 8), g.SmallStr(8)};
            t1_.push_back(r);
            Ok("INSERT INTO t1 VALUES (" + std::to_string(r.id) + ", " + Gen::Lit(r.a) + ", " + Gen::Lit(r.b) + ", " +
               Gen::Lit(r.s) + ")");
        }
        for (int i = 0; i < n2; ++i) {
            R2 r{i, g.SmallInt(0, n1 + 10, 10), g.SmallInt(0, 10, 6)};
            t2_.push_back(r);
            Ok("INSERT INTO t2 VALUES (" + std::to_string(r.id) + ", " + Gen::Lit(r.t1_id) + ", " + Gen::Lit(r.c) + ")");
        }
        Ok("ANALYZE");
    }

    // Runs a battery of random queries and compares each with the reference.
    void CheckQueries(Gen& g, int count) {
        for (int q = 0; q < count; ++q) {
            Pred p = g.P1(3);
            int kind = g.Pick(4);
            if (kind == 0) {   // ids in order
                std::vector<std::string> expect;
                for (const R1& r : t1_) if (p.eval1(r) == T::kT) expect.push_back(std::to_string(r.id));
                QueryResult res = Ok("SELECT id FROM t1 WHERE " + p.sql + " ORDER BY id");
                std::vector<std::string> got;
                for (const Row& row : res.rows) got.push_back(Show(row[0]));
                ASSERT_EQ(got, expect) << "WHERE " << p.sql;
            } else if (kind == 1) {   // COUNT(*)
                std::int64_t n = 0;
                for (const R1& r : t1_) n += p.eval1(r) == T::kT;
                QueryResult res = Ok("SELECT COUNT(*) FROM t1 WHERE " + p.sql);
                ASSERT_EQ(res.rows.at(0)[0].integer, n) << "WHERE " << p.sql;
            } else if (kind == 2) {   // ORDER BY a column (+ id to make it total), LIMIT
                int col = g.Pick(3);
                bool desc = g.Pick(2) == 0;
                std::int64_t limit = 1 + g.Pick(20);
                std::vector<R1> rows;
                for (const R1& r : t1_) if (p.eval1(r) == T::kT) rows.push_back(r);
                std::stable_sort(rows.begin(), rows.end(), [&](const R1& x, const R1& y) {
                    int c = col == 0 ? CmpNull(x.a, y.a) : col == 1 ? CmpNull(x.b, y.b) : CmpNull(x.s, y.s);
                    if (c != 0) return desc ? c > 0 : c < 0;
                    return x.id < y.id;
                });
                if (static_cast<std::int64_t>(rows.size()) > limit) rows.resize(static_cast<std::size_t>(limit));
                std::string name = col == 0 ? "a" : col == 1 ? "b" : "s";
                QueryResult res = Ok("SELECT id FROM t1 WHERE " + p.sql + " ORDER BY " + name + (desc ? " DESC" : "") +
                                     ", id LIMIT " + std::to_string(limit));
                std::vector<std::string> got, expect;
                for (const Row& row : res.rows) got.push_back(Show(row[0]));
                for (const R1& r : rows) expect.push_back(std::to_string(r.id));
                ASSERT_EQ(got, expect) << "WHERE " << p.sql << " ORDER BY " << name << (desc ? " DESC" : "");
            } else {   // join with conditions on both sides
                Pred p1 = g.P1(2, "t1.");
                Pred p2 = g.P2("t2.");
                std::vector<std::string> expect;
                for (const R1& r : t1_) {
                    if (p1.eval1(r) != T::kT) continue;
                    for (const R2& r2 : t2_) {
                        if (r2.t1_id && *r2.t1_id == r.id && p2.eval2(r2) == T::kT) {
                            expect.push_back(std::to_string(r.id) + "|" + std::to_string(r2.id));
                        }
                    }
                }
                std::sort(expect.begin(), expect.end());
                bool swap = g.Pick(2) == 0;   // either table first in FROM
                std::string sql = swap ? "SELECT t1.id, t2.id FROM t2 JOIN t1 ON t2.t1_id = t1.id WHERE "
                                       : "SELECT t1.id, t2.id FROM t1 JOIN t2 ON t1.id = t2.t1_id WHERE ";
                QueryResult res = Ok(sql + p1.sql + " AND " + p2.sql);
                std::vector<std::string> got;
                for (const Row& row : res.rows) got.push_back(Show(row[0]) + "|" + Show(row[1]));
                std::sort(got.begin(), got.end());
                ASSERT_EQ(got, expect) << sql << p1.sql << " AND " << p2.sql;
            }
        }
    }

    std::string prefix_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<Session> s_;
    std::vector<R1> t1_;
    std::vector<R2> t2_;
};


TEST_F(SqlDifferentialTest, RandomQueriesMatchTheReferenceWithIndexes) {
    Gen g(Seed(2024));
    Load(g, 300, 400, true);
    CheckQueries(g, 600);
}

TEST_F(SqlDifferentialTest, RandomQueriesMatchTheReferenceWithoutIndexes) {
    Gen g(Seed(7));
    Load(g, 200, 200, false);
    CheckQueries(g, 300);
}

// Random UPDATEs and DELETEs applied to both the database and the reference
// model, then queries again: the tables must stay equal and consistent.
TEST_F(SqlDifferentialTest, RandomUpdatesAndDeletesMatchTheReference) {
    Gen g(Seed(99));
    Load(g, 250, 50, true);
    for (int step = 0; step < 120; ++step) {
        Pred p = g.P1(2);
        if (g.Pick(3) == 0) {
            std::int64_t n = 0;
            std::vector<R1> keep;
            for (const R1& r : t1_) {
                if (p.eval1(r) == T::kT) {
                    ++n;
                } else {
                    keep.push_back(r);
                }
            }
            t1_ = keep;
            QueryResult res = Ok("DELETE FROM t1 WHERE " + p.sql);
            ASSERT_EQ(res.affected, n) << p.sql;
        } else {
            // SET b = b + k (NULL stays NULL), s = 'x' sometimes.
            Int k = g.SmallInt(-3, 3, 0);
            bool set_s = g.Pick(2) == 0;
            std::int64_t n = 0;
            for (R1& r : t1_) {
                if (p.eval1(r) != T::kT) continue;
                ++n;
                if (r.b) r.b = *r.b + *k;
                if (set_s) r.s = std::string("x");
            }
            QueryResult res = Ok("UPDATE t1 SET b = b + " + Gen::Lit(k) + (set_s ? ", s = 'x'" : "") + " WHERE " + p.sql);
            ASSERT_EQ(res.affected, n) << p.sql;
        }
        if (step % 10 == 0) {
            ASSERT_EQ(tabletest::CheckTableConsistency(*db_, db_->Catalog()->GetTable("t1")), "") << "step " << step;
            CheckQueries(g, 20);
        }
    }
    QueryResult all = Ok("SELECT id, a, b, s FROM t1 ORDER BY id");
    ASSERT_EQ(all.rows.size(), t1_.size());
    for (std::size_t i = 0; i < t1_.size(); ++i) {
        EXPECT_EQ(Show(all.rows[i][2]), Gen::Lit(t1_[i].b)) << "id " << t1_[i].id;
        EXPECT_EQ(Show(all.rows[i][3]), Gen::Lit(t1_[i].s)) << "id " << t1_[i].id;
    }
}

}  // namespace
}  // namespace sql
}  // namespace minidb
