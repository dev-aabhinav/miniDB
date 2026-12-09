#include "minidb/b_plus_tree.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "minidb/page_guard.h"

namespace minidb {

BPlusTree::BPlusTree(BufferPoolManager* bpm, page_id_t header_page_id,
                     int leaf_max_size, int internal_max_size, Transaction* txn)
    : bpm_(bpm),
      header_page_id_(header_page_id),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size) {

    if (header_page_id_ == kInvalidPageId) {
        // A split needs room for at least 2 keys / 3 children, and a node
        // can never hold more than physically fits in its page.
        if (leaf_max_size_ < 2 || leaf_max_size_ > kLeafCapacity ||
            internal_max_size_ < 3 || internal_max_size_ > kInternalCapacity) {
            throw std::invalid_argument("invalid B+ tree node size limits");
        }

        // New tree: a header page that says "no root yet".
        PageGuard header = NewPageWrite(bpm_, &header_page_id_);
        header.BeginWrite(txn);
        TreeHeaderPage* h = header.As<TreeHeaderPage>();

        h->root_page_id = kInvalidPageId;
        h->leaf_max_size = leaf_max_size_;
        h->internal_max_size = internal_max_size_;
    } else {
        // Existing tree: use the limits it was created with.
        PageGuard header = FetchPageRead(bpm_, header_page_id_);
        leaf_max_size_ = header.As<TreeHeaderPage>()->leaf_max_size;
        internal_max_size_ = header.As<TreeHeaderPage>()->internal_max_size;
    }
}


page_id_t BPlusTree::RootPageId() const {
    PageGuard header = FetchPageRead(bpm_, header_page_id_);
    return header.As<TreeHeaderPage>()->root_page_id;
}


void BPlusTree::SetRootPageId(PageGuard& header, page_id_t root, Transaction* txn) {
    header.BeginWrite(txn);
    header.As<TreeHeaderPage>()->root_page_id = root;
}


bool BPlusTree::IsEmpty() const {
    return RootPageId() == kInvalidPageId;
}


bool BPlusTree::SafeForInsert(const PageGuard& node) const {
    // One more entry fits without splitting.
    if (GetNodeType(node.Data()) == NodeType::kLeaf) {
        return node.As<LeafNode>()->Size() < leaf_max_size_;
    }
    return node.As<InternalNode>()->Size() < internal_max_size_;
}


bool BPlusTree::SafeForRemove(const PageGuard& node, bool is_root) const {
    // One entry can go without an underflow (or, for the root, without the
    // tree changing height or becoming empty: both change the header page).
    if (GetNodeType(node.Data()) == NodeType::kLeaf) {
        int n = node.As<LeafNode>()->Size();
        return is_root ? n > 1 : n > LeafMinSize();
    }
    int n = node.As<InternalNode>()->Size();
    return is_root ? n > 2 : n > InternalMinSize();
}


// ---------------------------------------------------------------
// Find: read crabbing
// ---------------------------------------------------------------

std::optional<ValueType> BPlusTree::Find(KeyType key) const {
    PageGuard guard = FetchPageRead(bpm_, header_page_id_);
    page_id_t root = guard.As<TreeHeaderPage>()->root_page_id;

    if (root == kInvalidPageId) {
        return std::nullopt;
    }

    // Latch the root BEFORE letting go of the header: otherwise a writer could
    // replace the root in between and we would read a page that is no longer
    // part of the tree.
    guard = FetchPageRead(bpm_, root);

    // Walk down. The right side runs first: the child is pinned and latched,
    // THEN the move-assignment releases the parent. That is latch crabbing.
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        page_id_t child = guard.As<InternalNode>()->ChildFor(key);
        guard = FetchPageRead(bpm_, child);
    }

    return guard.As<LeafNode>()->Lookup(key);
}


// ---------------------------------------------------------------
// Write operations: shared driver
// ---------------------------------------------------------------

void BPlusTree::LogOperationEnd(Transaction* txn, OpKind op, KeyType key, ValueType value,
                                lsn_t undo_next) {
    LogManager* log = bpm_->GetLogManager();
    if (log == nullptr || txn == nullptr) {
        return;
    }
    LogRecord record;
    if (txn->compensating) {
        // This operation is rollback's inverse of an earlier one. Close it with
        // the CLR (never undone) instead of an OP_END (which would be undone).
        record.type = LogRecordType::kClr;
        record.undo_next = txn->compensation_undo_next;
    } else {
        record.type = LogRecordType::kOpEnd;
        record.op = op;
        record.tree_header_page = header_page_id_;
        record.key = key;
        record.value = value;
        record.undo_next = undo_next;
    }
    log->Append(record, txn);
}


