#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "minidb/config.h"

namespace minidb {

// Lock modes (hierarchical locking, Gray et al. 1976).
//
//   S   shared: I read this thing.
//   X   exclusive: I change this thing.
//   IS  intention-shared (on a whole tree): I will take S locks on some keys inside it.
//   IX  intention-exclusive (on a whole tree): I will take X locks on some keys inside it.
//
// Intention locks let a transaction lock a whole tree (S for a scan) without
// checking every key: a scan's S on the tree conflicts with any writer's IX on
// it, so no key inside can change while the scan holds it.
enum class LockMode : std::uint8_t {
    kIntentionShared,
    kIntentionExclusive,
    kShared,
    kExclusive,
};

const char* ToString(LockMode mode);

// Compatibility matrix:
//          IS   IX   S    X
//   IS     yes  yes  yes  no
//   IX     yes  yes  no   no
//   S      yes  no   yes  no
//   X      no   no   no   no
bool LocksCompatible(LockMode a, LockMode b);

// Does holding `held` already give everything `requested` would? (X covers
// all; S covers S and IS; IX covers IX and IS.)
bool LockCovers(LockMode held, LockMode requested);

// The weakest single mode that covers both. S + IX would be "SIX" in a full
// implementation; miniDB has no SIX and uses X (stricter, still correct).
LockMode LockJoin(LockMode a, LockMode b);


// What is locked: a whole B+ tree (identified by its header page id) or one
// key VALUE in it. Locking key values, not records, also locks keys that do
// not exist yet: a reader that looked for key 7 and found nothing blocks
// anyone from inserting 7 (no phantom on point lookups).
struct ResourceId {
    enum class Kind : std::uint8_t { kTree, kKey };

    Kind kind = Kind::kTree;
    page_id_t tree = kInvalidPageId;
    std::int64_t key = 0;

    static ResourceId Tree(page_id_t tree_id) { return {Kind::kTree, tree_id, 0}; }
    static ResourceId Key(page_id_t tree_id, std::int64_t k) { return {Kind::kKey, tree_id, k}; }

    // Tables (M5) use the same two levels: the whole table is an object like
    // a tree, named by its heap's first page id (page ids are unique, so a
    // table and a tree never share a name), and a row is a "key" whose value
    // is its packed RID.
    static ResourceId Table(page_id_t first_page) { return Tree(first_page); }
    static ResourceId Row(page_id_t first_page, std::int64_t packed_rid) { return Key(first_page, packed_rid); }

    bool operator==(const ResourceId& o) const { return kind == o.kind && tree == o.tree && key == o.key; }

    std::string ToString() const;
};

// Hash functor so ResourceId can be an unordered_map key.
struct ResourceIdHash {
    std::size_t operator()(const ResourceId& r) const {
        std::size_t h = std::hash<std::int64_t>()(r.key);
        h ^= std::hash<std::int32_t>()(r.tree) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= static_cast<std::size_t>(r.kind) * 0x9e3779b97f4a7c15ULL;
        return h;
    }
};


// How much a transaction may see of others' uncommitted or later work.
enum class IsolationLevel : std::uint8_t {
    kReadUncommitted,   // reads take no locks: may see uncommitted data (dirty reads)
    kReadCommitted,     // read locks released right after each read: no dirty reads,
                        // but reading the same key twice may give different answers
    kSerializable,      // strict 2PL for reads too, scans lock the whole tree: equivalent to some serial order
};

const char* ToString(IsolationLevel level);

}  // namespace minidb
