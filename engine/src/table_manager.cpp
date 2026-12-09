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

// Checked after the table lock is held: DropTable sets the flag while
// holding X on the table, so from then on nobody can get past this.
void RequireNotDropped(const TableInfo* table) {
    if (table->dropped.load()) throw std::invalid_argument("table '" + table->name + "' was dropped");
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
        RequireNotDropped(table);
        return false;   // no locks: may see uncommitted rows
    }
    // Remember whether this statement is what gives us the S lock: if the
    // transaction already held something on the table, that stays.
    auto before = txn->locks.find(table->LockId());
    bool held_before = before != txn->locks.end();
    locks_->Lock(txn, table->LockId(), LockMode::kShared);
    RequireNotDropped(table);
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
    RequireNotDropped(table);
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
    return DeleteIf(txn, table, rid, nullptr);
}


std::optional<Row> TableManager::DeleteIf(Transaction* txn, TableInfo* table, RID rid,
                                          const std::function<bool(const Row&)>& still_matches) {
    locks_->Lock(txn, table->LockId(), LockMode::kIntentionExclusive);
    RequireNotDropped(table);
    locks_->Lock(txn, RowLock(table, rid), LockMode::kExclusive);

    std::optional<std::string> bytes = table->heap->Get(rid);
    if (!bytes) {
        return std::nullopt;
    }
    Row row = DecodeRow(table->schema, *bytes);
    if (still_matches && !still_matches(row)) {
        return std::nullopt;   // changed since it was found: not ours to delete
    }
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
    std::vector<std::pair<RID, Row>> out;
    ScanEach(txn, table, [&](RID rid, const Row& row) {
        out.emplace_back(rid, row);
        return true;
    });
    return out;
}


void TableManager::ScanEach(Transaction* txn, TableInfo* table, const RowFn& fn) {
    bool release = LockForRead(txn, table);
    try {
        table->heap->Scan([&](RID rid, const std::string& bytes) { return fn(rid, DecodeRow(table->schema, bytes)); });
    } catch (...) {
        UnlockAfterRead(txn, table, release);
        throw;
    }
    UnlockAfterRead(txn, table, release);
}


std::vector<std::pair<RID, Row>> TableManager::IndexScan(Transaction* txn, IndexInfo* index,
                                                         const std::vector<Value>& lo,
                                                         const std::vector<Value>& hi) {
    std::vector<std::pair<RID, Row>> out;
    IndexScanEach(txn, index, lo, hi, [&](RID rid, const Row& row) {
        out.emplace_back(rid, row);
        return true;
    });
    return out;
}


namespace {

// The smallest key after `key` (same size): +1 as a big-endian number.
// False if `key` is all 0xFF (nothing comes after it).
bool NextKey(std::string* key) {
    for (std::size_t i = key->size(); i-- > 0;) {
        unsigned char c = static_cast<unsigned char>((*key)[i]);
        if (c != 0xFF) {
            (*key)[i] = static_cast<char>(c + 1);
            return true;
        }
        (*key)[i] = '\0';
    }
    return false;
}

}  // namespace


void TableManager::IndexScanEach(Transaction* txn, IndexInfo* index, const std::vector<Value>& lo,
                                 const std::vector<Value>& hi, const RowFn& fn) {
    TableInfo* table = index->table;
    bool release = LockForRead(txn, table);
    try {
        // In batches: walk the index for up to 64 RIDs (holding a leaf latch
        // only while walking), let the iterator go, then fetch those rows and
        // call fn with no latch held. The next batch starts just after the
        // last key seen, so a LIMIT stops after reading little more than it needs.
        std::string next = index->codec.LowerBound(lo);
        const std::string hi_key = index->codec.UpperBound(hi);
        bool more = true;
        while (more) {
            std::vector<RID> rids;
            std::string last;
            {
                auto it = index->tree->Begin(next);
                for (; it.Valid() && it.KeyBytes() <= hi_key && rids.size() < 64; it.Next()) {
                    rids.push_back(RID::Unpack(it.Value()));
                    last.assign(it.KeyBytes());
                }
                more = rids.size() == 64 && it.Valid() && it.KeyBytes() <= hi_key;
            }
            if (more) {
                next = last;
                more = NextKey(&next);
            }
            // Fetch the rows. (Under READ UNCOMMITTED a row may have gone
            // since: skipped. With a lock, nothing can change in between.)
            for (RID rid : rids) {
                std::optional<std::string> bytes = table->heap->Get(rid);
                if (bytes && !fn(rid, DecodeRow(table->schema, *bytes))) {
                    more = false;
                    break;
                }
            }
        }
    } catch (...) {
        UnlockAfterRead(txn, table, release);
        throw;
    }
    UnlockAfterRead(txn, table, release);
}

}  // namespace minidb
