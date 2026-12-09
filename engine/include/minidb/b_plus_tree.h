#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "minidb/b_plus_tree_page.h"
#include "minidb/buffer_pool_manager.h"
#include "minidb/config.h"
#include "minidb/page_guard.h"
#include "minidb/transaction.h"

namespace minidb {

class BPlusTree;

// Shape of the tree, measured by walking every node.
struct TreeStats {
    int height = 0;
    std::int64_t num_keys = 0;
    std::int64_t leaf_pages = 0;
    std::int64_t internal_pages = 0;
    double avg_leaf_fill = 0.0;   // num_keys / (leaf_pages * leaf_max_size)
};


// Forward iterator over the leaf chain, in key order.
// Holds exactly one pin and one READ latch: the leaf it is currently on.
//
//   for (auto it = tree.Begin(lo); it.Valid() && it.Key() < hi; it.Next()) { ... }
//
// Key() decodes an 8-byte int64 key (trees used through the int64 API);
// KeyBytes() returns the raw key of any tree.
//
// Concurrency: moving to the next leaf uses a TRY-latch. Writers that merge
// or borrow may latch a leaf and then its LEFT sibling (right-to-left), so a
// scan that waited for the right leaf while holding the left one could
// deadlock with them. If the try fails, the iterator lets go of everything
// and re-descends from the root to the first key after the last one it
// returned. The scan sees every key that existed for its whole duration;
// keys inserted or removed during the scan may or may not be seen.
class BPlusTreeIterator {
public:
    BPlusTreeIterator() = default;
    // resume_from: the smallest key this iterator may still return (the scan's
    // lower bound); used to re-descend after a failed try-latch.
    BPlusTreeIterator(const BPlusTree* tree, BufferPoolManager* bpm, PageGuard leaf, int index,
                      std::string resume_from);

    // False once we have walked past the last key of the last leaf.
    bool Valid() const { return guard_.IsValid(); }

    KeyType Key() const { return DecodeInt64Key(guard_.As<LeafNode>()->KeyAt(index_)); }
    std::string_view KeyBytes() const {
        const LeafNode* leaf = guard_.As<LeafNode>();
        return std::string_view(leaf->KeyAt(index_), static_cast<std::size_t>(leaf->KeySize()));
    }
    ValueType Value() const { return guard_.As<LeafNode>()->ValueAt(index_); }

    void Next();

private:
    // If index_ is past the end of this leaf, hop along next_leaf until a
    // key is found or the chain ends.
    void SkipToValid();

    const BPlusTree* tree_ = nullptr;
    BufferPoolManager* bpm_ = nullptr;
    PageGuard guard_;
    int index_ = 0;
    std::string resume_from_;   // key bytes
};


// Disk-backed B+ tree mapping unique keys to int64 values.
//
// Keys (M5): byte strings of one fixed size per tree, compared with memcmp
// (see b_plus_tree_page.h). A tree created with key_size 8 can be used with
// the int64 API (Insert(5, ...)), which encodes keys with EncodeInt64Key;
// secondary indexes use the byte API with keys from key_codec.h.
//
// The root page id and node size limits live in a header page, so the
// tree can be reopened later from just the header page id.
//
// Logging (M2): modifying calls take a Transaction*. When the buffer pool has
// a log manager, every page change is logged through PageGuard::BeginWrite,
// and every successful Insert/Remove ends with an OP_END record so that
// rollback can undo it LOGICALLY (Remove the key / Insert it back) even if
// the pages have changed shape since (splits, merges). Without a log
// manager, txn may be nullptr and nothing is logged (the M1 behaviour).
//
// Concurrency (M3): Find, Begin, Insert and Remove may be called from many
// threads at once. Pages are protected by their latches, taken top-down
// ("latch crabbing"):
//   - Readers: latch the child (shared), then release the parent.
//   - Writers, OPTIMISTIC (tried first): shared latches down to the leaf's
//     parent, exclusive latch on the leaf only. If the leaf would split or
//     underflow, give up and retry pessimistically.
//   - Writers, PESSIMISTIC: exclusive latches from the header page down; an
//     ancestor is released as soon as a node below it is "safe" (cannot split
//     or underflow), because then the change cannot reach the ancestor.
// Every page an operation changes stays write-latched until the operation's
// page records AND its OP_END are in the log. That is what keeps physical
// undo of an unfinished operation correct after a crash (ADR 0017): no other
// thread can have changed those pages in between.
//
// Height(), Stats() and CheckIntegrity() take one latch at a time, so they
// see a consistent tree only when no writer is running.
class BPlusTree {
public:
    // header_page_id == kInvalidPageId: create a new, empty tree with the
    // given node size limits (0 = what physically fits in a page for this
    // key size) and key size (1..kMaxKeySize bytes).
    // Otherwise: open an existing tree; its stored limits and key size are
    // used and the other arguments are ignored.
    // txn: the transaction that creates the tree (needed only when logging).
    explicit BPlusTree(BufferPoolManager* bpm,
                       page_id_t header_page_id = kInvalidPageId,
                       int leaf_max_size = 0,
                       int internal_max_size = 0,
                       Transaction* txn = nullptr,
                       int key_size = 8);


