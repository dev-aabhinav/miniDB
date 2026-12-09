#include "minidb/b_plus_tree.h"

#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "minidb/page_guard.h"

namespace minidb {

BPlusTree::BPlusTree(BufferPoolManager* bpm, page_id_t header_page_id,
                     int leaf_max_size, int internal_max_size, Transaction* txn, int key_size)
    : bpm_(bpm),
      header_page_id_(header_page_id),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size),
      key_size_(key_size) {

    if (header_page_id_ == kInvalidPageId) {
        if (key_size_ < 1 || key_size_ > kMaxKeySize) {
            throw std::invalid_argument("invalid B+ tree key size");
        }
        // 0 = as many as fit in a page.
        if (leaf_max_size_ == 0) leaf_max_size_ = LeafCapacity(key_size_);
        if (internal_max_size_ == 0) internal_max_size_ = InternalCapacity(key_size_);

        // A split needs room for at least 2 keys / 3 children, and a node
        // can never hold more than physically fits in its page.
        if (leaf_max_size_ < 2 || leaf_max_size_ > LeafCapacity(key_size_) ||
            internal_max_size_ < 3 || internal_max_size_ > InternalCapacity(key_size_)) {
            throw std::invalid_argument("invalid B+ tree node size limits");
        }

        // New tree: a header page that says "no root yet".
        PageGuard header = NewPageWrite(bpm_, &header_page_id_);
        header.BeginWrite(txn);
        TreeHeaderPage* h = header.As<TreeHeaderPage>();

        h->root_page_id = kInvalidPageId;
        h->leaf_max_size = leaf_max_size_;
        h->internal_max_size = internal_max_size_;
        h->key_size = key_size_;
    } else {
        // Existing tree: use the limits and key size it was created with.
        PageGuard header = FetchPageRead(bpm_, header_page_id_);
        leaf_max_size_ = header.As<TreeHeaderPage>()->leaf_max_size;
        internal_max_size_ = header.As<TreeHeaderPage>()->internal_max_size;
        key_size_ = header.As<TreeHeaderPage>()->key_size;
    }
}


