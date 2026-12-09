#pragma once

// A SQL session (M6): runs statements for one client, one at a time.
//
// Transactions:
//   - Outside BEGIN ... COMMIT, every statement runs in its own transaction
//     that commits when the statement succeeds (autocommit) and rolls back
//     when it fails.
//   - BEGIN [ISOLATION LEVEL ...] opens a transaction that spans statements
//     until COMMIT or ROLLBACK. If a statement inside it fails (an error, a
//     duplicate key, chosen as a deadlock victim), the WHOLE transaction is
//     rolled back and the error says so: miniDB has no savepoints, and
//     continuing after a half-done statement could commit a half-done change.
//   - CREATE TABLE / CREATE INDEX commit on their own (catalog.h), so they are
//     refused inside BEGIN ... COMMIT instead of silently committing it.
// The default isolation level is SERIALIZABLE (the engine's default; ADR 0024).
//
// Execute() never throws for problems in the SQL or the data: it returns a
// QueryResult with ok = false and a message (and, for syntax errors, the
// position). Errors in miniDB itself (a corrupted index, I/O) still throw.
//
// Not thread-safe: one Session per client thread. Several sessions on the
// same Database run concurrently (that is what the locks are for).

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minidb/database.h"
#include "minidb/schema.h"
#include "minidb/sql/ast.h"
#include "minidb/table_manager.h"

namespace minidb {
namespace sql {

struct QueryResult {
    bool ok = true;
    std::string error;                 // when !ok
    int error_line = 0;                // syntax errors: where (1-based); 0 otherwise
    int error_column = 0;

    std::vector<std::string> columns;  // SELECT
    std::vector<Row> rows;
    std::string message;               // "SELECT 3", "INSERT 2", "BEGIN", "CREATE TABLE", ...
    std::string plan;                  // EXPLAIN [ANALYZE]
    std::int64_t affected = 0;         // rows returned / inserted / updated / deleted
    bool truncated = false;            // more rows than the policy's max_result_rows (only those returned)
    double elapsed_ms = 0;

    // Rows as an ASCII table (the shell and tests print it):
    //   id | name
    //   ---+------
    //   1  | 'ann'
    std::string Format() const;
};

// What a session may do (M7). The default policy is unrestricted (tests,
// the shell, the server's own setup). A public visitor's session gets:
//   - a table prefix: `CREATE TABLE notes` creates "<prefix>notes", and the
//     visitor refers to it as `notes`. Names are looked up among the
//     visitor's own tables first, then among the shared ones (tables
//     without a visitor prefix). Names starting with "v_" are reserved for
//     these prefixes and cannot be used directly.
//   - shared tables read-only: INSERT / UPDATE / DELETE / CREATE INDEX /
//     DROP only on the visitor's own tables.
//   - limits: number of own tables, rows per own table, rows returned by a
//     query (the rest is cut off, `truncated`), statement time.
// Every message, plan and column name shown to the visitor has the prefix
// removed, so visitors never see internal names.
struct SessionPolicy {
    std::string table_prefix;                   // "" = no namespace
    bool shared_tables_read_only = false;
    std::size_t max_tables = 0;                 // own tables; 0 = no limit
    std::int64_t max_rows_per_table = 0;        // 0 = no limit
    std::size_t max_result_rows = 0;            // 0 = no limit
    std::chrono::milliseconds statement_timeout{0};   // 0 = none
};

class Session {
public:
    explicit Session(Database* db, IsolationLevel default_isolation = IsolationLevel::kSerializable,
                     SessionPolicy policy = {});
    ~Session();   // rolls back an open transaction

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Runs one statement.
    QueryResult Execute(std::string_view sql);

    // Runs a script of ';'-separated statements, stopping after the first
    // failure. One result per statement that ran.
    std::vector<QueryResult> ExecuteScript(std::string_view sql);

    bool InTransaction() const { return txn_ != nullptr; }

    // Rolls back an open BEGIN ... transaction (the server does this for a
    // visitor who left one open too long: it holds locks). True if there was one.
    bool RollbackOpenTransaction();

private:
    QueryResult Run(const Statement& stmt);
    QueryResult RunInTransaction(const Statement& stmt);
    QueryResult RunSelect(const SelectStmt& s, const Statement& stmt, Transaction* txn);
    QueryResult RunInsert(const InsertStmt& s, const Statement& stmt, Transaction* txn);
    QueryResult RunDelete(const DeleteStmt& s, const Statement& stmt, Transaction* txn);
    QueryResult RunUpdate(const UpdateStmt& s, const Statement& stmt, Transaction* txn);

    // The table a name in a query means for this session (see SessionPolicy).
    // Throws QueryError if there is none, or `for_write` and it is shared
    // and read-only.
    TableInfo* ResolveTable(const std::string& name, bool for_write) const;
    std::string InternalName(const std::string& name) const;   // what CREATE stores
    std::size_t OwnTableCount() const;
    void HidePrefix(QueryResult* r) const;                     // strip internal names

    Database* db_;
    TableManager tables_;
    IsolationLevel default_isolation_;
    Transaction* txn_ = nullptr;   // open explicit transaction (BEGIN), or nullptr
    SessionPolicy policy_;
};

}  // namespace sql
}  // namespace minidb