template <typename Optimistic, typename Pessimistic>
bool BPlusTree::RunWrite(Transaction* txn, OpKind op, KeyType key, ValueType* value,
                         Optimistic optimistic, Pessimistic pessimistic) {
    // A checkpoint must not run while this operation is half-done.
    std::shared_lock<std::shared_mutex> no_checkpoint(bpm_->CheckpointLatch());

    // Where this transaction's log was BEFORE the operation: the OP_END points
    // there, so rollback can skip all of this operation's page records.
    lsn_t before = (txn != nullptr) ? txn->prev_lsn.load() : kInvalidLsn;

    WriteContext ctx(txn);
    bool changed = false;
    try {
        Attempt attempt = optimistic_ ? optimistic(ctx) : Attempt::kRetry;
        if (attempt == Attempt::kRetry) {
            if (optimistic_) {
                ++optimistic_retries_;
            }
            ctx.ReleaseAll();          // the optimistic attempt changed nothing
            changed = pessimistic(ctx);
        } else {
            changed = (attempt == Attempt::kDone);
        }

        if (changed) {
            // While EVERY changed page is still write-latched: first its page
            // records, then the OP_END. If a crash comes before the OP_END,
            // recovery undoes the page records physically, which is only safe
            // because no other thread could touch these pages in between.
            ctx.LogAll();
            LogOperationEnd(txn, op, key, *value, before);
        }
    } catch (...) {
        // Failed half-way (e.g. the buffer pool is full in the middle of a
        // split): put the pages back before anyone else can see them.
        ctx.RestoreAll();
        ctx.ReleaseAll();
        throw;
    }

    std::vector<page_id_t> to_free = std::move(ctx.to_free);
    ctx.ReleaseAll();

    // Pages that left the tree (merged away, old root) are dropped from the
    // pool. If some thread happens to have one pinned for a moment (a scan's
    // try-latch), DeletePage refuses; the page then simply stays as an
    // unreachable frame until it is evicted. Page ids are never reused, so
    // nothing can confuse it with a live page.
    for (page_id_t pid : to_free) {
        bpm_->DeletePage(pid);
    }
    return changed;
}


PageGuard BPlusTree::DescendToLeafForWrite(KeyType key, bool* leaf_is_root) {
    PageGuard header = FetchPageRead(bpm_, header_page_id_);
    page_id_t root = header.As<TreeHeaderPage>()->root_page_id;
    if (root == kInvalidPageId) {
        return PageGuard();
    }

    PageGuard node = FetchPageRead(bpm_, root);
    if (GetNodeType(node.Data()) == NodeType::kLeaf) {
        // The root is a leaf: swap the shared latch for an exclusive one. The
        // header stays read-latched meanwhile, so the root cannot be replaced
        // (that needs the header's write latch) while we hold neither latch on it.
        node.Release();
        *leaf_is_root = true;
        return FetchPageWrite(bpm_, root);   // header released when we return
    }

    header.Release();
    *leaf_is_root = false;
    while (true) {
        page_id_t child = node.As<InternalNode>()->ChildFor(key);
        PageGuard next = FetchPageRead(bpm_, child);
        if (GetNodeType(next.Data()) == NodeType::kLeaf) {
            // Same swap, protected by the parent's shared latch: a split or
            // merge of this leaf needs the parent's write latch, so `child` is
            // still a leaf of `node` when we get the exclusive latch.
            next.Release();
            return FetchPageWrite(bpm_, child);   // parent released when we return
        }
        node = std::move(next);
    }
}


// ---------------------------------------------------------------
// Insert
// ---------------------------------------------------------------

bool BPlusTree::Insert(KeyType key, ValueType value, Transaction* txn) {
    return RunWrite(
        txn, OpKind::kInsert, key, &value,
        [&](WriteContext& ctx) { return InsertOptimistic(key, value, ctx); },
        [&](WriteContext& ctx) { return InsertPessimistic(key, value, ctx); });
}


BPlusTree::Attempt BPlusTree::InsertOptimistic(KeyType key, ValueType value, WriteContext& ctx) {
    bool leaf_is_root = false;
    PageGuard leaf_guard = DescendToLeafForWrite(key, &leaf_is_root);
    if (!leaf_guard.IsValid()) {
        return Attempt::kRetry;   // empty tree: creating the root needs the header's write latch
    }

    const LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);
    if (pos < n && leaf->keys[pos] == key) {
        return Attempt::kNotFound;   // duplicate: nothing to do
    }
    if (n >= leaf_max_size_) {
        return Attempt::kRetry;      // would split: needs the parent's write latch
    }

    PageGuard& g = ctx.Keep(std::move(leaf_guard));
    g.BeginWrite(ctx.txn);
    LeafNode* w = g.As<LeafNode>();
    std::copy_backward(w->keys + pos, w->keys + n, w->keys + n + 1);
    std::copy_backward(w->values + pos, w->values + n, w->values + n + 1);
    w->keys[pos] = key;
    w->values[pos] = value;
    ++w->header.size;
    return Attempt::kDone;
}