    // ---- Byte-key API: `key` must be exactly KeySize() bytes. ----

    // Point lookup. nullopt if the key is not in the tree.
    std::optional<ValueType> Find(std::string_view key) const;

    // Inserts key -> value. Returns false (and changes nothing) if the key
    // already exists. Splits full nodes on the way back up.
    bool Insert(std::string_view key, ValueType value, Transaction* txn = nullptr);

    // Removes key. Returns false if it was not there. Underfull nodes borrow
    // from a sibling or merge with it; the tree shrinks when the root is
    // left with a single child. If `removed_value` is given, it receives the
    // value that was stored under the key.
    bool Remove(std::string_view key, Transaction* txn = nullptr, ValueType* removed_value = nullptr);

    // Iterator at the first key >= lo (invalid if there is none).
    BPlusTreeIterator Begin(std::string_view lo) const;

    // Iterator at the smallest key.
    BPlusTreeIterator Begin() const;


    // ---- int64 API (trees with 8-byte keys): encodes and forwards. ----
    std::optional<ValueType> Find(KeyType key) const { return Find(std::string_view(EncodeInt64Key(key))); }
    bool Insert(KeyType key, ValueType value, Transaction* txn = nullptr) {
        return Insert(std::string_view(EncodeInt64Key(key)), value, txn);
    }
    bool Remove(KeyType key, Transaction* txn = nullptr) { return Remove(std::string_view(EncodeInt64Key(key)), txn); }
    BPlusTreeIterator Begin(KeyType lo) const { return Begin(std::string_view(EncodeInt64Key(lo))); }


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
    int KeySize() const { return key_size_; }
    int InternalMaxSize() const { return internal_max_size_; }

    // Benchmarks and tests: turn the optimistic first attempt off (every
    // write then latches pessimistically from the header page down).
    void SetOptimisticWrites(bool on) { optimistic_ = on; }

    // The pages a lookup of `key` visits, root first, leaf last (for the
    // dashboard's search animation), and the key's position in that leaf
    // (where it is, or would be inserted). Read-crabs like Find. Empty if the
    // tree is empty.
    struct SearchPathResult {
        std::vector<page_id_t> pages;
        int leaf_index = 0;
    };
    SearchPathResult SearchPath(std::string_view key) const;

    // How many optimistic writes had to restart pessimistically.
    std::uint64_t OptimisticRetries() const { return optimistic_retries_.load(); }

private:
    friend class BPlusTreeIterator;   // re-descends with FindLeaf

    // Read-crabs from the root to the leaf where key `lo` is or would be;
    // *index = its position there. Empty guard if the tree is empty.
    PageGuard FindLeaf(const char* lo, int* index) const;

    // Everything one write operation holds until it ends.
    //
    // std::deque, not std::vector: push_back on a deque never moves existing
    // elements, so references to guards already stored stay valid while
    // more are added (code below keeps such references).
    struct WriteContext {
        explicit WriteContext(Transaction* t) : txn(t) {}

        Transaction* txn;
        PageGuard header;                   // write-latched while the root may change
        std::deque<PageGuard> path;         // write-latched ancestors (root first)
        std::deque<int> child_index;        // remove: which child was followed from path[i]
        std::deque<PageGuard> kept;         // pages this operation changed (or freed)
        std::vector<page_id_t> to_free;     // pages to drop from the pool at the end

