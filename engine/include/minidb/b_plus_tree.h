#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "minidb/b_plus_tree_page.h"
#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/page_guard.h"
#include "minidb/transaction.h"

namespace minidb {

// Shape of the tree, measured by walking every node.
struct TreeStats {
    int height = 0;
    std::int64_t num_keys = 0;
    std::int64_t leaf_pages = 0;
    std::int64_t internal_pages = 0;
    double avg_leaf_fill = 0.0;   // num_keys / (leaf_pages * leaf_max_size)
};


// Forward iterator over the leaf chain, in key order.
// Holds exactly one pin: the leaf it is currently on.
//
//   for (auto it = tree.Begin(lo); it.Valid() && it.Key() < hi; it.Next()) { ... }
class BPlusTreeIterator {
public:
    BPlusTreeIterator() = default;
    BPlusTreeIterator(BufferPoolManager* bpm, PageGuard leaf, int index);

    // False once we have walked past the last key of the last leaf.
    bool Valid() const { return guard_.IsValid(); }

    KeyType Key() const { return guard_.As<LeafNode>()->keys[index_]; }
    ValueType Value() const { return guard_.As<LeafNode>()->values[index_]; }

    void Next();

private:
    // If index_ is past the end of this leaf, hop along next_leaf until a
    // key is found or the chain ends.
    void SkipToValid();

    BufferPoolManager* bpm_ = nullptr;
    PageGuard guard_;
    int index_ = 0;
};


// Disk-backed B+ tree mapping int64 keys to int64 values (unique keys).
//
// The root page id and node size limits live in a header page, so the
// tree can be reopened later from just the header page id.
//
// Every node access goes through the buffer pool; each Find touches
// exactly Height() pages plus the header. Not thread-safe.
//
// Logging (M2): modifying calls take a Transaction*. When the buffer pool has
// a log manager, every page change is logged through PageGuard::BeginWrite,
// and every successful Insert/Remove ends with an OP_END record so that
// rollback can undo it LOGICALLY (Remove the key / Insert it back) even if
// the pages have changed shape since (splits, merges). Without a log
// manager, txn may be nullptr and nothing is logged (the M1 behaviour).
class BPlusTree {
public:
    // header_page_id == kInvalidPageId: create a new, empty tree with the
    // given node size limits (defaults = what physically fits in a page).
    // Otherwise: open an existing tree; its stored limits are used and the
    // size arguments are ignored.
    // txn: the transaction that creates the tree (needed only when logging).
    explicit BPlusTree(BufferPoolManager* bpm,
                       page_id_t header_page_id = kInvalidPageId,
                       int leaf_max_size = kLeafCapacity,
                       int internal_max_size = kInternalCapacity,
                       Transaction* txn = nullptr);


    // Point lookup. nullopt if the key is not in the tree.
    std::optional<ValueType> Find(KeyType key) const;

    // Inserts key -> value. Returns false (and changes nothing) if the key
    // already exists. Splits full nodes on the way back up.
    bool Insert(KeyType key, ValueType value, Transaction* txn = nullptr);

    // Removes key. Returns false if it was not there. Underfull nodes borrow
    // from a sibling or merge with it; the tree shrinks when the root is
    // left with a single child.
    bool Remove(KeyType key, Transaction* txn = nullptr);


    // Iterator at the first key >= lo (invalid if there is none).
    BPlusTreeIterator Begin(KeyType lo) const;

    // Iterator at the smallest key.
    BPlusTreeIterator Begin() const;


    bool IsEmpty() const;

    // Number of levels: 0 = empty tree, 1 = root is a leaf.
    int Height() const;

    // Walks the whole tree. O(number of pages): for tests and reports only.
    TreeStats Stats() const;

    // Walks the whole tree and checks every B+ tree invariant: same leaf
    // depth, node sizes within limits, keys sorted and inside their parent's
    // separator range, intact leaf chain. Returns "" if the tree is valid,
    // otherwise a description of the first violation. Used after crash
    // recovery (tests and the dashboard's "Verify" button).
    std::string CheckIntegrity() const;


    page_id_t HeaderPageId() const { return header_page_id_; }
    page_id_t RootPageId() const;

    int LeafMaxSize() const { return leaf_max_size_; }
    int InternalMaxSize() const { return internal_max_size_; }

private:
    struct PathEntry {
        page_id_t page_id;   // an internal node on the way down
        int child_index;     // which child we followed from it
    };

    void SetRootPageId(page_id_t root, Transaction* txn);

    bool InsertImpl(KeyType key, ValueType value, Transaction* txn);
    bool RemoveImpl(KeyType key, Transaction* txn, ValueType* removed_value);

    // Appends the OP_END record that makes a finished Insert/Remove undoable
    // as one logical step. undo_next = the transaction's last LSN before the
    // operation started. No-op without a log manager or while compensating.
    void LogOperationEnd(Transaction* txn, OpKind op, KeyType key, ValueType value, lsn_t undo_next);

    // Drops a page that is no longer part of the tree.
    void FreePage(page_id_t page_id);

    int LeafMinSize() const { return (leaf_max_size_ + 1) / 2; }          // ceil(max / 2)
    int InternalMinSize() const { return (internal_max_size_ + 1) / 2; }  // ceil(max / 2)

    // Fix the underfull child at `index` of `parent` by borrowing from a
    // sibling (returns false) or merging with one (returns true: the parent
    // lost a child and may now be underfull itself).
    bool FixLeafUnderflow(PageGuard& parent, int index, Transaction* txn);
    bool FixInternalUnderflow(PageGuard& parent, int index, Transaction* txn);

    // Removes children[index] and keys[index] (index >= 1) from a node.
    static void RemoveFromInternal(InternalNode* node, int index);

    // After `left` split into left + right, tell the parent (the last
    // entry of `path`) that keys >= `separator` now live in `right`.
    // Recurses upward if the parent is full; makes a new root at the top.
    void InsertIntoParent(std::vector<page_id_t>& path, page_id_t left,
                          KeyType separator, page_id_t right, Transaction* txn);

    BufferPoolManager* bpm_;
    page_id_t header_page_id_;

    int leaf_max_size_;
    int internal_max_size_;
};

}  // namespace minidb
