#include "minidb/sql/stats.h"

#include <algorithm>
#include <cstdlib>
#include <set>

namespace minidb {
namespace sql {

TableStats StatsManager::Analyze(TableInfo* table) {
    // Scan outside the mutex: it can take a while, and other sessions may
    // want other tables' statistics meanwhile.
    TableStats s;
    const Schema& schema = table->schema;
    s.columns.resize(schema.NumColumns());
    std::vector<std::set<std::string>> distinct(schema.NumColumns());
    table->heap->Scan([&](RID, const std::string& bytes) {
        Row row = DecodeRow(schema, bytes);
        ++s.rows;
        for (std::size_t c = 0; c < row.size(); ++c) {
            const Value& v = row[c];
            ColumnStats& cs = s.columns[c];
            if (v.is_null) {
                ++cs.nulls;
                continue;
            }
            if (cs.min.is_null || CompareValues(v, cs.min) < 0) cs.min = v;
            if (cs.max.is_null || CompareValues(v, cs.max) > 0) cs.max = v;
            distinct[c].insert(v.type == TypeId::kInteger ? std::to_string(v.integer) : v.text);
        }
        return true;
    });
    for (std::size_t c = 0; c < distinct.size(); ++c) {
        s.columns[c].distinct = static_cast<std::int64_t>(distinct[c].size());
    }
    s.pages = static_cast<std::int64_t>(table->heap->NumPages());

    std::lock_guard<std::mutex> lock(mu_);
    Entry& e = entries_[table];
    e.stats = s;
    e.valid = true;
    e.changed = 0;
    e.net = 0;
    ++analyzes_;
    return s;
}


TableStats StatsManager::Get(TableInfo* table) {
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(table);
        if (it != entries_.end() && it->second.valid) {
            const Entry& e = it->second;
            // Stale once more than 20% of the rows (at least 100) changed.
            // Counted in absolute terms: 100 inserts + 100 deletes is 200
            // changes, not 0 (the values may be very different now).
            std::int64_t threshold = std::max<std::int64_t>(100, e.stats.rows / 5);
            if (e.changed <= threshold) {
                TableStats s = e.stats;
                s.rows = std::max<std::int64_t>(0, s.rows + e.net);
                return s;
            }
        }
    }
    return Analyze(table);
}


void StatsManager::NoteChange(TableInfo* table, std::int64_t delta) {
    std::lock_guard<std::mutex> lock(mu_);
    Entry& e = entries_[table];
    e.changed += std::llabs(delta);
    e.net += delta;
}


std::int64_t StatsManager::NumAnalyzes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return analyzes_;
}

}  // namespace sql
}  // namespace minidb
