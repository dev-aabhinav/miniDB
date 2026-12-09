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
// Locks (strict 2PL, ADR 0028). Like the M4 tree, two levels: the TABLE and
// its ROWS (by RID).
//
//                   READ UNCOMMITTED   READ COMMITTED        SERIALIZABLE
//   Scan/IndexScan  none               S table (statement)   S table (until commit)
//   Get             none               S table (statement)   S table (until commit)
//   Insert/Delete   IX table, X row,   (same)                (same)
//                   X unique keys
//
// Readers lock the whole table: S conflicts with every writer's IX, so a
// reader never sees uncommitted rows or index entries and no phantom can
// appear in a range it read. Coarse (a reader waits for every running writer
// of the table) but simple and correct; row and key-range locks would let
// readers and writers of different rows overlap. Writers of different rows
// do not block each other (IX + IX), only writers of the same row (X).
//
// UNIQUE indexes: writers also lock each unique key VALUE (X, until the end
// of the transaction), named by a 64-bit hash of the key bytes (a collision
// only makes two writers wait for each other needlessly; it can never let a
// conflict through). Without it, T1 could delete the row with id 5 (its
// index entry goes), T2 insert a new id 5 (the tree has room for the key),
// and T1 roll back: the old row comes back but its index entry cannot, and
// the table now holds id 5 twice. With the key lock T2 waits for T1. And once
// an inserter holds the key lock, any entry it finds for that key belongs to
// a committed row (or its own transaction): a sure duplicate.
//
// Locks are always taken BEFORE any page latch (lock waits can be long;
// latches are held for microseconds and never across a lock wait).

#include <functional>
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

    // Deletes the row at `rid` and its index entries; returns the row that
    // was deleted, or nullopt if there is no live row there.
    //
    // Returning the row matters: a caller that found `rid` earlier WITHOUT
    // holding a lock on it (READ COMMITTED) must check that it deleted the
    // row it meant to. In between, that row may have been deleted by someone
    // else, its slot reclaimed and reused by a different row (the "ABA"
    // problem). The X lock taken here makes the returned row the truth.
    std::optional<Row> Delete(Transaction* txn, TableInfo* table, RID rid);

    // Like Delete, but only if `still_matches(row)` holds for the row as it is
    // once locked. For DELETE/UPDATE ... WHERE: the WHERE was evaluated by a
    // scan that may not have locked the row (READ COMMITTED), so it is checked
    // again under the row's X lock. Returns the deleted row, or nullopt if the
    // row is gone or no longer matches (nothing deleted; the lock is kept).
    std::optional<Row> DeleteIf(Transaction* txn, TableInfo* table, RID rid,
                                const std::function<bool(const Row&)>& still_matches);

    // Streaming versions of Scan / IndexScan: call fn(rid, row) for each row
    // and stop as soon as fn returns false (LIMIT). Same locks. fn runs with no
    // page latch held.
    using RowFn = std::function<bool(RID, const Row&)>;
    void ScanEach(Transaction* txn, TableInfo* table, const RowFn& fn);
    void IndexScanEach(Transaction* txn, IndexInfo* index, const std::vector<Value>& lo, const std::vector<Value>& hi,
                       const RowFn& fn);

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

    // X locks on the row's values in every UNIQUE index (rows with a NULL in
    // the key need none: NULLs never conflict).
    void LockUniqueKeys(Transaction* txn, const std::vector<IndexInfo*>& indexes, const Row& row);

    Catalog* catalog_;
    LockManager* locks_;
};

}  // namespace minidb