bool BPlusTree::InsertPessimistic(KeyType key, ValueType value, WriteContext& ctx) {
    ctx.header = FetchPageWrite(bpm_, header_page_id_);
    page_id_t root = ctx.header.As<TreeHeaderPage>()->root_page_id;

    // Empty tree: the first key gets a leaf, which is also the root.
    if (root == kInvalidPageId) {
        page_id_t leaf_pid;
        PageGuard& g = ctx.Keep(NewPageWrite(bpm_, &leaf_pid));
        g.BeginWrite(ctx.txn);
        LeafNode* leaf = g.As<LeafNode>();
        leaf->Init();
        leaf->keys[0] = key;
        leaf->values[0] = value;
        leaf->header.size = 1;
        SetRootPageId(ctx.header, leaf_pid, ctx.txn);
        return true;
    }

    // 1) Walk down with write latches. ctx.path holds the nodes that might
    //    still change; everything above the lowest SAFE node is released.
    ctx.path.push_back(FetchPageWrite(bpm_, root));
    if (SafeForInsert(ctx.path.back())) {
        ctx.header.Release();   // the root will not split: the root id will not change
    }
    while (GetNodeType(ctx.path.back().Data()) == NodeType::kInternal) {
        page_id_t child = ctx.path.back().As<InternalNode>()->ChildFor(key);
        PageGuard c = FetchPageWrite(bpm_, child);
        if (SafeForInsert(c)) {
            ctx.ReleaseAncestors();   // a split cannot reach above c
        }
        ctx.path.push_back(std::move(c));
    }

    PageGuard& leaf_guard = ctx.path.back();
    LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);

    // 2) Unique keys: refuse duplicates.
    if (pos < n && leaf->keys[pos] == key) {
        return false;
    }

    leaf_guard.BeginWrite(ctx.txn);

    // 3) Room in the leaf (possible: another thread may have removed a key
    //    since the optimistic attempt).
    if (n < leaf_max_size_) {
        std::copy_backward(leaf->keys + pos, leaf->keys + n, leaf->keys + n + 1);
        std::copy_backward(leaf->values + pos, leaf->values + n, leaf->values + n + 1);
        leaf->keys[pos] = key;
        leaf->values[pos] = value;
        ++leaf->header.size;
        return true;
    }

    // 4) Leaf full: SPLIT. Get the new page FIRST: if the pool is full this
    //    throws before anything changed.
    page_id_t right_pid;
    PageGuard& right_guard = ctx.Keep(NewPageWrite(bpm_, &right_pid));
    right_guard.BeginWrite(ctx.txn);

    // All n + 1 entries in sorted order, including the new one.
    std::vector<KeyType> tmp_keys(leaf->keys, leaf->keys + n);
    std::vector<ValueType> tmp_values(leaf->values, leaf->values + n);
    tmp_keys.insert(tmp_keys.begin() + pos, key);
    tmp_values.insert(tmp_values.begin() + pos, value);

    int total = n + 1;
    int left_count = (total + 1) / 2;   // left gets the bigger half
    int right_count = total - left_count;

    LeafNode* right = right_guard.As<LeafNode>();
    right->Init();
    std::copy(tmp_keys.begin() + left_count, tmp_keys.end(), right->keys);
    std::copy(tmp_values.begin() + left_count, tmp_values.end(), right->values);
    right->header.size = right_count;

    std::copy(tmp_keys.begin(), tmp_keys.begin() + left_count, leaf->keys);
    std::copy(tmp_values.begin(), tmp_values.begin() + left_count, leaf->values);
    leaf->header.size = left_count;

    // Keep the leaf chain intact: left -> right -> (old right neighbour).
    right->header.next_leaf = leaf->header.next_leaf;
    leaf->header.next_leaf = right_pid;

    // COPY UP: the right leaf's first key goes to the parent as a separator,
    // and it also stays in the leaf (leaves must hold every key).
    KeyType separator = right->keys[0];
    page_id_t left_pid = leaf_guard.PageId();

    // The leaf is done; ctx.path must now hold only its ancestors.
    ctx.kept.push_back(std::move(ctx.path.back()));
    ctx.path.pop_back();

    InsertIntoParent(ctx, left_pid, separator, right_pid);
    return true;
}


