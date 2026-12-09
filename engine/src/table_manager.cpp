#include "minidb/table_manager.h"

#include <stdexcept>

namespace minidb {

namespace {

// FNV-1a, 64 bits: a simple, well-known hash. Used only to NAME a lock.
std::int64_t HashKey(const std::string& bytes) {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : bytes) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return static_cast<std::int64_t>(h);
}

ResourceId RowLock(const TableInfo* table, RID rid) {
    return ResourceId::Row(table->heap->FirstPageId(), rid.Pack());
}

std::string DescribeKey(const IndexInfo* index, const Row& row) {
    std::string values;
    for (std::size_t i = 0; i < index->columns.size(); ++i) {
        if (i > 0) values += ", ";
        values += row[index->columns[i]].ToString();
    }
    return "duplicate key in unique index '" + index->name + "': (" + index->ColumnList() + ") = (" + values + ")";
}

}  // namespace


bool TableManager::LockForRead(Transaction* txn, TableInfo* table) {
    if (txn->isolation == IsolationLevel::kReadUncommitted) {
        return false;   // no locks: may see uncommitted rows
    }
    // Remember whether this statement is what gives us the S lock: if the
    // transaction already held something on the table, that stays.
    auto before = txn->locks.find(table->LockId());
    bool held_before = before != txn->locks.end();
    locks_->Lock(txn, table->LockId(), LockMode::kShared);
    return txn->isolation == IsolationLevel::kReadCommitted && !held_before;
}


void TableManager::UnlockAfterRead(Transaction* txn, TableInfo* table, bool release) {
    // READ COMMITTED: the read lock lasts one statement. Only a plain S that
    // this statement took is released; anything stronger (this transaction
    // also writes the table) must stay until the end.
    if (!release) return;
    auto held = txn->locks.find(table->LockId());
    if (held != txn->locks.end() && held->second == LockMode::kShared) {
        locks_->Unlock(txn, table->LockId());
    }
}


void TableManager::LockUniqueKeys(Transaction* txn, const std::vector<IndexInfo*>& indexes, const Row& row) {
    for (IndexInfo* index : indexes) {
        if (!index->unique) continue;
        bool has_null = false;
        for (std::size_t c : index->columns) has_null = has_null || row[c].is_null;
        if (has_null) continue;
        // A unique key without NULLs does not depend on the RID (zero suffix).
        std::string key = index->codec.Encode(row, RID{});
        locks_->Lock(txn, ResourceId::Key(index->tree->HeaderPageId(), HashKey(key)), LockMode::kExclusive);
    }
}


RID TableManager::Insert(Transaction* txn, TableInfo* table, const Row& row) {
    std::string error = table->schema.Validate(row);
    if (!error.empty()) {
        throw std::invalid_argument(error);
    }
    locks_->Lock(txn, table->LockId(), LockMode::kIntentionExclusive);
    // The index list is read AFTER the table lock: CreateIndex publishes a new
    // index while holding X on the table, so we see it (see catalog.h).
    std::vector<IndexInfo*> indexes = catalog_->IndexesOf(table);
    LockUniqueKeys(txn, indexes, row);   // locks before any latch, as always

    RID rid = table->heap->Insert(EncodeRow(table->schema, row), txn);
    // Nobody can see the new row yet, but the X lock is what keeps any other
    // writer from deleting it before we finish.
    locks_->Lock(txn, RowLock(table, rid), LockMode::kExclusive);

    std::vector<std::pair<IndexInfo*, std::string>> done;
    for (IndexInfo* index : indexes) {
        std::string key = index->codec.Encode(row, rid);
        if (index->tree->Insert(key, rid.Pack(), txn)) {
            done.emplace_back(index, std::move(key));
            continue;
        }
        // UNIQUE conflict. We hold the key's lock, so the entry belongs to a
        // committed row or to this transaction: a duplicate for sure. Undo
        // this statement's own work with forward operations (if the
        // transaction commits they cancel out; if it aborts, everything is
        // undone in reverse anyway), then report it.
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            it->first->tree->Remove(it->second, txn);
        }
        table->heap->Delete(rid, txn);
        throw DuplicateKeyError(DescribeKey(index, row));
    }
    return rid;
}


std::optional<Row> TableManager::Delete(Transaction* txn, TableInfo* table, RID rid) {
    locks_->Lock(txn, table->LockId(), LockMode::kIntentionExclusive);
    locks_->Lock(txn, RowLock(table, rid), LockMode::kExclusive);

    std::optional<std::string> bytes = table->heap->Get(rid);
    if (!bytes) {
        return std::nullopt;
    }
    Row row = DecodeRow(table->schema, *bytes);
    std::vector<IndexInfo*> indexes = catalog_->IndexesOf(table);
    // The key values this row frees must stay taken until we finish: if we
    // roll back, the row and its entries come back (see the header).
    LockUniqueKeys(txn, indexes, row);
    for (IndexInfo* index : indexes) {
        ValueType removed = -1;
        if (!index->tree->Remove(index->codec.Encode(row, rid), txn, &removed) || removed != rid.Pack()) {
            // The index and the heap disagree: never expected, so stop loudly
            // rather than continue with a corrupt index.
            throw std::logic_error("index '" + index->name + "' has no entry for row " + rid.ToString());
        }
    }
    table->heap->Delete(rid, txn);
    return row;
}


std::optional<Row> TableManager::Get(Transaction* txn, TableInfo* table, RID rid) {
    bool release = LockForRead(txn, table);
    std::optional<std::string> bytes = table->heap->Get(rid);
    UnlockAfterRead(txn, table, release);
    if (!bytes) return std::nullopt;
    return DecodeRow(table->schema, *bytes);
}


std::vector<std::pair<RID, Row>> TableManager::Scan(Transaction* txn, TableInfo* table) {
    bool release = LockForRead(txn, table);
    std::vector<std::pair<RID, Row>> out;
    table->heap->Scan([&](RID rid, const std::string& bytes) {
        out.emplace_back(rid, DecodeRow(table->schema, bytes));
        return true;
    });
    UnlockAfterRead(txn, table, release);
    return out;
}


std::vector<std::pair<RID, Row>> TableManager::IndexScan(Transaction* txn, IndexInfo* index,
                                                         const std::vector<Value>& lo,
                                                         const std::vector<Value>& hi) {
    TableInfo* table = index->table;
    bool release = LockForRead(txn, table);

    // 1) Walk the index: collect RIDs in key order. Done before touching the
    //    heap, so no heap page is latched while a tree leaf is.
    std::string lo_key = index->codec.LowerBound(lo);
    std::string hi_key = index->codec.UpperBound(hi);
    std::vector<RID> rids;
    for (auto it = index->tree->Begin(lo_key); it.Valid() && it.KeyBytes() <= hi_key; it.Next()) {
        rids.push_back(RID::Unpack(it.Value()));
    }

    // 2) Fetch the rows. (Under READ UNCOMMITTED a row may have gone since:
    //    skipped. With a lock, nothing can change in between.)
    std::vector<std::pair<RID, Row>> out;
    for (RID rid : rids) {
        if (std::optional<std::string> bytes = table->heap->Get(rid)) {
            out.emplace_back(rid, DecodeRow(table->schema, *bytes));
        }
    }
    UnlockAfterRead(txn, table, release);
    return out;
}

}  // namespace minidb