void BPlusTree::CheckKeySize(std::string_view key) const {
    // A key of the wrong size would make memcmp read past it (too short) or
    // silently ignore its tail (too long).
    if (key.size() != static_cast<std::size_t>(key_size_)) {
        throw std::invalid_argument("B+ tree key has " + std::to_string(key.size()) + " bytes, tree uses " +
                                    std::to_string(key_size_));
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

std::optional<ValueType> BPlusTree::Find(std::string_view key_bytes) const {
    CheckKeySize(key_bytes);
    const char* key = key_bytes.data();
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

void BPlusTree::LogOperationEnd(Transaction* txn, OpKind op, const char* key, ValueType value,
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
        record.op_page = header_page_id_;
        record.key.assign(key, static_cast<std::size_t>(key_size_));
        record.value = value;
        record.undo_next = undo_next;
    }
    log->Append(record, txn);
}


template <typename Optimistic, typename Pessimistic>
bool BPlusTree::RunWrite(Transaction* txn, OpKind op, const char* key, ValueType* value,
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


PageGuard BPlusTree::DescendToLeafForWrite(const char* key, bool* leaf_is_root) {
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

bool BPlusTree::Insert(std::string_view key_bytes, ValueType value, Transaction* txn) {
    CheckKeySize(key_bytes);
    const char* key = key_bytes.data();
    return RunWrite(
        txn, OpKind::kInsert, key, &value,
        [&](WriteContext& ctx) { return InsertOptimistic(key, value, ctx); },
        [&](WriteContext& ctx) { return InsertPessimistic(key, value, ctx); });
}


BPlusTree::Attempt BPlusTree::InsertOptimistic(const char* key, ValueType value, WriteContext& ctx) {
    bool leaf_is_root = false;
    PageGuard leaf_guard = DescendToLeafForWrite(key, &leaf_is_root);
    if (!leaf_guard.IsValid()) {
        return Attempt::kRetry;   // empty tree: creating the root needs the header's write latch
    }

    const LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);
    if (pos < n && CompareKeys(leaf->KeyAt(pos), key, key_size_) == 0) {
        return Attempt::kNotFound;   // duplicate: nothing to do
    }
    if (n >= leaf_max_size_) {
        return Attempt::kRetry;      // would split: needs the parent's write latch
    }

    PageGuard& g = ctx.Keep(std::move(leaf_guard));
    g.BeginWrite(ctx.txn);
    g.As<LeafNode>()->InsertAt(pos, key, value);
    return Attempt::kDone;
}


bool BPlusTree::InsertPessimistic(const char* key, ValueType value, WriteContext& ctx) {
    ctx.header = FetchPageWrite(bpm_, header_page_id_);
    page_id_t root = ctx.header.As<TreeHeaderPage>()->root_page_id;

    // Empty tree: the first key gets a leaf, which is also the root.
    if (root == kInvalidPageId) {
        page_id_t leaf_pid;
        PageGuard& g = ctx.Keep(NewPageWrite(bpm_, &leaf_pid));
        g.BeginWrite(ctx.txn);
        LeafNode* leaf = g.As<LeafNode>();
        leaf->Init(key_size_);
        leaf->InsertAt(0, key, value);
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
    if (pos < n && CompareKeys(leaf->KeyAt(pos), key, key_size_) == 0) {
        return false;
    }

    leaf_guard.BeginWrite(ctx.txn);

    // 3) Room in the leaf (possible: another thread may have removed a key
    //    since the optimistic attempt).
    if (n < leaf_max_size_) {
        leaf->InsertAt(pos, key, value);
        return true;
    }

    // 4) Leaf full: SPLIT. Get the new page FIRST: if the pool is full this
    //    throws before anything changed.
    page_id_t right_pid;
    PageGuard& right_guard = ctx.Keep(NewPageWrite(bpm_, &right_pid));
    right_guard.BeginWrite(ctx.txn);

    // All n + 1 entries in sorted order, including the new one.
    std::vector<std::string> tmp_keys;
    std::vector<ValueType> tmp_values;
    for (int i = 0; i < n; ++i) {
        tmp_keys.push_back(leaf->KeyString(i));
        tmp_values.push_back(leaf->ValueAt(i));
    }
    tmp_keys.insert(tmp_keys.begin() + pos, std::string(key, static_cast<std::size_t>(key_size_)));
    tmp_values.insert(tmp_values.begin() + pos, value);

    int total = n + 1;
    int left_count = (total + 1) / 2;   // left gets the bigger half

    LeafNode* right = right_guard.As<LeafNode>();
    right->Init(key_size_);
    for (int i = left_count; i < total; ++i) {
        right->InsertAt(i - left_count, tmp_keys[i].data(), tmp_values[i]);
    }

    leaf->header.size = 0;
    for (int i = 0; i < left_count; ++i) {
        leaf->InsertAt(i, tmp_keys[i].data(), tmp_values[i]);
    }

    // Keep the leaf chain intact: left -> right -> (old right neighbour).
    right->header.next_leaf = leaf->header.next_leaf;
    leaf->header.next_leaf = right_pid;

    // COPY UP: the right leaf's first key goes to the parent as a separator,
    // and it also stays in the leaf (leaves must hold every key).
    std::string separator = right->KeyString(0);
    page_id_t left_pid = leaf_guard.PageId();
    Publish(EventType::kSplit, left_pid, right_pid, "leaf");

    // The leaf is done; ctx.path must now hold only its ancestors.
    ctx.kept.push_back(std::move(ctx.path.back()));
    ctx.path.pop_back();

    InsertIntoParent(ctx, left_pid, separator, right_pid);
    return true;
}


void BPlusTree::InsertIntoParent(WriteContext& ctx, page_id_t left, const std::string& separator, page_id_t right) {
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
        root->Init(key_size_);
        root->SetChildAt(0, left);
        root->header.size = 1;
        root->InsertAt(1, separator.data(), right);

        SetRootPageId(ctx.header, root_pid, ctx.txn);
        Publish(EventType::kNewRoot, root_pid);
        return;
    }

    PageGuard& guard = ctx.path.back();
    guard.BeginWrite(ctx.txn);
    InternalNode* node = guard.As<InternalNode>();
    int n = node->Size();

    // `left` is the child whose range contained `separator`, so the new
    // child goes right after it.
    int pos = node->ChildIndex(separator.data()) + 1;

    // Room in the parent: shift children[pos..] and keys[pos..] right.
    if (n < internal_max_size_) {
        node->InsertAt(pos, separator.data(), right);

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
    std::vector<page_id_t> tmp_children;
    std::vector<std::string> tmp_keys;
    for (int i = 0; i < n; ++i) {
        tmp_children.push_back(node->ChildAt(i));
        tmp_keys.push_back(node->KeyString(i));   // tmp_keys[0] is the unused keys[0]
    }
    tmp_children.insert(tmp_children.begin() + pos, right);
    tmp_keys.insert(tmp_keys.begin() + pos, separator);

    int total = n + 1;
    int left_count = (total + 1) / 2;

    // PUSH UP: the key between the two halves moves to the parent and is
    // NOT kept in either half (it is only a signpost).
    std::string push_up = tmp_keys[left_count];

    // Each half is rebuilt: child 0 alone (its keys[0] is never read), then
    // (separator, child) pairs.
    InternalNode* sibling = new_guard.As<InternalNode>();
    sibling->Init(key_size_);
    sibling->SetChildAt(0, tmp_children[left_count]);
    sibling->header.size = 1;
    for (int j = 1; j < total - left_count; ++j) {
        sibling->InsertAt(j, tmp_keys[left_count + j].data(), tmp_children[left_count + j]);
    }

    node->header.size = 1;   // children[0] stays where it is
    for (int j = 1; j < left_count; ++j) {
        node->InsertAt(j, tmp_keys[j].data(), tmp_children[j]);
    }

    page_id_t parent_pid = guard.PageId();
    Publish(EventType::kSplit, parent_pid, new_pid, "internal");
    ctx.kept.push_back(std::move(ctx.path.back()));
    ctx.path.pop_back();

    // The split may ripple further up.
    InsertIntoParent(ctx, parent_pid, push_up, new_pid);
}


// ---------------------------------------------------------------
// Remove
// ---------------------------------------------------------------

bool BPlusTree::Remove(std::string_view key_bytes, Transaction* txn, ValueType* removed_out) {
    CheckKeySize(key_bytes);
    const char* key = key_bytes.data();
    ValueType removed_value = 0;
    // The removed value is logged in the OP_END so that rollback can put the
    // exact pair back.
    bool removed = RunWrite(
        txn, OpKind::kRemove, key, &removed_value,
        [&](WriteContext& ctx) { return RemoveOptimistic(key, ctx, &removed_value); },
        [&](WriteContext& ctx) { return RemovePessimistic(key, ctx, &removed_value); });
    if (removed && removed_out != nullptr) {
        *removed_out = removed_value;
    }
    return removed;
}


BPlusTree::Attempt BPlusTree::RemoveOptimistic(const char* key, WriteContext& ctx, ValueType* removed_value) {
    bool leaf_is_root = false;
    PageGuard leaf_guard = DescendToLeafForWrite(key, &leaf_is_root);
    if (!leaf_guard.IsValid()) {
        return Attempt::kNotFound;   // empty tree
    }

    const LeafNode* leaf = leaf_guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);
    if (pos >= n || CompareKeys(leaf->KeyAt(pos), key, key_size_) != 0) {
        return Attempt::kNotFound;
    }
    if (!SafeForRemove(leaf_guard, leaf_is_root)) {
        return Attempt::kRetry;   // would underflow (or empty the root)
    }

    PageGuard& g = ctx.Keep(std::move(leaf_guard));
    g.BeginWrite(ctx.txn);
    LeafNode* w = g.As<LeafNode>();
    *removed_value = w->ValueAt(pos);
    w->RemoveAt(pos);
    return Attempt::kDone;
}


bool BPlusTree::RemovePessimistic(const char* key, WriteContext& ctx, ValueType* removed_value) {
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
        PageGuard c = FetchPageWrite(bpm_, node->ChildAt(idx));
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
    if (pos >= n || CompareKeys(leaf->KeyAt(pos), key, key_size_) != 0) {
        return false;  // not in the tree
    }

    *removed_value = leaf->ValueAt(pos);
    leaf_guard.BeginWrite(ctx.txn);
    leaf->RemoveAt(pos);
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
                SetRootPageId(ctx.header, node_guard.As<InternalNode>()->ChildAt(0), ctx.txn);
                Publish(EventType::kRootCollapse, node_guard.As<InternalNode>()->ChildAt(0));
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
        left_guard = FetchPageWrite(bpm_, p->ChildAt(index - 1));
        if (left_guard.As<LeafNode>()->Size() > LeafMinSize()) {
            PageGuard& lg = ctx.Keep(std::move(left_guard));
            lg.BeginWrite(ctx.txn);
            LeafNode* left = lg.As<LeafNode>();
            int ln = left->Size();

            leaf->InsertAt(0, left->KeyAt(ln - 1), left->ValueAt(ln - 1));
            left->RemoveAt(ln - 1);

            // Separator must equal the first key of the right-hand leaf.
            p->SetKeyAt(index, leaf->KeyAt(0));
            return false;
        }
    }

    // --- Borrow from the RIGHT sibling: take its first entry. ---
    if (index + 1 < p->Size()) {
        PageGuard right_guard = FetchPageWrite(bpm_, p->ChildAt(index + 1));
        if (right_guard.As<LeafNode>()->Size() > LeafMinSize()) {
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            rg.BeginWrite(ctx.txn);
            LeafNode* right = rg.As<LeafNode>();

            leaf->InsertAt(leaf->Size(), right->KeyAt(0), right->ValueAt(0));
            right->RemoveAt(0);

            // The right leaf's first key changed: update its separator.
            p->SetKeyAt(index + 1, right->KeyAt(0));
            return false;
        }

        if (index == 0) {
            // --- MERGE the right sibling into this leaf (we have no left one). ---
            PageGuard& rg = ctx.Keep(std::move(right_guard));   // freed: keep latched until the end
            const LeafNode* right = rg.As<LeafNode>();
            for (int i = 0; i < right->Size(); ++i) {
                leaf->InsertAt(leaf->Size(), right->KeyAt(i), right->ValueAt(i));
            }
            leaf->header.next_leaf = right->header.next_leaf;   // chain skips the freed page

            p->RemoveAt(index + 1);
            ctx.to_free.push_back(rg.PageId());
            Publish(EventType::kMerge, node.PageId(), rg.PageId(), "leaf");
            return true;
        }
        // else: right sibling released here, unchanged; merge with the left one.
    }

    // --- MERGE this leaf into the LEFT sibling; this page is freed. ---
    PageGuard& lg = ctx.Keep(std::move(left_guard));
    lg.BeginWrite(ctx.txn);
    LeafNode* left = lg.As<LeafNode>();
    for (int i = 0; i < leaf->Size(); ++i) {
        left->InsertAt(left->Size(), leaf->KeyAt(i), leaf->ValueAt(i));
    }
    left->header.next_leaf = leaf->header.next_leaf;

    p->RemoveAt(index);
    ctx.to_free.push_back(node.PageId());
    Publish(EventType::kMerge, lg.PageId(), node.PageId(), "leaf");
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
        left_guard = FetchPageWrite(bpm_, p->ChildAt(index - 1));
        if (left_guard.As<InternalNode>()->Size() > InternalMinSize()) {
            PageGuard& lg = ctx.Keep(std::move(left_guard));
            lg.BeginWrite(ctx.txn);
            InternalNode* left = lg.As<InternalNode>();
            int ln = left->Size();

            // Insert at position 0 shifts everything (keys[0] included, which
            // is unused) one to the right; then slot 1 gets the separator.
            node->InsertAt(0, p->KeyAt(index), left->ChildAt(ln - 1));
            node->SetKeyAt(1, p->KeyAt(index));      // separator comes down
            p->SetKeyAt(index, left->KeyAt(ln - 1)); // sibling's last key goes up

            left->RemoveAt(ln - 1);
            return false;
        }
    }

    // --- Borrow from the RIGHT sibling = rotate left through the parent. ---
    if (index + 1 < p->Size()) {
        PageGuard right_guard = FetchPageWrite(bpm_, p->ChildAt(index + 1));
        if (right_guard.As<InternalNode>()->Size() > InternalMinSize()) {
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            rg.BeginWrite(ctx.txn);
            InternalNode* right = rg.As<InternalNode>();

            node->InsertAt(node->Size(), p->KeyAt(index + 1), right->ChildAt(0));   // separator comes down
            p->SetKeyAt(index + 1, right->KeyAt(1));                               // sibling's first key goes up

            // Drop the sibling's child 0; its old child 1 becomes child 0
            // (whose key slot is unused from now on).
            right->RemoveAt(0);
            return false;
        }

        if (index == 0) {
            // --- MERGE the right sibling into this node = PULL DOWN the
            //     separator between them, then all right children follow. ---
            PageGuard& rg = ctx.Keep(std::move(right_guard));
            const InternalNode* right = rg.As<InternalNode>();

            node->InsertAt(node->Size(), p->KeyAt(index + 1), right->ChildAt(0));   // pulled down
            for (int j = 1; j < right->Size(); ++j) {
                node->InsertAt(node->Size(), right->KeyAt(j), right->ChildAt(j));
            }

            p->RemoveAt(index + 1);
            ctx.to_free.push_back(rg.PageId());
            Publish(EventType::kMerge, node_guard.PageId(), rg.PageId(), "internal");
            return true;
        }
    }

    // --- MERGE this node into the LEFT sibling (pull down), this page is freed. ---
    PageGuard& lg = ctx.Keep(std::move(left_guard));
    lg.BeginWrite(ctx.txn);
    InternalNode* left = lg.As<InternalNode>();

    left->InsertAt(left->Size(), p->KeyAt(index), node->ChildAt(0));   // pulled down
    for (int j = 1; j < node->Size(); ++j) {
        left->InsertAt(left->Size(), node->KeyAt(j), node->ChildAt(j));
    }

    p->RemoveAt(index);
    ctx.to_free.push_back(node_guard.PageId());
    Publish(EventType::kMerge, lg.PageId(), node_guard.PageId(), "internal");
    return true;
}


// ---------------------------------------------------------------
// Range scan
// ---------------------------------------------------------------

BPlusTreeIterator::BPlusTreeIterator(const BPlusTree* tree, BufferPoolManager* bpm, PageGuard leaf,
                                     int index, std::string resume_from)
    : tree_(tree), bpm_(bpm), guard_(std::move(leaf)), index_(index), resume_from_(std::move(resume_from)) {
    SkipToValid();
}


void BPlusTreeIterator::Next() {
    // If we must re-descend, continue at the smallest key after this one:
    // the key plus one, as a big-endian number of key_size bytes. Add 1 to
    // the last byte; a 0xFF byte wraps to 0x00 and carries to the left.
    std::string next(KeyBytes());
    int i = static_cast<int>(next.size()) - 1;
    while (i >= 0 && static_cast<unsigned char>(next[static_cast<std::size_t>(i)]) == 0xFF) {
        next[static_cast<std::size_t>(i)] = '\0';
        --i;
    }
    if (i < 0) {
        guard_.Release();   // all 0xFF: nothing can come after the largest possible key
        return;
    }
    next[static_cast<std::size_t>(i)] = static_cast<char>(static_cast<unsigned char>(next[static_cast<std::size_t>(i)]) + 1);
    resume_from_ = std::move(next);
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
        // Re-descend IN THIS LOOP (not through Begin(), whose iterator would
        // call SkipToValid again: under heavy contention that recursed once
        // per failed try, without bound). Holding nothing while descending.
        guard_.Release();
        guard_ = tree_->FindLeaf(resume_from_.data(), &index_);
    }
}


