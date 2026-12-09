#include "minidb/lock_types.h"

namespace minidb {

const char* ToString(LockMode mode) {
    switch (mode) {
        case LockMode::kIntentionShared: return "IS";
        case LockMode::kIntentionExclusive: return "IX";
        case LockMode::kShared: return "S";
        case LockMode::kExclusive: return "X";
    }
    return "?";
}

const char* ToString(IsolationLevel level) {
    switch (level) {
        case IsolationLevel::kReadUncommitted: return "READ UNCOMMITTED";
        case IsolationLevel::kReadCommitted: return "READ COMMITTED";
        case IsolationLevel::kSerializable: return "SERIALIZABLE";
    }
    return "?";
}

bool LocksCompatible(LockMode a, LockMode b) {
    // Rows and columns in the order IS, IX, S, X.
    static constexpr bool kMatrix[4][4] = {
        {true, true, true, false},
        {true, true, false, false},
        {true, false, true, false},
        {false, false, false, false},
    };
    return kMatrix[static_cast<int>(a)][static_cast<int>(b)];
}

bool LockCovers(LockMode held, LockMode requested) {
    switch (held) {
        case LockMode::kExclusive: return true;
        case LockMode::kShared: return requested == LockMode::kShared || requested == LockMode::kIntentionShared;
        case LockMode::kIntentionExclusive:
            return requested == LockMode::kIntentionExclusive || requested == LockMode::kIntentionShared;
        case LockMode::kIntentionShared: return requested == LockMode::kIntentionShared;
    }
    return false;
}

LockMode LockJoin(LockMode a, LockMode b) {
    if (LockCovers(a, b)) return a;
    if (LockCovers(b, a)) return b;
    // Remaining pairs: {S, IX} (would be SIX) -> X.
    return LockMode::kExclusive;
}

std::string ResourceId::ToString() const {
    if (kind == Kind::kTree) {
        return "tree " + std::to_string(tree);
    }
    return "key " + std::to_string(key) + " of tree " + std::to_string(tree);
}

}  // namespace minidb