        // Drop latches on ancestors that this operation can no longer change.
        void ReleaseAncestors() {
            header.Release();
            path.clear();
            child_index.clear();
        }

        PageGuard& Keep(PageGuard&& guard) {
            kept.push_back(std::move(guard));
            return kept.back();
        }

        // Log every pending page change (latches stay held).
        void LogAll() {
            header.LogPending();
            for (PageGuard& g : path) g.LogPending();
            for (PageGuard& g : kept) g.LogPending();
        }

        // The operation failed half-way: put every page back as it was.
        void RestoreAll() {
            header.RestoreSnapshot();
            for (PageGuard& g : path) g.RestoreSnapshot();
            for (PageGuard& g : kept) g.RestoreSnapshot();
        }

        void ReleaseAll() {
            kept.clear();
            path.clear();
            child_index.clear();
            header.Release();
        }
    };

    enum class Attempt { kDone, kNotFound, kRetry };

    void SetRootPageId(PageGuard& header, page_id_t root, Transaction* txn);

    // Runs one write operation: optimistic attempt, pessimistic fallback,
    // OP_END while latches are held, cleanup on exceptions.
    template <typename Optimistic, typename Pessimistic>
    bool RunWrite(Transaction* txn, OpKind op, const char* key, ValueType* value,
                  Optimistic optimistic, Pessimistic pessimistic);

    Attempt InsertOptimistic(const char* key, ValueType value, WriteContext& ctx);
    bool InsertPessimistic(const char* key, ValueType value, WriteContext& ctx);
    Attempt RemoveOptimistic(const char* key, WriteContext& ctx, ValueType* removed_value);
    bool RemovePessimistic(const char* key, WriteContext& ctx, ValueType* removed_value);

    // Throws std::invalid_argument unless key.size() == KeySize().
    void CheckKeySize(std::string_view key) const;

    // Optimistic descent: shared latches down to the leaf's parent, then an
    // exclusive latch on the leaf. Returns an empty guard if the tree is empty.
    // `leaf_is_root` tells whether the leaf has no parent.
    PageGuard DescendToLeafForWrite(const char* key, bool* leaf_is_root);

    // Appends the OP_END record that makes a finished Insert/Remove undoable
    // as one logical step (or, while compensating, the CLR that closes an
    // inverse operation). undo_next = the transaction's last LSN before the
    // operation started. No-op without a log manager.
    void LogOperationEnd(Transaction* txn, OpKind op, const char* key, ValueType value, lsn_t undo_next);

    // Tells the dashboard's event log (if the pool has one) about a split,
    // merge or root change.
    void Publish(EventType type, std::int64_t a, std::int64_t b = 0, const char* detail = "") const {
        if (EventLog* e = bpm_->Events()) e->Publish(type, a, b, detail);
    }

    int LeafMinSize() const { return (leaf_max_size_ + 1) / 2; }          // ceil(max / 2)
    int InternalMinSize() const { return (internal_max_size_ + 1) / 2; }  // ceil(max / 2)

    // "Safe" nodes: the operation cannot propagate above them.
    bool SafeForInsert(const PageGuard& node) const;
    bool SafeForRemove(const PageGuard& node, bool is_root) const;

    // Fix the underfull child `node` at position `index` of `parent` by
    // borrowing from a sibling (returns false) or merging with one (returns
    // true: the parent lost a child and may now be underfull itself).
    // `node` is handed over: it ends up in ctx.kept.
    bool FixLeafUnderflow(PageGuard& parent, int index, PageGuard node, WriteContext& ctx);
    bool FixInternalUnderflow(PageGuard& parent, int index, PageGuard node, WriteContext& ctx);

    // After `left` split into left + right, tell the parent (the last guard
    // of ctx.path) that keys >= `separator` now live in `right`.
    // Recurses upward if the parent is full; makes a new root at the top.
    void InsertIntoParent(WriteContext& ctx, page_id_t left, const std::string& separator, page_id_t right);

    BufferPoolManager* bpm_;
    page_id_t header_page_id_;

    int leaf_max_size_;
    int internal_max_size_;
    int key_size_;

    bool optimistic_ = true;
    mutable std::atomic<std::uint64_t> optimistic_retries_{0};
};

}  // namespace minidb