PageGuard BPlusTree::FindLeaf(const char* lo, int* index) const {
    PageGuard guard = FetchPageRead(bpm_, header_page_id_);
    page_id_t root = guard.As<TreeHeaderPage>()->root_page_id;

    if (root == kInvalidPageId) {
        return PageGuard();
    }

    guard = FetchPageRead(bpm_, root);
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        guard = FetchPageRead(bpm_, guard.As<InternalNode>()->ChildFor(lo));
    }

    // lo may be bigger than every key in this leaf; the iterator's
    // SkipToValid then moves on to the next leaf.
    *index = guard.As<LeafNode>()->LowerBound(lo);
    return guard;
}


BPlusTree::SearchPathResult BPlusTree::SearchPath(std::string_view key) const {
    CheckKeySize(key);
    SearchPathResult out;
    PageGuard guard = FetchPageRead(bpm_, header_page_id_);
    page_id_t pid = guard.As<TreeHeaderPage>()->root_page_id;
    if (pid == kInvalidPageId) return out;
    // Same descent as FindLeaf, remembering each page. Assigning the child's
    // guard releases the parent's latch only after the child is latched.
    guard = FetchPageRead(bpm_, pid);
    out.pages.push_back(pid);
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        pid = guard.As<InternalNode>()->ChildFor(key.data());
        guard = FetchPageRead(bpm_, pid);
        out.pages.push_back(pid);
    }
    out.leaf_index = guard.As<LeafNode>()->LowerBound(key.data());
    return out;
}


