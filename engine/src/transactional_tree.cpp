#include "minidb/transactional_tree.h"

namespace minidb {

void TransactionalTree::LockForWrite(Transaction* txn, KeyType key) {
    // Intention lock on the tree first (hierarchical locking: announce at the
    // coarse level what you are about to do at the fine level), then the key.
    locks_->Lock(txn, TreeLock(), LockMode::kIntentionExclusive);
    locks_->Lock(txn, KeyLock(key), LockMode::kExclusive);
}


std::optional<ValueType> TransactionalTree::Get(Transaction* txn, KeyType key) {
    switch (txn->isolation) {
        case IsolationLevel::kReadUncommitted:
            return tree_->Find(key);   // no locks: may see uncommitted data

        case IsolationLevel::kReadCommitted: {
            locks_->Lock(txn, TreeLock(), LockMode::kIntentionShared);
            locks_->Lock(txn, KeyLock(key), LockMode::kShared);   // waits for any writer of this key to finish
            std::optional<ValueType> value = tree_->Find(key);
            // Short read lock: released at once, unless this transaction also
            // holds it for a write (then it must stay until the end).
            auto held = txn->locks.find(KeyLock(key));
            if (held != txn->locks.end() && held->second == LockMode::kShared) {
                locks_->Unlock(txn, KeyLock(key));
            }
            return value;
        }

        case IsolationLevel::kSerializable:
            locks_->Lock(txn, TreeLock(), LockMode::kIntentionShared);
            locks_->Lock(txn, KeyLock(key), LockMode::kShared);     // kept until commit
            return tree_->Find(key);
    }
    return std::nullopt;
}


bool TransactionalTree::Insert(Transaction* txn, KeyType key, ValueType value) {
    LockForWrite(txn, key);
    return tree_->Insert(key, value, txn);
}


bool TransactionalTree::Remove(Transaction* txn, KeyType key) {
    LockForWrite(txn, key);
    return tree_->Remove(key, txn);
}


void TransactionalTree::Put(Transaction* txn, KeyType key, ValueType value) {
    LockForWrite(txn, key);
    tree_->Remove(key, txn);
    tree_->Insert(key, value, txn);
}


std::vector<std::pair<KeyType, ValueType>> TransactionalTree::Scan(Transaction* txn, KeyType lo, KeyType hi) {
    bool lock = txn->isolation != IsolationLevel::kReadUncommitted;
    if (lock) {
        // S on the whole tree: conflicts with every writer's IX, so no key in
        // the range can be inserted, removed or changed meanwhile (no phantoms).
        // Coarse, but simple and correct; key-range locking would be finer.
        locks_->Lock(txn, TreeLock(), LockMode::kShared);
    }

    std::vector<std::pair<KeyType, ValueType>> out;
    for (auto it = tree_->Begin(lo); it.Valid() && it.Key() < hi; it.Next()) {
        out.emplace_back(it.Key(), it.Value());
    }

    if (lock && txn->isolation == IsolationLevel::kReadCommitted) {
        auto held = txn->locks.find(TreeLock());
        if (held != txn->locks.end() && held->second == LockMode::kShared) {
            locks_->Unlock(txn, TreeLock());
        }
    }
    return out;
}

}  // namespace minidb
