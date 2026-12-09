#include "minidb/b_plus_tree.h"

#include "minidb/page_guard.h"

#include <algorithm>
#include <sstream>
#include <limits>
#include <utility>
#include <stdexcept>
#include <vector>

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
        PageGuard header = NewPageGuard(bpm_, &header_page_id_);
        header.BeginWrite(txn);
        TreeHeaderPage* h = header.As<TreeHeaderPage>();

        h->root_page_id = kInvalidPageId;
        h->leaf_max_size = leaf_max_size_;
        h->internal_max_size = internal_max_size_;
    } else {
        // Existing tree: use the limits it was created with.
        PageGuard header = FetchPageGuard(bpm_, header_page_id_);
        leaf_max_size_ = header.As<TreeHeaderPage>()->leaf_max_size;
        internal_max_size_ = header.As<TreeHeaderPage>()->internal_max_size;
    }
}


page_id_t BPlusTree::RootPageId() const {
    PageGuard header = FetchPageGuard(bpm_, header_page_id_);
    return header.As<TreeHeaderPage>()->root_page_id;
}


void BPlusTree::SetRootPageId(page_id_t root, Transaction* txn) {
    PageGuard header = FetchPageGuard(bpm_, header_page_id_);
    header.BeginWrite(txn);
    header.As<TreeHeaderPage>()->root_page_id = root;
}


bool BPlusTree::IsEmpty() const {
    return RootPageId() == kInvalidPageId;
}


std::optional<ValueType> BPlusTree::Find(KeyType key) const {
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return std::nullopt;
    }

    PageGuard guard = FetchPageGuard(bpm_, root);

    // Walk down: at each internal node, binary-search for the child.
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        page_id_t child = guard.As<InternalNode>()->ChildFor(key);

        // The right side runs first: the child is pinned, THEN the
        // move-assignment unpins the parent. So 2 pages are pinned for a
        // moment (the same order latch crabbing needs later).
        guard = FetchPageGuard(bpm_, child);
    }

    return guard.As<LeafNode>()->Lookup(key);
}


// ---------------------------------------------------------------
// Insert
// ---------------------------------------------------------------

void BPlusTree::LogOperationEnd(Transaction* txn, OpKind op, KeyType key, ValueType value,
                                lsn_t undo_next) {
    LogManager* log = bpm_->GetLogManager();
    if (log == nullptr || txn == nullptr || txn->compensating) {
        return;
    }
    LogRecord record;
    record.type = LogRecordType::kOpEnd;
    record.op = op;
    record.tree_header_page = header_page_id_;
    record.key = key;
    record.value = value;
    record.undo_next = undo_next;
    log->Append(record, txn);
}


bool BPlusTree::Insert(KeyType key, ValueType value, Transaction* txn) {
    // Remember where this transaction's log was BEFORE the operation: the
    // OP_END record points there, so rollback can skip all of this
    // operation's page records and undo it in one logical step.
    lsn_t before = (txn != nullptr) ? txn->prev_lsn.load() : kInvalidLsn;

    if (!InsertImpl(key, value, txn)) {
        return false;   // duplicate key: nothing changed, nothing to undo
    }
    LogOperationEnd(txn, OpKind::kInsert, key, value, before);
    return true;
}


bool BPlusTree::InsertImpl(KeyType key, ValueType value, Transaction* txn) {
    page_id_t root = RootPageId();

    // Empty tree: the first key gets a leaf, which is also the root.
    if (root == kInvalidPageId) {
        page_id_t leaf_pid;
        PageGuard guard = NewPageGuard(bpm_, &leaf_pid);
        guard.BeginWrite(txn);

        LeafNode* leaf = guard.As<LeafNode>();
        leaf->Init();
        leaf->keys[0] = key;
        leaf->values[0] = value;
        leaf->header.size = 1;

        guard.Release();
        SetRootPageId(leaf_pid, txn);
        return true;
    }

    // 1) Walk down to the leaf, remembering every internal node on the way.
    //    path.back() is always the parent of the node we are looking at.
    std::vector<page_id_t> path;
    PageGuard guard = FetchPageGuard(bpm_, root);

    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        path.push_back(guard.PageId());
        guard = FetchPageGuard(bpm_, guard.As<InternalNode>()->ChildFor(key));
    }

    LeafNode* leaf = guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);

    // 2) Unique keys: refuse duplicates.
    if (pos < n && leaf->keys[pos] == key) {
        return false;
    }

    // From here on the leaf WILL change: declare it before touching a byte.
    guard.BeginWrite(txn);

    // 3) Room in the leaf: shift the tail right by one, drop the key in.
    if (n < leaf_max_size_) {
        std::copy_backward(leaf->keys + pos, leaf->keys + n, leaf->keys + n + 1);
        std::copy_backward(leaf->values + pos, leaf->values + n, leaf->values + n + 1);

        leaf->keys[pos] = key;
        leaf->values[pos] = value;
        ++leaf->header.size;
        return true;
    }

    // 4) Leaf full: SPLIT.
    //    Get the new page FIRST: if the pool is full this throws before we
    //    have changed anything, so the tree stays valid.
    page_id_t right_pid;
    PageGuard right_guard = NewPageGuard(bpm_, &right_pid);
    right_guard.BeginWrite(txn);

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
    page_id_t left_pid = guard.PageId();

    guard.Release();         // logs the left leaf's change
    right_guard.Release();   // logs the new right leaf

    InsertIntoParent(path, left_pid, separator, right_pid, txn);
    return true;
}