void BPlusTree::InsertIntoParent(WriteContext& ctx, page_id_t left, KeyType separator, page_id_t right) {
    // No parent left in the path: `left` was the root. Make a new root above
    // both halves. This is the ONLY place the tree grows taller (it grows at
    // the top, so every leaf stays at the same depth). The header is still
    // latched: the old root was unsafe, so it was never released.
    if (ctx.path.empty()) {
        if (!ctx.header.IsValid()) {
            throw std::logic_error("B+ tree: split reached the root without the header latch");
        }
        page_id_t root_pid;
        PageGuard& root_guard = ctx.Keep(NewPageWrite(bpm_, &root_pid));
        root_guard.BeginWrite(ctx.txn);

        InternalNode* root = root_guard.As<InternalNode>();
        root->Init();
        root->children[0] = left;
        root->children[1] = right;
        root->keys[1] = separator;
        root->header.size = 2;

        SetRootPageId(ctx.header, root_pid, ctx.txn);
        return;
    }

    PageGuard& guard = ctx.path.back();
    guard.BeginWrite(ctx.txn);
    InternalNode* node = guard.As<InternalNode>();
    int n = node->Size();

    // `left` is the child whose range contained `separator`, so the new
    // child goes right after it.
    int pos = node->ChildIndex(separator) + 1;

    // Room in the parent: shift children[pos..] and keys[pos..] right.
    if (n < internal_max_size_) {
        std::copy_backward(node->children + pos, node->children + n, node->children + n + 1);
        std::copy_backward(node->keys + pos, node->keys + n, node->keys + n + 1);
        node->children[pos] = right;
        node->keys[pos] = separator;
        ++node->header.size;

        ctx.kept.push_back(std::move(ctx.path.back()));
        ctx.path.pop_back();
        return;
    }

    // Parent full: SPLIT the internal node. New page first (see leaf split).
    page_id_t new_pid;
    PageGuard& new_guard = ctx.Keep(NewPageWrite(bpm_, &new_pid));
    new_guard.BeginWrite(ctx.txn);

    // n + 1 children and their separators, in order. tmp_keys[0] is unused,
    // exactly like keys[0] in the node.
    std::vector<page_id_t> tmp_children(node->children, node->children + n);
    std::vector<KeyType> tmp_keys(node->keys, node->keys + n);
    tmp_children.insert(tmp_children.begin() + pos, right);
    tmp_keys.insert(tmp_keys.begin() + pos, separator);

    int total = n + 1;
    int left_count = (total + 1) / 2;

    // PUSH UP: the key between the two halves moves to the parent and is
    // NOT kept in either half (it is only a signpost).
    KeyType push_up = tmp_keys[left_count];

    InternalNode* sibling = new_guard.As<InternalNode>();
    sibling->Init();
    for (int j = 0; j < total - left_count; ++j) {
        sibling->children[j] = tmp_children[left_count + j];
        sibling->keys[j] = (j == 0) ? 0 : tmp_keys[left_count + j];  // keys[0] unused
    }
    sibling->header.size = total - left_count;

    std::copy(tmp_children.begin(), tmp_children.begin() + left_count, node->children);
    std::copy(tmp_keys.begin(), tmp_keys.begin() + left_count, node->keys);
    node->header.size = left_count;

    page_id_t parent_pid = guard.PageId();
    ctx.kept.push_back(std::move(ctx.path.back()));
    ctx.path.pop_back();

    // The split may ripple further up.
    InsertIntoParent(ctx, parent_pid, push_up, new_pid);
}


// ---------------------------------------------------------------
// Remove
// ---------------------------------------------------------------

bool BPlusTree::Remove(KeyType key, Transaction* txn) {
    ValueType removed_value = 0;
    // The removed value is logged in the OP_END so that rollback can put the
    // exact pair back.
    return RunWrite(
        txn, OpKind::kRemove, key, &removed_value,
        [&](WriteContext& ctx) { return RemoveOptimistic(key, ctx, &removed_value); },
        [&](WriteContext& ctx) { return RemovePessimistic(key, ctx, &removed_value); });
}


BPlusTree::Attempt BPlusTree::RemoveOptimistic(KeyType key, WriteContext& ctx, ValueType* removed_value) {
    bool leaf_is_root = false;
    PageGuard leaf_guard = DescendToLeafForWrite(key, &leaf_is_root);
    if (!leaf_guard.IsValid()) {
        return Attempt::kNotFound;   // empty tree
    }

    const LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);
    if (pos >= n || leaf->keys[pos] != key) {
        return Attempt::kNotFound;
    }
    if (!SafeForRemove(leaf_guard, leaf_is_root)) {
        return Attempt::kRetry;   // would underflow (or empty the root)
    }

    PageGuard& g = ctx.Keep(std::move(leaf_guard));
    g.BeginWrite(ctx.txn);
    LeafNode* w = g.As<LeafNode>();
    *removed_value = w->values[pos];
    std::copy(w->keys + pos + 1, w->keys + n, w->keys + pos);
    std::copy(w->values + pos + 1, w->values + n, w->values + pos);
    --w->header.size;
    return Attempt::kDone;
}


