#pragma once

// Statement timeouts (M7).
//
// A public query console must not let one visitor's query run for minutes
// (a cross join of two big tables, say). A Session with a timeout creates a
// StatementDeadline for each statement; executors, scans and DML loops call
// CheckDeadline() as they go (once per row or pair, a single clock read), and
// it throws QueryError once the time is up. The session then rolls the
// statement's transaction back like after any other error.
//
// The deadline lives in a thread_local variable: a statement runs on one
// thread from start to end, so "the current statement's deadline" is simply
// "this thread's deadline", without passing it through every constructor.
// Lock waits are not interrupted by it (a lock wait ends by grant or by the
// deadlock detector); in the visitor model nobody can block another visitor's
// tables (shared tables are read-only).

#include <chrono>

namespace minidb {
namespace sql {

class StatementDeadline {
public:
    // timeout <= 0: no deadline.
    explicit StatementDeadline(std::chrono::milliseconds timeout);
    ~StatementDeadline();
    StatementDeadline(const StatementDeadline&) = delete;
    StatementDeadline& operator=(const StatementDeadline&) = delete;
};

// Throws QueryError("statement timed out after N ms") if this thread's
// current statement is past its deadline; otherwise returns at once.
void CheckDeadline();

}  // namespace sql
}  // namespace minidb
