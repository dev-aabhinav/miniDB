#include "minidb/sql/deadline.h"

#include <string>

#include "minidb/sql/expression.h"   // QueryError

namespace minidb {
namespace sql {

namespace {

using Clock = std::chrono::steady_clock;

thread_local bool tl_active = false;
thread_local Clock::time_point tl_deadline;
thread_local long long tl_timeout_ms = 0;

}  // namespace


StatementDeadline::StatementDeadline(std::chrono::milliseconds timeout) {
    tl_active = timeout.count() > 0;
    tl_timeout_ms = timeout.count();
    tl_deadline = Clock::now() + timeout;
}


StatementDeadline::~StatementDeadline() { tl_active = false; }


void CheckDeadline() {
    if (tl_active && Clock::now() > tl_deadline) {
        tl_active = false;   // report it once; cleanup code that checks again will not throw
        throw QueryError("statement timed out after " + std::to_string(tl_timeout_ms) + " ms");
    }
}

}  // namespace sql
}  // namespace minidb