bool BPlusTree::RemovePessimistic(KeyType key, WriteContext& ctx, ValueType* removed_value) {
    ctx.header = FetchPageWrite(bpm_, header_page_id_);
    page_id_t root = ctx.header.As<TreeHeaderPage>()->root_page_id;
    if (root == kInvalidPageId) {
        return false;
    }

    // 1) Walk down with write latches, remembering which child we took from
    //    each node still held (ctx.child_index[i] leads from path[i] to path[i+1]).
    ctx.path.push_back(FetchPageWrite(bpm_, root));
    if (SafeForRemove(ctx.path.back(), true)) {
        ctx.header.Release();
    }
    while (GetNodeType(ctx.path.back().Data()) == NodeType::kInternal) {
        const InternalNode* node = ctx.path.back().As<InternalNode>();
        int idx = node->ChildIndex(key);
        PageGuard c = FetchPageWrite(bpm_, node->children[idx]);
        if (SafeForRemove(c, false)) {
            ctx.ReleaseAncestors();
        } else {
            ctx.child_index.push_back(idx);
        }
        ctx.path.push_back(std::move(c));
    }

    // 2) Delete from the leaf: shift the tail left by one.
    PageGuard& leaf_guard = ctx.path.back();
    LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);
    if (pos >= n || leaf->keys[pos] != key) {
        return false;  // not in the tree
    }

    *removed_value = leaf->values[pos];
    leaf_guard.BeginWrite(ctx.txn);
    std::copy(leaf->keys + pos + 1, leaf->keys + n, leaf->keys + pos);
    std::copy(leaf->values + pos + 1, leaf->values + n, leaf->values + pos);
    --leaf->header.size;
    int leaf_size = leaf->Size();

    // 3) Nothing held above the leaf: either the leaf is the root (the header
    //    is still latched) or the leaf was safe.
    if (ctx.path.size() == 1) {
        if (ctx.header.IsValid() && leaf_size == 0) {
            SetRootPageId(ctx.header, kInvalidPageId, ctx.txn);   // the tree is empty
            ctx.to_free.push_back(leaf_guard.PageId());
        }
        ctx.kept.push_back(std::move(ctx.path.back()));
        ctx.path.pop_back();
        return true;
    }
    if (leaf_size >= LeafMinSize()) {
        ctx.kept.push_back(std::move(ctx.path.back()));
        ctx.path.pop_back();
        return true;
    }

    // 4) Leaf underflow: borrow or merge using the parent.
    PageGuard leaf_owned = std::move(ctx.path.back());
    ctx.path.pop_back();
    int index = ctx.child_index.back();
    ctx.child_index.pop_back();

    if (!FixLeafUnderflow(ctx.path.back(), index, std::move(leaf_owned), ctx)) {
        return true;   // borrowed: nothing changes above the parent
    }

    // 5) A merge removed one child from the parent. Walk up while nodes are
    //    underfull, fixing each one with ITS parent.
    while (true) {
        PageGuard& node_guard = ctx.path.back();
        int size = node_guard.As<InternalNode>()->Size();

        if (ctx.path.size() == 1) {
            // Either the root (header still latched) or a safe node.
            if (ctx.header.IsValid() && size == 1) {
                // A root with a single child is useless: that child becomes
                // the root and the tree gets one level shorter.
                SetRootPageId(ctx.header, node_guard.As<InternalNode>()->children[0], ctx.txn);
                ctx.to_free.push_back(node_guard.PageId());
            }
            ctx.kept.push_back(std::move(ctx.path.back()));
            ctx.path.pop_back();
            return true;
        }

        if (size >= InternalMinSize()) {
            ctx.kept.push_back(std::move(ctx.path.back()));
            ctx.path.pop_back();
            return true;
        }

        PageGuard node_owned = std::move(ctx.path.back());
        ctx.path.pop_back();
        index = ctx.child_index.back();
        ctx.child_index.pop_back();

        if (!FixInternalUnderflow(ctx.path.back(), index, std::move(node_owned), ctx)) {
            return true;
        }
        // The parent lost a child: check it next (it is now ctx.path.back()).
    }
}


void BPlusTree::RemoveFromInternal(InternalNode* node, int index) {
    int n = node->Size();
    std::copy(node->children + index + 1, node->children + n, node->children + index);
    std::copy(node->keys + index + 1, node->keys + n, node->keys + index);
    --node->header.size;
}


