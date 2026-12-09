#pragma once

#include <optional>
#include <utility>
#include <vector>

#include "minidb/b_plus_tree.h"
#include "minidb/lock_manager.h"
#include "minidb/transaction.h"

namespace minidb {

// A B+ tree seen through transactions: every call takes the locks its
// transaction's isolation level requires, then runs the tree operation.
// (BPlusTree itself only latches pages; it knows nothing about locks.)
//
// Lock protocol (strict 2PL: locks taken here are released at commit/abort,
// except READ COMMITTED's read locks, released right after the read):
//
//   operation  READ UNCOMMITTED   READ COMMITTED           SERIALIZABLE
//   Get        none               IS tree, S key (short)   IS tree, S key
//   Scan       none               S tree (short)           S tree
//   Insert     IX tree, X key     IX tree, X key           IX tree, X key
//   Remove     IX tree, X key     IX tree, X key           IX tree, X key
//   Update     IX tree, X key     IX tree, X key           IX tree, X key
//
// Writes always take X locks held to the end, at every level: otherwise a
// rollback's logical undo could clobber another transaction's change.
//
// Any call may throw TransactionAbortedError (deadlock victim); the caller
// must then Abort the transaction (and may retry it as a new one).
class TransactionalTree {
public:
    TransactionalTree(BPlusTree* tree, LockManager* locks) : tree_(tree), locks_(locks) {}

    std::optional<ValueType> Get(Transaction* txn, KeyType key);

    // false if the key already exists (nothing changed).
    bool Insert(Transaction* txn, KeyType key, ValueType value);

    // false if the key was not there.
    bool Remove(Transaction* txn, KeyType key);

    // Sets key's value (inserting it if absent). Implemented as Remove +
    // Insert, so it is undone like those two.
    void Put(Transaction* txn, KeyType key, ValueType value);

    // All pairs with lo <= key < hi, in key order.
    std::vector<std::pair<KeyType, ValueType>> Scan(Transaction* txn, KeyType lo, KeyType hi);

    BPlusTree* Tree() { return tree_; }

private:
    ResourceId TreeLock() const { return ResourceId::Tree(tree_->HeaderPageId()); }
    ResourceId KeyLock(KeyType key) const { return ResourceId::Key(tree_->HeaderPageId(), key); }

    void LockForWrite(Transaction* txn, KeyType key);

    BPlusTree* tree_;
    LockManager* locks_;
};

}  // namespace minidb