// ---------------------------------------------------------------
// Remove
// ---------------------------------------------------------------

void BPlusTree::FreePage(page_id_t page_id) {
    if (!bpm_->DeletePage(page_id)) {
        throw std::logic_error("B+ tree tried to free a pinned page");
    }
}


bool BPlusTree::Remove(KeyType key, Transaction* txn) {
    lsn_t before = (txn != nullptr) ? txn->prev_lsn.load() : kInvalidLsn;
    ValueType removed_value = 0;

    if (!RemoveImpl(key, txn, &removed_value)) {
        return false;
    }
    // The value is logged so that rollback can put the exact pair back.
    LogOperationEnd(txn, OpKind::kRemove, key, removed_value, before);
    return true;
}


bool BPlusTree::RemoveImpl(KeyType key, Transaction* txn, ValueType* removed_value) {
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return false;
    }

    // 1) Walk down, remembering each internal node AND which child we took
    //    (the child index is how we find siblings later).
    std::vector<PathEntry> path;
    PageGuard guard = FetchPageGuard(bpm_, root);

    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        const InternalNode* node = guard.As<InternalNode>();
        int idx = node->ChildIndex(key);

        path.push_back({guard.PageId(), idx});
        guard = FetchPageGuard(bpm_, node->children[idx]);
    }

    // 2) Delete from the leaf: shift the tail left by one.
    LeafNode* leaf = guard.As<LeafNode>();
    int n = leaf->Size();
    int pos = leaf->LowerBound(key);

    if (pos >= n || leaf->keys[pos] != key) {
        return false;  // not in the tree
    }

    *removed_value = leaf->values[pos];
    guard.BeginWrite(txn);

    std::copy(leaf->keys + pos + 1, leaf->keys + n, leaf->keys + pos);
    std::copy(leaf->values + pos + 1, leaf->values + n, leaf->values + pos);
    --leaf->header.size;

    int leaf_size = leaf->Size();
    page_id_t leaf_pid = guard.PageId();
    guard.Release();

    // 3) Leaf is the root: it may shrink to anything; at 0 the tree is empty.
    if (path.empty()) {
        if (leaf_size == 0) {
            SetRootPageId(kInvalidPageId, txn);
            FreePage(leaf_pid);
        }
        return true;
    }

    if (leaf_size >= LeafMinSize()) {
        return true;  // still at least half full: done
    }

    // 4) Leaf underflow: borrow or merge using the parent.
    PathEntry entry = path.back();
    path.pop_back();

    {
        PageGuard parent = FetchPageGuard(bpm_, entry.page_id);

        if (!FixLeafUnderflow(parent, entry.child_index, txn)) {
            return true;  // borrowed: nothing changes above the parent
        }
    }

    // 5) A merge removed one child from the parent. Walk up while nodes are
    //    underfull, fixing each one with ITS parent.
    page_id_t node_pid = entry.page_id;

    while (true) {
        PageGuard node_guard = FetchPageGuard(bpm_, node_pid);
        int size = node_guard.As<InternalNode>()->Size();

        if (path.empty()) {
            // node is the root. A root with a single child is useless:
            // that child becomes the root and the tree gets one level shorter.
            if (size == 1) {
                page_id_t only_child = node_guard.As<InternalNode>()->children[0];
                node_guard.Release();

                SetRootPageId(only_child, txn);
                FreePage(node_pid);
            }
            return true;
        }

        if (size >= InternalMinSize()) {
            return true;
        }

        node_guard.Release();

        PathEntry up = path.back();
        path.pop_back();

        PageGuard parent = FetchPageGuard(bpm_, up.page_id);

        if (!FixInternalUnderflow(parent, up.child_index, txn)) {
            return true;
        }

        node_pid = up.page_id;  // parent lost a child: check it next
    }
}


