#pragma once

// Table statistics for the planner (M6).
//
// Per table: row count and heap pages; per column: min, max, number of
// distinct values and of NULLs. Collected by a full scan (ANALYZE), kept in
// memory. The planner asks for them before every plan; they are collected
// again automatically when the table has changed by more than 20% since
// (tracked by an approximate counter of inserted/deleted rows) or were never
// collected. Not stored on disk: the first query after a restart pays one scan
// per table it touches (cheap at this scale; PostgreSQL stores them in pg_statistic).
//
// Approximate by design: a scan without locks (other transactions may be
// changing the table), and the change counter ignores rollbacks. Estimates
// only steer the choice of plan; they never affect results.

#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "minidb/catalog.h"
#include "minidb/schema.h"

namespace minidb {
namespace sql {

struct ColumnStats {
    Value min;                   // NULL if no non-NULL value
    Value max;
    std::int64_t distinct = 0;   // distinct non-NULL values
    std::int64_t nulls = 0;
};

struct TableStats {
    std::int64_t rows = 0;
    std::int64_t pages = 1;
    std::vector<ColumnStats> columns;
};

class StatsManager {
public:
    // Current statistics, collecting them first if missing or stale.
    TableStats Get(TableInfo* table);

    // Collects them now (the ANALYZE statement).
    TableStats Analyze(TableInfo* table);

    // A statement changed the table by `delta` rows (+inserted, -deleted).
    void NoteChange(TableInfo* table, std::int64_t delta);

    // How many times statistics were collected (tests: "did it re-analyze?").
    std::int64_t NumAnalyzes() const;

private:
    struct Entry {
        TableStats stats;
        bool valid = false;
        std::int64_t changed = 0;   // rows inserted + deleted since the last analysis (staleness)
        std::int64_t net = 0;       // rows inserted - deleted since then (adjusts the row count)
    };
    mutable std::mutex mu_;
    std::map<const TableInfo*, Entry> entries_;
    std::int64_t analyzes_ = 0;
};

}  // namespace sql
}  // namespace minidb