BPlusTreeIterator BPlusTree::Begin(std::string_view lo_bytes) const {
    CheckKeySize(lo_bytes);
    int index = 0;
    PageGuard leaf = FindLeaf(lo_bytes.data(), &index);
    if (!leaf.IsValid()) {
        return BPlusTreeIterator();
    }
    return BPlusTreeIterator(this, bpm_, std::move(leaf), index, std::string(lo_bytes));
}


BPlusTreeIterator BPlusTree::Begin() const {
    return Begin(std::string(static_cast<std::size_t>(key_size_), '\0'));   // the smallest possible key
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
        guard = FetchPageRead(bpm_, guard.As<InternalNode>()->ChildAt(0));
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
                for (int i = 0; i < node->Size(); ++i) {
                    next_level.push_back(node->ChildAt(i));
                }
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
    // Keys are compared as std::string: its compare() orders bytes as
    // unsigned char, exactly like memcmp.
    void Walk(page_id_t pid, bool has_low, const std::string& low, bool has_high, const std::string& high,
              int depth, bool is_root) {
        if (!error.empty()) return;

        std::ostringstream where;
        where << "page " << pid << ": ";

        PageGuard guard = FetchPageRead(bpm, pid);
        NodeType type = GetNodeType(guard.Data());

        auto in_range = [&](const std::string& k) {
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
                if (!in_range(leaf->KeyString(i))) { error = where.str() + "key outside parent range"; return; }
                if (i > 0 && leaf->KeyString(i - 1) >= leaf->KeyString(i)) { error = where.str() + "keys not sorted"; return; }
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
            if (!in_range(node->KeyString(i))) { error = where.str() + "separator outside parent range"; return; }
            if (i > 1 && node->KeyString(i - 1) >= node->KeyString(i)) { error = where.str() + "separators not sorted"; return; }
        }

        // Copy what we need and unpin before recursing (small pools).
        std::vector<page_id_t> children;
        std::vector<std::string> keys;
        for (int i = 0; i < n; ++i) {
            children.push_back(node->ChildAt(i));
            keys.push_back(node->KeyString(i));
        }
        guard.Release();

        for (int i = 0; i < n && error.empty(); ++i) {
            bool child_has_low = (i == 0) ? has_low : true;
            const std::string& child_low = (i == 0) ? low : keys[i];
            bool child_has_high = (i == n - 1) ? has_high : true;
            const std::string& child_high = (i == n - 1) ? high : keys[i + 1];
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
    walk.Walk(root, false, "", false, "", 1, true);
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
