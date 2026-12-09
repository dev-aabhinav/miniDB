#include "minidb_server/seed.h"

#include <random>
#include <stdexcept>
#include <string>

#include "minidb/sql/session.h"

namespace minidb {
namespace server {

namespace {

void Must(sql::Session& s, const std::string& q) {
    sql::QueryResult r = s.Execute(q);
    if (!r.ok) throw std::runtime_error("seeding failed: " + r.error + "\n  in: " + q.substr(0, 200));
}

// Runs INSERT INTO <table> VALUES ... in batches of ~500 rows (one
// statement, one transaction each).
class BatchInserter {
public:
    BatchInserter(Database* db, sql::Session* s, std::string table) : db_(db), s_(s), table_(std::move(table)) {}
    ~BatchInserter() = default;
    void Add(const std::string& row) {
        batch_ += (batch_.empty() ? "" : ", ") + row;
        if (++n_ % 500 == 0) Flush();
    }
    void Flush() {
        if (!batch_.empty()) Must(*s_, "INSERT INTO " + table_ + " VALUES " + batch_);
        batch_.clear();
        // Every 20 batches (10,000 rows), a checkpoint, which truncates the
        // log (M9): the first start's log then never holds much more than
        // the last 10,000 rows' worth.
        if (++batches_ % 20 == 0) db_->Checkpoint();
    }

private:
    Database* db_;
    sql::Session* s_;
    std::string table_;
    long batches_ = 0;
    std::string batch_;
    long n_ = 0;
};

std::string Name(std::mt19937_64& r) {
    static const char* kStart[] = {"a", "be", "ca", "da", "e", "fa", "ga", "ha", "i", "ja", "ka", "la", "ma",
                                   "na", "o", "pa", "ra", "sa", "ta", "u", "va", "ya", "za"};
    static const char* kEnd[] = {"n", "ra", "li", "ya", "sh", "an", "ita", "o", "el", "in", "ul", "esh"};
    std::string n = std::string(kStart[r() % 23]) + kEnd[r() % 12] + kEnd[r() % 12];
    n[0] = static_cast<char>(n[0] - 'a' + 'A');
    return n;
}

}  // namespace


bool SeedSharedData(Database* db, int users, int orders) {
    // The index created last marks a complete seed. If the server died while
    // seeding (the first start can take a while), some tables exist but not
    // that index: start over, or the partial data would stay forever.
    if (db->Catalog()->GetIndex("products_id") != nullptr) return false;
    sql::Session s(db);
    for (const char* t : {"users", "orders", "products"}) {
        if (db->Catalog()->GetTable(t) != nullptr) Must(s, std::string("DROP TABLE ") + t);
    }
    Must(s, "CREATE TABLE users (id INTEGER NOT NULL, name VARCHAR(20) NOT NULL, city VARCHAR(12), age INTEGER)");
    Must(s, "CREATE TABLE orders (id INTEGER NOT NULL, user_id INTEGER NOT NULL, amount INTEGER NOT NULL, "
            "status VARCHAR(10) NOT NULL)");
    Must(s, "CREATE TABLE products (id INTEGER NOT NULL, name VARCHAR(24) NOT NULL, price INTEGER NOT NULL)");

    std::mt19937_64 r(20261209);
    static const char* kCities[] = {"pune", "delhi", "mumbai", "chennai", "kolkata", "jaipur", "goa", "indore"};
    BatchInserter u(db, &s, "users");
    for (int i = 1; i <= users; ++i) {
        // About 3% of cities and 2% of ages unknown, so NULL handling shows.
        std::string city = (r() % 33 == 0) ? "NULL" : "'" + std::string(kCities[r() % 8]) + "'";
        std::string age = (r() % 50 == 0) ? "NULL" : std::to_string(18 + r() % 63);
        u.Add("(" + std::to_string(i) + ", '" + Name(r) + "', " + city + ", " + age + ")");
    }
    u.Flush();
    static const char* kStatus[] = {"new", "paid", "paid", "paid", "shipped", "shipped", "cancelled"};
    BatchInserter o(db, &s, "orders");
    for (int i = 1; i <= orders; ++i) {
        o.Add("(" + std::to_string(i) + ", " + std::to_string(1 + r() % static_cast<std::uint64_t>(users)) + ", " +
              std::to_string(100 + r() % 9900) + ", '" + kStatus[r() % 7] + "')");
    }
    o.Flush();
    BatchInserter p(db, &s, "products");
    for (int i = 1; i <= 200; ++i) {
        p.Add("(" + std::to_string(i) + ", '" + Name(r) + " " + std::to_string(i) + "', " +
              std::to_string(50 + r() % 5000) + ")");
    }
    p.Flush();

    // One checkpoint (and so a log truncation) after each index: building an
    // index over 50,000 rows writes a lot of log.
    for (const char* q : {"CREATE UNIQUE INDEX users_id ON users (id)", "CREATE INDEX users_city_age ON users (city, age)",
                          "CREATE UNIQUE INDEX orders_id ON orders (id)", "CREATE INDEX orders_user ON orders (user_id)",
                          "CREATE INDEX orders_status ON orders (status)",
                          "CREATE UNIQUE INDEX products_id ON products (id)"}) {
        Must(s, q);
        db->Checkpoint();
    }
    Must(s, "ANALYZE");
    db->Checkpoint();
    return true;
}

}  // namespace server
}  // namespace minidb
