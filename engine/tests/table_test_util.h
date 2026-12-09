#pragma once

// Test helpers for tables and indexes (M5).

#include <map>
#include <set>
#include <string>
#include <utility>

#include "minidb/catalog.h"
#include "minidb/database.h"

namespace minidb {
namespace tabletest {

// "" if the table's heap and EVERY index agree exactly: each live row has
// exactly one entry in each index (its encoded key -> its RID), no index has
// any other entry, and every index tree passes its integrity check.
// Otherwise a description of the first problem.
inline std::string CheckTableConsistency(Database& db, TableInfo* table) {
    std::set<std::pair<std::string, std::int64_t>> expected;
    auto rows = table->heap->ScanAll();
    for (IndexInfo* index : db.Catalog()->IndexesOf(table)) {
        std::string integrity = index->tree->CheckIntegrity();
        if (!integrity.empty()) return "index " + index->name + ": " + integrity;
        expected.clear();
        for (const auto& [rid, bytes] : rows) {
            expected.emplace(index->codec.Encode(DecodeRow(table->schema, bytes), rid), rid.Pack());
        }
        std::set<std::pair<std::string, std::int64_t>> actual;
        for (auto it = index->tree->Begin(); it.Valid(); it.Next()) {
            actual.emplace(std::string(it.KeyBytes()), it.Value());
        }
        if (actual != expected) {
            return "index " + index->name + " has " + std::to_string(actual.size()) + " entries for " +
                   std::to_string(rows.size()) + " rows, or entries that do not match them";
        }
    }
    return "";
}

// All rows as a multiset of their printed values (RIDs differ between runs).
inline std::multiset<std::string> RowSet(TableInfo* table) {
    std::multiset<std::string> out;
    for (const auto& [rid, bytes] : table->heap->ScanAll()) {
        std::string line;
        for (const Value& v : DecodeRow(table->schema, bytes)) line += v.ToString() + "|";
        out.insert(line);
    }
    return out;
}

}  // namespace tabletest
}  // namespace minidb
