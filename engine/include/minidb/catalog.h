#pragma once

// The catalog (M5): which tables and indexes exist, and where their pages are.
//
// The catalog is stored IN the database, as three system tables (table
// heaps, like users' tables), so it is logged, recovered and crash-safe for
// free:
//
//   mdb_tables   (id, name, first_page)
//   mdb_columns  (table_id, position, name, type, length, nullable)
//   mdb_indexes  (id, name, table_id, columns, is_unique, tree_header)
//
// Page 0 of every database is the DATABASE HEADER: a magic string and the
// first pages of these three heaps. It is written once, when a new database
// is created ("bootstrap").
//
// In memory the catalog keeps a TableInfo / IndexInfo per table / index,
// loaded at open and updated by DDL. Pointers to them stay valid for the
// life of the Catalog (tables and indexes are never dropped in M5).
//
// DDL (CreateTable, CreateIndex) runs in its OWN transaction and commits it
// before returning, like MySQL's implicit commit around DDL. One DDL runs at
// a time (a mutex). CreateIndex takes an exclusive lock on the table, which
// waits until no running transaction uses it, builds the index from the
// existing rows and publishes it BEFORE committing (releasing the lock):
// writers lock the table before reading its index list, so every writer that
// gets in after the build sees the new index and maintains it.

#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "minidb/b_plus_tree.h"
#include "minidb/key_codec.h"
#include "minidb/lock_types.h"
#include "minidb/schema.h"
#include "minidb/table_heap.h"

namespace minidb {

class Database;

// A row would break a UNIQUE index.
class DuplicateKeyError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};


struct IndexInfo;

struct TableInfo {
    std::int64_t id = 0;
    std::string name;
    // Set by DropTable. The object itself is never freed (a statement that
    // looked the table up just before the drop may still hold a pointer);
    // TableManager refuses to work on a dropped table.
    std::atomic<bool> dropped{false};
    Schema schema;
    std::unique_ptr<TableHeap> heap;

    ResourceId LockId() const { return ResourceId::Table(heap->FirstPageId()); }
};


struct IndexInfo {
    IndexInfo(std::int64_t i, std::string n, TableInfo* t, std::vector<std::size_t> cols, bool u,
              std::unique_ptr<BPlusTree> tr)
        : id(i), name(std::move(n)), table(t), columns(cols), unique(u), tree(std::move(tr)),
          codec(t->schema, std::move(cols), u) {}

    std::int64_t id;
    std::string name;
    TableInfo* table;
    std::vector<std::size_t> columns;   // positions in the table's schema, in index order
    bool unique;
    std::unique_ptr<BPlusTree> tree;
    IndexKeyCodec codec;

    // "name, city"
    std::string ColumnList() const;
};


class Catalog {
public:
    // Opens the catalog of `db`, creating it if the database is new.
    // Called by Database's constructor, after recovery.
    explicit Catalog(Database* db);

    // Throws std::invalid_argument for a bad or reserved name ("mdb_..."),
    // a name already in use, or a schema whose largest row cannot fit a page.
    TableInfo* CreateTable(const std::string& name, const Schema& schema);

    // Builds the index from the table's current rows. Throws
    // std::invalid_argument (bad name, unknown table/column, key too large)
    // or DuplicateKeyError (UNIQUE, and two rows share a value).
    IndexInfo* CreateIndex(const std::string& name, const std::string& table,
                           const std::vector<std::string>& columns, bool unique);

    // Removes a table and its indexes from the catalog, in its own
    // transaction, after waiting (X lock) for every running transaction that
    // uses it. Throws std::invalid_argument if there is no such table.
    // The table's pages are not reused (miniDB has no free-space map yet).
    void DropTable(const std::string& name);

    // nullptr if there is none.
    TableInfo* GetTable(std::string_view name) const;
    IndexInfo* GetIndex(std::string_view name) const;

    // User tables in creation order.
    std::vector<TableInfo*> Tables() const;
    // Indexes of a table, in creation order. A copy: safe to use while DDL runs.
    std::vector<IndexInfo*> IndexesOf(const TableInfo* table) const;

    static constexpr page_id_t kHeaderPage = 0;

private:
    struct HeaderPage;   // layout of page 0 (in catalog.cpp)

    void Bootstrap(bool page_exists);
    void Load();
    std::function<bool(txn_id_t)> FinishedCheck() const;

    Database* db_;
    std::unique_ptr<TableHeap> sys_tables_;
    std::unique_ptr<TableHeap> sys_columns_;
    std::unique_ptr<TableHeap> sys_indexes_;

    std::mutex ddl_mu_;                  // one DDL at a time
    mutable std::shared_mutex mu_;       // guards everything below
    std::vector<std::unique_ptr<TableInfo>> tables_;
    std::vector<std::unique_ptr<IndexInfo>> indexes_;
    std::vector<std::unique_ptr<TableInfo>> dropped_tables_;    // kept alive, see TableInfo::dropped
    std::vector<std::unique_ptr<IndexInfo>> dropped_indexes_;
    std::int64_t next_table_id_ = 1;
    std::int64_t next_index_id_ = 1;
};

}  // namespace minidb