// Latch order note for both Fix functions: we hold the parent (write) and the
// underfull node (write), and then latch the LEFT sibling, i.e. right-to-left.
// This cannot deadlock:
//   - any other writer that could want these siblings must come through the
//     parent, whose write latch we hold; an optimistic writer that already
//     holds a sibling (it got there before we latched the parent) waits for
//     nothing and finishes;
//   - readers never wait for a latch while holding a leaf (scans use a
//     try-latch to move right), and point lookups hold only one leaf.
bool BPlusTree::FixLeafUnderflow(PageGuard& parent, int index, PageGuard node_in, WriteContext& ctx) {
    // Every branch below changes the parent (a separator or a child pointer).
    parent.BeginWrite(ctx.txn);
    InternalNode* p = parent.As<InternalNode>();

    // Stored in ctx right away, so that if anything below throws, the changes
    // already made to it (the removed key) are restored with the rest.
    PageGuard& node = ctx.Keep(std::move(node_in));
    LeafNode* leaf = node.As<LeafNode>();

    // --- Borrow from the LEFT sibling: take its last entry. ---
    PageGuard left_guard;
    if (index > 0) {
        left_guard = FetchPageWrite(bpm_, p->children[index - 1]);
        if (left_guard.As<LeafNode>()->Size() > LeafMinSize()) {
            PageGuard& lg = ctx.Keep(std::move(left_guard));
            lg.BeginWrite(ctx.txn);
            LeafNode* left = lg.As<LeafNode>();
            int n = leaf->Size();
            int ln = left->Size();

            std::copy_backward(leaf->keys, leaf->keys + n, leaf->keys + n + 1);
            std::copy_backward(leaf->values, leaf->values + n, leaf->values + n + 1);
            leaf->keys[0] = left->keys[ln - 1];
            leaf->values[0] = left->values[ln - 1];
            ++leaf->header.size;
            --left->header.size;

            // Separator must equal the first key of the right-hand leaf.
            p->keys[index] = leaf->keys[0];
            return false;
        }
    }

    // --- Borrow from the RIGHT sibling: take its first entry. ---
    if (index + 1 < p->Size()) {
        PageGuard right_guard = FetchPageWrite(bpm_, p->children[index + 1]);
        if (right_guard.As<LeafNode>()->Size() > LeafMinSize()) {
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            rg.BeginWrite(ctx.txn);
            LeafNode* right = rg.As<LeafNode>();
            int n = leaf->Size();
            int rn = right->Size();

            leaf->keys[n] = right->keys[0];
            leaf->values[n] = right->values[0];
            ++leaf->header.size;
            std::copy(right->keys + 1, right->keys + rn, right->keys);
            std::copy(right->values + 1, right->values + rn, right->values);
            --right->header.size;

            // The right leaf's first key changed: update its separator.
            p->keys[index + 1] = right->keys[0];
            return false;
        }

        if (index == 0) {
            // --- MERGE the right sibling into this leaf (we have no left one). ---
            PageGuard& rg = ctx.Keep(std::move(right_guard));   // freed: keep latched until the end
            const LeafNode* right = rg.As<LeafNode>();
            int ln = leaf->Size();
            int rn = right->Size();
            std::copy(right->keys, right->keys + rn, leaf->keys + ln);
            std::copy(right->values, right->values + rn, leaf->values + ln);
            leaf->header.size = ln + rn;
            leaf->header.next_leaf = right->header.next_leaf;   // chain skips the freed page

            RemoveFromInternal(p, index + 1);
            ctx.to_free.push_back(rg.PageId());
            return true;
        }
        // else: right sibling released here, unchanged; merge with the left one.
    }

    // --- MERGE this leaf into the LEFT sibling; this page is freed. ---
    PageGuard& lg = ctx.Keep(std::move(left_guard));
    lg.BeginWrite(ctx.txn);
    LeafNode* left = lg.As<LeafNode>();
    int ln = left->Size();
    int n = leaf->Size();
    std::copy(leaf->keys, leaf->keys + n, left->keys + ln);
    std::copy(leaf->values, leaf->values + n, left->values + ln);
    left->header.size = ln + n;
    left->header.next_leaf = leaf->header.next_leaf;

    RemoveFromInternal(p, index);
    ctx.to_free.push_back(node.PageId());
    return true;
}


bool BPlusTree::FixInternalUnderflow(PageGuard& parent, int index, PageGuard node_in, WriteContext& ctx) {
    parent.BeginWrite(ctx.txn);
    InternalNode* p = parent.As<InternalNode>();

    PageGuard& node_guard = ctx.Keep(std::move(node_in));
    node_guard.BeginWrite(ctx.txn);
    InternalNode* node = node_guard.As<InternalNode>();

    // --- Borrow from the LEFT sibling = rotate right through the parent:
    //     parent separator comes DOWN as our first key, the sibling's last
    //     key goes UP to replace it, and its last child moves to us. ---
    PageGuard left_guard;
    if (index > 0) {
        left_guard = FetchPageWrite(bpm_, p->children[index - 1]);
        if (left_guard.As<InternalNode>()->Size() > InternalMinSize()) {
            PageGuard& lg = ctx.Keep(std::move(left_guard));
            lg.BeginWrite(ctx.txn);
            InternalNode* left = lg.As<InternalNode>();
            int n = node->Size();
            int ln = left->Size();

            std::copy_backward(node->children, node->children + n, node->children + n + 1);
            std::copy_backward(node->keys + 1, node->keys + n, node->keys + n + 1);

            node->children[0] = left->children[ln - 1];
            node->keys[1] = p->keys[index];          // separator comes down
            p->keys[index] = left->keys[ln - 1];     // sibling's last key goes up

            --left->header.size;
            ++node->header.size;
            return false;
        }
    }

    // --- Borrow from the RIGHT sibling = rotate left through the parent. ---
    if (index + 1 < p->Size()) {
        PageGuard right_guard = FetchPageWrite(bpm_, p->children[index + 1]);
        if (right_guard.As<InternalNode>()->Size() > InternalMinSize()) {
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            rg.BeginWrite(ctx.txn);
            InternalNode* right = rg.As<InternalNode>();
            int n = node->Size();
            int rn = right->Size();

            node->children[n] = right->children[0];
            node->keys[n] = p->keys[index + 1];      // separator comes down
            p->keys[index + 1] = right->keys[1];     // sibling's first key goes up

            std::copy(right->children + 1, right->children + rn, right->children);
            std::copy(right->keys + 2, right->keys + rn, right->keys + 1);

            --right->header.size;
            ++node->header.size;
            return false;
        }

        if (index == 0) {
            // --- MERGE the right sibling into this node = PULL DOWN the
            //     separator between them, then all right children follow. ---
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            const InternalNode* right = rg.As<InternalNode>();
            int ln = node->Size();
            int rn = right->Size();

            node->keys[ln] = p->keys[index + 1];       // pulled down
            node->children[ln] = right->children[0];
            for (int j = 1; j < rn; ++j) {
                node->keys[ln + j] = right->keys[j];
                node->children[ln + j] = right->children[j];
            }
            node->header.size = ln + rn;

            RemoveFromInternal(p, index + 1);
            ctx.to_free.push_back(rg.PageId());
            return true;
        }
    }

    // --- MERGE this node into the LEFT sibling (pull down), this page is freed. ---
    PageGuard& lg = ctx.Keep(std::move(left_guard));
    lg.BeginWrite(ctx.txn);
    InternalNode* left = lg.As<InternalNode>();
    int ln = left->Size();
    int n = node->Size();

    left->keys[ln] = p->keys[index];          // pulled down
    left->children[ln] = node->children[0];
    for (int j = 1; j < n; ++j) {
        left->keys[ln + j] = node->keys[j];
        left->children[ln + j] = node->children[j];
    }
    left->header.size = ln + n;

    RemoveFromInternal(p, index);
    ctx.to_free.push_back(node_guard.PageId());
    return true;
}