void BPlusTree::RemoveFromInternal(InternalNode* node, int index) {
    int n = node->Size();

    std::copy(node->children + index + 1, node->children + n, node->children + index);
    std::copy(node->keys + index + 1, node->keys + n, node->keys + index);
    --node->header.size;
}


bool BPlusTree::FixLeafUnderflow(PageGuard& parent, int index, Transaction* txn) {
    // Every branch below changes the parent (a separator or a child pointer).
    parent.BeginWrite(txn);
    InternalNode* p = parent.As<InternalNode>();

    page_id_t leaf_pid = p->children[index];
    PageGuard leaf_guard = FetchPageGuard(bpm_, leaf_pid);
    leaf_guard.BeginWrite(txn);
    LeafNode* leaf = leaf_guard.As<LeafNode>();

    // --- Borrow from the LEFT sibling: take its last entry. ---
    if (index > 0) {
        PageGuard left_guard = FetchPageGuard(bpm_, p->children[index - 1]);
        left_guard.BeginWrite(txn);   // logs nothing if we end up not borrowing
        LeafNode* left = left_guard.As<LeafNode>();

        if (left->Size() > LeafMinSize()) {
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
        PageGuard right_guard = FetchPageGuard(bpm_, p->children[index + 1]);
        right_guard.BeginWrite(txn);
        LeafNode* right = right_guard.As<LeafNode>();

        if (right->Size() > LeafMinSize()) {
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
    }

    // --- Nobody can lend: MERGE. Always pour the right node into the left
    //     one, so the left page survives and the right page is freed. ---
    page_id_t left_pid;
    page_id_t right_pid;
    int remove_index;

    if (index > 0) {
        left_pid = p->children[index - 1];   // underfull leaf is the right one
        right_pid = leaf_pid;
        remove_index = index;
    } else {
        left_pid = leaf_pid;                 // underfull leaf is the left one
        right_pid = p->children[index + 1];
        remove_index = index + 1;
    }

    leaf_guard.Release();

    {
        PageGuard left_guard = FetchPageGuard(bpm_, left_pid);
        PageGuard right_guard = FetchPageGuard(bpm_, right_pid);
        left_guard.BeginWrite(txn);   // right is only read, then freed

        LeafNode* left = left_guard.As<LeafNode>();
        LeafNode* right = right_guard.As<LeafNode>();

        int ln = left->Size();
        int rn = right->Size();

        std::copy(right->keys, right->keys + rn, left->keys + ln);
        std::copy(right->values, right->values + rn, left->values + ln);
        left->header.size = ln + rn;

        // Leaf chain skips the page that is about to disappear.
        left->header.next_leaf = right->header.next_leaf;
    }

    RemoveFromInternal(p, remove_index);

    FreePage(right_pid);
    return true;
}


bool BPlusTree::FixInternalUnderflow(PageGuard& parent, int index, Transaction* txn) {
    parent.BeginWrite(txn);
    InternalNode* p = parent.As<InternalNode>();

    page_id_t node_pid = p->children[index];
    PageGuard node_guard = FetchPageGuard(bpm_, node_pid);
    node_guard.BeginWrite(txn);
    InternalNode* node = node_guard.As<InternalNode>();

    // --- Borrow from the LEFT sibling = rotate right through the parent:
    //     parent separator comes DOWN as our first key, the sibling's last
    //     key goes UP to replace it, and its last child moves to us. ---
    if (index > 0) {
        PageGuard left_guard = FetchPageGuard(bpm_, p->children[index - 1]);
        left_guard.BeginWrite(txn);
        InternalNode* left = left_guard.As<InternalNode>();

        if (left->Size() > InternalMinSize()) {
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
        PageGuard right_guard = FetchPageGuard(bpm_, p->children[index + 1]);
        right_guard.BeginWrite(txn);
        InternalNode* right = right_guard.As<InternalNode>();

        if (right->Size() > InternalMinSize()) {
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
    }

    // --- MERGE = PULL DOWN: the parent's separator comes down between the
    //     two nodes (the reverse of push-up), then all right children follow. ---
    page_id_t left_pid;
    page_id_t right_pid;
    int remove_index;

    if (index > 0) {
        left_pid = p->children[index - 1];
        right_pid = node_pid;
        remove_index = index;
    } else {
        left_pid = node_pid;
        right_pid = p->children[index + 1];
        remove_index = index + 1;
    }

    node_guard.Release();

    {
        PageGuard left_guard = FetchPageGuard(bpm_, left_pid);
        PageGuard right_guard = FetchPageGuard(bpm_, right_pid);
        left_guard.BeginWrite(txn);

        InternalNode* left = left_guard.As<InternalNode>();
        InternalNode* right = right_guard.As<InternalNode>();

        int ln = left->Size();
        int rn = right->Size();

        left->keys[ln] = p->keys[remove_index];      // pulled down
        left->children[ln] = right->children[0];

        for (int j = 1; j < rn; ++j) {
            left->keys[ln + j] = right->keys[j];
            left->children[ln + j] = right->children[j];
        }

        left->header.size = ln + rn;
    }

    RemoveFromInternal(p, remove_index);

    FreePage(right_pid);
    return true;
}


// ---------------------------------------------------------------
// Range scan
// ---------------------------------------------------------------

BPlusTreeIterator::BPlusTreeIterator(BufferPoolManager* bpm, PageGuard leaf, int index)
    : bpm_(bpm), guard_(std::move(leaf)), index_(index) {
    SkipToValid();
}


void BPlusTreeIterator::Next() {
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

        guard_ = FetchPageGuard(bpm_, next);  // pins next, unpins current
        index_ = 0;
    }
}


BPlusTreeIterator BPlusTree::Begin(KeyType lo) const {
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return BPlusTreeIterator();
    }

    PageGuard guard = FetchPageGuard(bpm_, root);

    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        guard = FetchPageGuard(bpm_, guard.As<InternalNode>()->ChildFor(lo));
    }

    // lo may be bigger than every key in this leaf; SkipToValid then moves
    // on to the next leaf.
    int index = guard.As<LeafNode>()->LowerBound(lo);
    return BPlusTreeIterator(bpm_, std::move(guard), index);
}


BPlusTreeIterator BPlusTree::Begin() const {
    return Begin(std::numeric_limits<KeyType>::min());
}


int BPlusTree::Height() const {
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return 0;
    }

    int height = 1;
    PageGuard guard = FetchPageGuard(bpm_, root);

    // Every leaf is at the same depth, so following child 0 is enough.
    while (GetNodeType(guard.Data()) == NodeType::kInternal) {
        guard = FetchPageGuard(bpm_, guard.As<InternalNode>()->children[0]);
        ++height;
    }

    return height;
}

