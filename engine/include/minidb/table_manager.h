#pragma once

// Transactional access to tables (M5): rows, indexes and locks together.
//
// Every write keeps the table heap and ALL of the table's indexes in step,
// inside the caller's transaction:
//   Insert: heap row, then one entry per index (key = index columns + RID)
//   Delete: one entry removed per index, then the heap row (a tombstone)
// Each piece is its own logged operation with logical undo, so aborting the
// transaction (or a crash) rolls back the row and its index entries together.
//
// Locks (strict 2PL, ADR 0025). Like the M4 tree, two levels: the TABLE and
// its ROWS (by RID).
//
//                   READ UNCOMMITTED   READ COMMITTED        SERIALIZABLE
//   Scan/IndexScan  none               S table (statement)   S table (until commit)
//   Get             none               S table (statement)   S table (until commit)
//   Insert/Delete   IX table, X row    IX table, X row       IX table, X row
//
// Readers lock the whole table: S conflicts with every writer's IX, so a
// reader never sees uncommitted rows or index entries and no phantom can
// appear in a range it read. Coarse (a reader waits for every running writer
// of the table) but simple and correct; row and key-range locks would let
// readers and writers of different rows overlap. Writers of different rows
// do not block each other (IX + IX), only writers of the same row (X).
//
// UNIQUE indexes: if an insert's key already exists, the row holding it may
// belong to a transaction that is still running and may still abort. The
// insert then undoes its own partial work, waits for a lock on that row (S),
// and checks again: the key still there -> DuplicateKeyError; gone (the
// other transaction aborted or deleted it) -> the insert is retried.
//
// Locks are always taken BEFORE any page latch (lock waits can be long;
// latches are held for microseconds and never across a lock wait).

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "minidb/catalog.h"
#include "minidb/lock_manager.h"
#include "minidb/rid.h"
#include "minidb/schema.h"
#include "minidb/transaction.h"

namespace minidb {

class TableManager {
public:
    TableManager(Catalog* catalog, LockManager* locks) : catalog_(catalog), locks_(locks) {}

    // Validates the row against the schema (std::invalid_argument), stores it
    // and its index entries. DuplicateKeyError if a UNIQUE index already has
    // its key (after waiting for the holder to finish).
    RID Insert(Transaction* txn, TableInfo* table, const Row& row);

    // Deletes the row at `rid` and its index entries. False if there is no
    // live row there.
    bool Delete(Transaction* txn, TableInfo* table, RID rid);

    // The row at `rid`, or nullopt.
    std::optional<Row> Get(Transaction* txn, TableInfo* table, RID rid);

    // Every row, in heap order.
    std::vector<std::pair<RID, Row>> Scan(Transaction* txn, TableInfo* table);

    // Rows whose index-key prefix is in [lo, hi], in index order. lo and hi
    // give values for the FIRST columns of the index (a prefix; empty = no
    // bound on that side). Example, index on (city, age):
    //   IndexScan(t, idx, {'pune'}, {'pune'})          all rows in pune
    //   IndexScan(t, idx, {'pune', 30}, {'pune', 40})  pune, age 30..40
    std::vector<std::pair<RID, Row>> IndexScan(Transaction* txn, IndexInfo* index, const std::vector<Value>& lo,
                                               const std::vector<Value>& hi);

private:
    // Takes S on the table for a read (unless READ UNCOMMITTED). Returns true
    // if the caller must release it after the statement (READ COMMITTED).
    bool LockForRead(Transaction* txn, TableInfo* table);
    void UnlockAfterRead(Transaction* txn, TableInfo* table, bool release);

    // One attempt at an insert. On a unique conflict it undoes its own
    // partial work and returns the conflicting entry's RID (nullopt = done).
    std::optional<RID> TryInsert(Transaction* txn, TableInfo* table, const Row& row,
                                 const std::vector<IndexInfo*>& indexes, RID* out);

    Catalog* catalog_;
    LockManager* locks_;
};

}  // namespace minidb