// ---------------------------------------------------------------
// Range scan
// ---------------------------------------------------------------

BPlusTreeIterator::BPlusTreeIterator(const BPlusTree* tree, BufferPoolManager* bpm, PageGuard leaf,
                                     int index, KeyType resume_from)
    : tree_(tree), bpm_(bpm), guard_(std::move(leaf)), index_(index), resume_from_(resume_from) {
    SkipToValid();
}


void BPlusTreeIterator::Next() {
    KeyType current = Key();
    if (current == std::numeric_limits<KeyType>::max()) {
        guard_.Release();   // nothing can come after the largest possible key
        return;
    }
    resume_from_ = current + 1;   // if we must re-descend, continue after this key
    ++index_;
    SkipToValid();
}


void BPlusTreeIterator::SkipToValid() {
    while (guard_.IsValid() && index_ >= guard_.As<LeafNode>()->Size()) {
        page_id_t next = guard_.As<LeafNode>()->header.next_leaf;

        if (next == kInvalidPageId) {
            guard_.Release();  // past the last key: iterator becomes invalid
            return;
        }

        // Never WAIT for the next leaf while holding this one (writers may
        // latch right-to-left). Try; on failure, let go and re-descend.
        PageGuard next_guard = TryFetchPageRead(bpm_, next);
        if (next_guard.IsValid()) {
            guard_ = std::move(next_guard);   // latch next, then release current
            index_ = 0;
            continue;
        }
        guard_.Release();
        *this = tree_->Begin(resume_from_);
        return;
    }
}


BPlusTreeIterator BPlusTree::Begin(KeyType lo) const {
    PageGuard guard = FetchPageRead(bpm_, header_page_id_);
    page_id_t root = guard.As<TreeHeaderPage>()->root_page_id;

    if (root == kInvalidPageId) {
        return BPlusTreeIterator();
    }

    guard = FetchPageRead(bpm_, root);
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        guard = FetchPageRead(bpm_, guard.As<InternalNode>()->ChildFor(lo));
    }

    // lo may be bigger than every key in this leaf; SkipToValid then moves
    // on to the next leaf.
    int index = guard.As<LeafNode>()->LowerBound(lo);
    return BPlusTreeIterator(this, bpm_, std::move(guard), index, lo);
}


BPlusTreeIterator BPlusTree::Begin() const {
    return Begin(std::numeric_limits<KeyType>::min());
}


int BPlusTree::Height() const {
    PageGuard guard = FetchPageRead(bpm_, header_page_id_);
    page_id_t root = guard.As<TreeHeaderPage>()->root_page_id;

    if (root == kInvalidPageId) {
        return 0;
    }

    int height = 1;
    guard = FetchPageRead(bpm_, root);

    // Every leaf is at the same depth, so following child 0 is enough.
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        guard = FetchPageRead(bpm_, guard.As<InternalNode>()->children[0]);
        ++height;
    }

    return height;
}