void BPlusTree::InsertIntoParent(std::vector<page_id_t>& path, page_id_t left,
                                 KeyType separator, page_id_t right, Transaction* txn) {
    // No parent: `left` was the root. Make a new root above both halves.
    // This is the ONLY place the tree grows taller (it grows at the top,
    // so every leaf stays at the same depth).
    if (path.empty()) {
        page_id_t root_pid;
        PageGuard root_guard = NewPageGuard(bpm_, &root_pid);
        root_guard.BeginWrite(txn);

        InternalNode* root = root_guard.As<InternalNode>();
        root->Init();
        root->children[0] = left;
        root->children[1] = right;
        root->keys[1] = separator;
        root->header.size = 2;

        root_guard.Release();
        SetRootPageId(root_pid, txn);
        return;
    }

    page_id_t parent_pid = path.back();
    path.pop_back();

    PageGuard guard = FetchPageGuard(bpm_, parent_pid);
    guard.BeginWrite(txn);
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
        return;
    }

    // Parent full: SPLIT the internal node. New page first (see leaf split).
    page_id_t new_pid;
    PageGuard new_guard = NewPageGuard(bpm_, &new_pid);
    new_guard.BeginWrite(txn);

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

    guard.Release();
    new_guard.Release();

    // The split may ripple further up.
    InsertIntoParent(path, parent_pid, push_up, new_pid, txn);
}


TreeStats BPlusTree::Stats() const {
    TreeStats stats;
    page_id_t root = RootPageId();

    if (root == kInvalidPageId) {
        return stats;
    }

    // Level-by-level walk (BFS) from the root.
    std::vector<page_id_t> level{root};

    while (!level.empty()) {
        ++stats.height;
        std::vector<page_id_t> next_level;

        for (page_id_t pid : level) {
            PageGuard guard = FetchPageGuard(bpm_, pid);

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

        PageGuard guard = FetchPageGuard(bpm, pid);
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
        PageGuard guard = FetchPageGuard(bpm_, pid);
        pid = guard.As<LeafNode>()->header.next_leaf;
    }
    if (pid != kInvalidPageId) {
        return "last leaf does not end the chain";
    }
    return "";
}

}  // namespace minidb
