// minidb_crashlab: the crash lab's worker program (M7, ADR 0033).
//
// The API server starts this program, lets it work, kills it with SIGKILL
// (no cleanup of any kind), then starts it again in recover mode and shows
// what recovery did. It is a separate PROGRAM, not a thread, because only
// a separate process can be killed for real without taking the server down.
//
//   minidb_crashlab work <prefix>     open (or create) the lab database, then
//                                     transfer money between 20 accounts from
//                                     4 sessions, forever; prints progress lines
//   minidb_crashlab recover <prefix>  open the database (recovery runs), print
//                                     what recovery did, verify, exit 0 / 1
//
// Output is line-oriented "key value" text on stdout, read by the server:
//   ready
//   committed 1234
//   recovery_ms 12.5      losers 3      ...      log <a recovery log line>
//   total 20000   rows 20   consistent yes   verdict ok

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "minidb/database.h"
#include "minidb/sql/session.h"
#include "table_test_util.h"

using namespace minidb;

namespace {

constexpr int kAccounts = 20;
constexpr std::int64_t kStart = 1000;

void Out(const std::string& line) {
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);   // the server reads lines as they come; a kill must not lose buffered ones
}

void Must(sql::Session& s, const std::string& q) {
    sql::QueryResult r = s.Execute(q);
    if (!r.ok) throw std::runtime_error(r.error + " (in: " + q.substr(0, 60) + ")");
}

// The server gives every run a fresh database (it deletes the lab's files
// first), so this normally creates the accounts.
void CreateAccounts(Database& db) {
    sql::Session s(&db);
    Must(s, "CREATE TABLE accounts (id INTEGER NOT NULL, balance INTEGER NOT NULL)");
    std::string rows;
    for (int i = 0; i < kAccounts; ++i) rows += (i ? ", " : "") + std::string("(") + std::to_string(i) + ", 1000)";
    Must(s, "INSERT INTO accounts VALUES " + rows);
    Must(s, "CREATE UNIQUE INDEX accounts_id ON accounts (id)");
    Out("created 20 accounts of 1000");
}

int Work(const std::string& prefix) {
    Database db(prefix);   // fsync on: a real database, killed for real
    if (db.Catalog()->GetTable("accounts") == nullptr) CreateAccounts(db);
    Out("ready");
    std::atomic<std::int64_t> committed{0};
    for (int t = 0; t < 4; ++t) {
        std::thread([&db, &committed, t] {
            sql::Session s(&db);
            std::mt19937 r(static_cast<unsigned>(std::random_device{}() + t));
            while (true) {
                int from = static_cast<int>(r() % kAccounts), to = static_cast<int>(r() % kAccounts);
                if (from == to) continue;
                std::string x = std::to_string(1 + r() % 50);
                auto res = s.ExecuteScript("BEGIN; UPDATE accounts SET balance = balance - " + x + " WHERE id = " +
                                           std::to_string(from) + "; UPDATE accounts SET balance = balance + " + x +
                                           " WHERE id = " + std::to_string(to) + "; COMMIT;");
                if (res.size() == 4 && res.back().ok) ++committed;
                // else: a deadlock victim, rolled back; just go on
            }
        }).detach();   // never joined: the process ends by SIGKILL
    }
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Out("committed " + std::to_string(committed.load()));
    }
}

int Recover(const std::string& prefix) {
    auto start = std::chrono::steady_clock::now();
    Database db(prefix);   // recovery runs here
    double open_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const RecoveryStats& rs = db.LastRecovery();
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", rs.total_ms);
    Out(std::string("recovery_ms ") + buf);
    std::snprintf(buf, sizeof(buf), "%.3f", open_ms);
    Out(std::string("open_ms ") + buf);
    Out("losers " + std::to_string(rs.losers));
    Out("redo_applied " + std::to_string(rs.redo_applied));
    Out("undo_logical " + std::to_string(rs.undo_logical));
    Out("undo_physical " + std::to_string(rs.undo_physical));
    Out(std::string("torn_tail ") + (rs.torn_tail ? "yes" : "no"));
    Out("log_bytes " + std::to_string(rs.log_bytes_scanned));
    for (const std::string& line : rs.lines) Out("log " + line);

    TableInfo* t = db.Catalog()->GetTable("accounts");
    if (t == nullptr) {
        Out("verdict FAILED: no accounts table");
        return 1;
    }
    std::int64_t total = 0, rows = 0;
    for (const auto& [rid, bytes] : t->heap->ScanAll()) {
        total += DecodeRow(t->schema, bytes)[1].integer;
        ++rows;
    }
    std::string consistency = tabletest::CheckTableConsistency(db, t);
    Out("total " + std::to_string(total));
    Out("rows " + std::to_string(rows));
    Out("consistent " + (consistency.empty() ? std::string("yes") : consistency));
    bool ok = total == kAccounts * kStart && rows == kAccounts && consistency.empty();
    Out(ok ? "verdict ok" : "verdict FAILED");
    return ok ? 0 : 1;
}

}  // namespace


int main(int argc, char** argv) {
    if (argc != 3 || (std::strcmp(argv[1], "work") != 0 && std::strcmp(argv[1], "recover") != 0)) {
        std::fprintf(stderr, "usage: %s work|recover <database prefix>\n", argv[0]);
        return 2;
    }
    try {
        return std::strcmp(argv[1], "work") == 0 ? Work(argv[2]) : Recover(argv[2]);
    } catch (const std::exception& e) {
        Out(std::string("verdict FAILED: ") + e.what());
        return 1;
    }
}