TreeStats BPlusTree::Stats() const {
    TreeStats stats;
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return stats;
    }

    // Level-by-level walk (BFS) from the root, one page latched at a time.
    std::vector<page_id_t> level{root};

    while (!level.empty()) {
        ++stats.height;
        std::vector<page_id_t> next_level;

        for (page_id_t pid : level) {
            PageGuard guard = FetchPageRead(bpm_, pid);

            if (GetNodeType(guard.Data()) == NodeType::kInternal) {
                const InternalNode* node = guard.As<InternalNode>();
                ++stats.internal_pages;
                next_level.insert(next_level.end(), node->children,
                                  node->children + node->Size());
            } else {
                ++stats.leaf_pages;
                stats.num_keys += guard.As<LeafNode>()->Size();
            }
        }

        level = std::move(next_level);
    }

    stats.avg_leaf_fill = static_cast<double>(stats.num_keys) /
                          (static_cast<double>(stats.leaf_pages) * leaf_max_size_);
    return stats;
}

// ---------------------------------------------------------------
// Integrity check (non-test version of tests/tree_test_util.h's checker)
// ---------------------------------------------------------------

namespace {

struct IntegrityWalk {
    IntegrityWalk(BufferPoolManager* b, int lmax, int imax) : bpm(b), leaf_max(lmax), internal_max(imax) {}

    BufferPoolManager* bpm;
    int leaf_max;
    int internal_max;
    int leaf_depth = -1;
    std::vector<page_id_t> leaves;   // in left-to-right tree order
    std::string error;

    // Every key under `pid` must be in [low, high). has_low / has_high are
    // false for the outermost edges (no bound on that side).
    void Walk(page_id_t pid, bool has_low, KeyType low, bool has_high, KeyType high,
              int depth, bool is_root) {
        if (!error.empty()) return;

        std::ostringstream where;
        where << "page " << pid << ": ";

        PageGuard guard = FetchPageRead(bpm, pid);
        NodeType type = GetNodeType(guard.Data());

        auto in_range = [&](KeyType k) {
            return (!has_low || k >= low) && (!has_high || k < high);
        };

        if (type == NodeType::kLeaf) {
            const LeafNode* leaf = guard.As<LeafNode>();
            int n = leaf->Size();
            if (leaf_depth == -1) leaf_depth = depth;
            if (depth != leaf_depth) { error = where.str() + "leaf at a different depth"; return; }
            if (n < 1 || n > leaf_max) { error = where.str() + "leaf size out of range"; return; }
            if (!is_root && n < (leaf_max + 1) / 2) { error = where.str() + "leaf underfull"; return; }
            for (int i = 0; i < n; ++i) {
                if (!in_range(leaf->keys[i])) { error = where.str() + "key outside parent range"; return; }
                if (i > 0 && leaf->keys[i - 1] >= leaf->keys[i]) { error = where.str() + "keys not sorted"; return; }
            }
            leaves.push_back(pid);
            return;
        }

        if (type != NodeType::kInternal) { error = where.str() + "not a tree node"; return; }

        const InternalNode* node = guard.As<InternalNode>();
        int n = node->Size();
        if (n < 2 || n > internal_max) { error = where.str() + "internal size out of range"; return; }
        if (!is_root && n < (internal_max + 1) / 2) { error = where.str() + "internal underfull"; return; }
        for (int i = 1; i < n; ++i) {
            if (!in_range(node->keys[i])) { error = where.str() + "separator outside parent range"; return; }
            if (i > 1 && node->keys[i - 1] >= node->keys[i]) { error = where.str() + "separators not sorted"; return; }
        }

        // Copy what we need and unpin before recursing (small pools).
        std::vector<page_id_t> children(node->children, node->children + n);
        std::vector<KeyType> keys(node->keys, node->keys + n);
        guard.Release();

        for (int i = 0; i < n && error.empty(); ++i) {
            bool child_has_low = (i == 0) ? has_low : true;
            KeyType child_low = (i == 0) ? low : keys[i];
            bool child_has_high = (i == n - 1) ? has_high : true;
            KeyType child_high = (i == n - 1) ? high : keys[i + 1];
            Walk(children[i], child_has_low, child_low, child_has_high, child_high, depth + 1, false);
        }
    }
};

}  // namespace


std::string BPlusTree::CheckIntegrity() const {
    page_id_t root = RootPageId();
    if (root == kInvalidPageId) {
        return "";
    }

    IntegrityWalk walk(bpm_, leaf_max_size_, internal_max_size_);
    walk.Walk(root, false, 0, false, 0, 1, true);
    if (!walk.error.empty()) {
        return walk.error;
    }

    // Following next_leaf must visit the same leaves in the same order.
    page_id_t pid = walk.leaves.front();
    for (std::size_t i = 0; i < walk.leaves.size(); ++i) {
        if (pid != walk.leaves[i]) {
            return "leaf chain broken at position " + std::to_string(i);
        }
        PageGuard guard = FetchPageRead(bpm_, pid);
        pid = guard.As<LeafNode>()->header.next_leaf;
    }
    if (pid != kInvalidPageId) {
        return "last leaf does not end the chain";
    }
    return "";
}

}  // namespace minidb
