#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#include "minidb/config.h"
#include "minidb/page_header.h"

namespace minidb {

// The int64 key type of the original tree API (and of the hash table).
using KeyType = std::int64_t;
// Every tree maps a key to one int64 value (a user value, or a row id).
using ValueType = std::int64_t;


// ---------------------------------------------------------------
// Keys are byte strings (M5)
// ---------------------------------------------------------------
//
// Since M5 a tree's keys are byte strings of ONE fixed size per tree
// (`key_size`, chosen when the tree is created and stored in its header
// page), compared with memcmp: byte by byte, as unsigned values, first
// difference wins. Any key type can be used if it is ENCODED so that memcmp
// order equals the order we want (engine/include/minidb/key_codec.h does that
// for table columns). The original int64 API encodes with EncodeInt64Key.

// Largest key a tree accepts. With 256-byte keys a leaf still holds 15
// entries and an internal node 15 children, enough for splits and merges.
constexpr int kMaxKeySize = 256;

// The 8-byte encoding of an int64 whose memcmp order is numeric order:
// big-endian (most significant byte first) with the sign bit flipped, so
// negative numbers (sign bit 1 -> 0) sort before positive ones.
//   -1 -> 7F FF FF FF FF FF FF FF      0 -> 80 00 00 00 00 00 00 00
inline std::string EncodeInt64Key(std::int64_t v) {
    std::uint64_t u = static_cast<std::uint64_t>(v) ^ (std::uint64_t{1} << 63);
    std::string out(8, '\0');
    for (int i = 7; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = static_cast<char>(u & 0xFF);
        u >>= 8;
    }
    return out;
}

inline std::int64_t DecodeInt64Key(const char* bytes) {
    std::uint64_t u = 0;
    for (int i = 0; i < 8; ++i) {
        u = (u << 8) | static_cast<unsigned char>(bytes[i]);
    }
    return static_cast<std::int64_t>(u ^ (std::uint64_t{1} << 63));
}

// memcmp order on two keys of the same size: <0, 0 or >0.
inline int CompareKeys(const char* a, const char* b, int key_size) {
    return std::memcmp(a, b, static_cast<std::size_t>(key_size));
}


enum class NodeType : std::int32_t {
    kInvalid = 0,  // a zeroed page reads as kInvalid
    kLeaf = 1,
    kInternal = 2,
};


// Every tree node page: [PageHeader 8 B][NodeHeader 16 B][arrays ...]
// NodeHeader is the 16 bytes right after the page LSN.
struct NodeHeader {
    NodeType type;
    std::int32_t size;       // leaf: number of keys; internal: number of children
    page_id_t next_leaf;     // leaf only: right sibling, kInvalidPageId at the end
    std::int32_t key_size;   // bytes per key in this node (same for the whole tree)
};

static_assert(sizeof(NodeHeader) == 16, "header must be 16 bytes");


// Bytes in front of the arrays: page LSN (8) + node header (16).
constexpr std::size_t kNodePrefixSize = kPageHeaderSize + sizeof(NodeHeader);

// How many entries fit for a given key size.
//   leaf:     24 + N * (key_size + 8)   <= 4096   (8 = the value)
//   internal: 24 + N * (key_size + 4)   <= 4096   (4 = the child page id)
constexpr int LeafCapacity(int key_size) {
    return static_cast<int>((kPageSize - kNodePrefixSize) / (static_cast<std::size_t>(key_size) + sizeof(ValueType)));
}
constexpr int InternalCapacity(int key_size) {
    return static_cast<int>((kPageSize - kNodePrefixSize) / (static_cast<std::size_t>(key_size) + sizeof(page_id_t)));
}

// The capacities of a tree with 8-byte keys (the int64 API), as before M5.
constexpr int kLeafCapacity = LeafCapacity(8);          // 254
constexpr int kInternalCapacity = InternalCapacity(8);  // 339


// Leaf node: sorted keys[0..size-1], values[i] belongs to keys[i].
//
// The struct holds only the two headers; the arrays that follow them in the
// page are reached through the accessors, because their sizes depend on the
// key size. Layout after the 24-byte prefix:
//   keys:   capacity * key_size bytes
//   values: capacity * 8 bytes      (copied with memcpy: may be unaligned)
// Keys and values are separate arrays so binary search only touches keys.
//
// A LeafNode* always points at the start of a whole 4 KB page buffer
// (guard.As<LeafNode>()), so the accessors stay inside the page.
struct LeafNode {
    PageHeader page;
    NodeHeader header;

    void Init(int key_size) {
        header.type = NodeType::kLeaf;
        header.size = 0;
        header.next_leaf = kInvalidPageId;
        header.key_size = key_size;
    }

    int Size() const { return header.size; }
    int KeySize() const { return header.key_size; }
    int Capacity() const { return LeafCapacity(header.key_size); }

    const char* KeyAt(int i) const { return KeysBase() + static_cast<std::size_t>(i) * KeySize(); }
    std::string KeyString(int i) const { return std::string(KeyAt(i), static_cast<std::size_t>(KeySize())); }
    void SetKeyAt(int i, const char* key) {
        std::memcpy(KeysBase() + static_cast<std::size_t>(i) * KeySize(), key, static_cast<std::size_t>(KeySize()));
    }

    ValueType ValueAt(int i) const {
        ValueType v;
        std::memcpy(&v, ValuesBase() + static_cast<std::size_t>(i) * sizeof(ValueType), sizeof(v));
        return v;
    }
    void SetValueAt(int i, ValueType v) {
        std::memcpy(ValuesBase() + static_cast<std::size_t>(i) * sizeof(ValueType), &v, sizeof(v));
    }

    // Index of the first key >= key (where key is, or would be inserted).
    int LowerBound(const char* key) const {
        int lo = 0;
        int hi = header.size;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (CompareKeys(KeyAt(mid), key, KeySize()) < 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo;
    }

    std::optional<ValueType> Lookup(const char* key) const {
        int i = LowerBound(key);
        if (i < header.size && CompareKeys(KeyAt(i), key, KeySize()) == 0) {
            return ValueAt(i);
        }
        return std::nullopt;
    }

    // Opens a gap at `pos` (entries pos.. move one to the right) and puts the
    // entry there. memmove, not memcpy: source and destination overlap.
    void InsertAt(int pos, const char* key, ValueType value) {
        int n = header.size;
        std::size_t ks = static_cast<std::size_t>(KeySize());
        std::memmove(KeysBase() + (pos + 1) * ks, KeysBase() + pos * ks, (n - pos) * ks);
        std::memmove(ValuesBase() + (pos + 1) * sizeof(ValueType), ValuesBase() + pos * sizeof(ValueType),
                     (n - pos) * sizeof(ValueType));
        SetKeyAt(pos, key);
        SetValueAt(pos, value);
        ++header.size;
    }

    // Closes the gap: entries pos+1.. move one to the left.
    void RemoveAt(int pos) {
        int n = header.size;
        std::size_t ks = static_cast<std::size_t>(KeySize());
        std::memmove(KeysBase() + pos * ks, KeysBase() + (pos + 1) * ks, (n - pos - 1) * ks);
        std::memmove(ValuesBase() + pos * sizeof(ValueType), ValuesBase() + (pos + 1) * sizeof(ValueType),
                     (n - pos - 1) * sizeof(ValueType));
        --header.size;
    }

private:
    char* KeysBase() { return reinterpret_cast<char*>(this) + kNodePrefixSize; }
    const char* KeysBase() const { return reinterpret_cast<const char*>(this) + kNodePrefixSize; }
    char* ValuesBase() { return KeysBase() + static_cast<std::size_t>(Capacity()) * KeySize(); }
    const char* ValuesBase() const { return KeysBase() + static_cast<std::size_t>(Capacity()) * KeySize(); }
};


// Internal node with `size` children and size-1 separator keys.
// keys[0] is unused. children[i] holds keys in [keys[i], keys[i+1]).
//
//   children:   c0     c1      c2      c3
//   keys:          k1      k2      k3
//   c0 < k1 <= c1 < k2 <= c2 < k3 <= c3
//
// Layout after the 24-byte prefix: keys (capacity * key_size bytes), then
// children (capacity * 4 bytes).
struct InternalNode {
    PageHeader page;
    NodeHeader header;

    void Init(int key_size) {
        header.type = NodeType::kInternal;
        header.size = 0;
        header.next_leaf = kInvalidPageId;
        header.key_size = key_size;
    }

    int Size() const { return header.size; }
    int KeySize() const { return header.key_size; }
    int Capacity() const { return InternalCapacity(header.key_size); }

    const char* KeyAt(int i) const { return KeysBase() + static_cast<std::size_t>(i) * KeySize(); }
    std::string KeyString(int i) const { return std::string(KeyAt(i), static_cast<std::size_t>(KeySize())); }
    void SetKeyAt(int i, const char* key) {
        std::memcpy(KeysBase() + static_cast<std::size_t>(i) * KeySize(), key, static_cast<std::size_t>(KeySize()));
    }

    page_id_t ChildAt(int i) const {
        page_id_t c;
        std::memcpy(&c, ChildrenBase() + static_cast<std::size_t>(i) * sizeof(page_id_t), sizeof(c));
        return c;
    }
    void SetChildAt(int i, page_id_t c) {
        std::memcpy(ChildrenBase() + static_cast<std::size_t>(i) * sizeof(page_id_t), &c, sizeof(c));
    }

    // Which child to follow for `key`: the last i with keys[i] <= key
    // (0 if key is smaller than every separator). A key equal to a
    // separator goes RIGHT. (Binary search for the first separator > key.)
    int ChildIndex(const char* key) const {
        int lo = 1;
        int hi = header.size;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (CompareKeys(KeyAt(mid), key, KeySize()) <= 0) {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        return lo - 1;
    }

    page_id_t ChildFor(const char* key) const { return ChildAt(ChildIndex(key)); }

    // Inserts child `c` at `pos` with separator `key` (pos >= 1): entries
    // pos.. move one to the right.
    void InsertAt(int pos, const char* key, page_id_t c) {
        int n = header.size;
        std::size_t ks = static_cast<std::size_t>(KeySize());
        std::memmove(KeysBase() + (pos + 1) * ks, KeysBase() + pos * ks, (n - pos) * ks);
        std::memmove(ChildrenBase() + (pos + 1) * sizeof(page_id_t), ChildrenBase() + pos * sizeof(page_id_t),
                     (n - pos) * sizeof(page_id_t));
        SetKeyAt(pos, key);
        SetChildAt(pos, c);
        ++header.size;
    }

    // Removes children[pos] and keys[pos] (pos >= 1, or 0 when the caller
    // fixes keys[0] being meaningless anyway).
    void RemoveAt(int pos) {
        int n = header.size;
        std::size_t ks = static_cast<std::size_t>(KeySize());
        std::memmove(KeysBase() + pos * ks, KeysBase() + (pos + 1) * ks, (n - pos - 1) * ks);
        std::memmove(ChildrenBase() + pos * sizeof(page_id_t), ChildrenBase() + (pos + 1) * sizeof(page_id_t),
                     (n - pos - 1) * sizeof(page_id_t));
        --header.size;
    }

private:
    char* KeysBase() { return reinterpret_cast<char*>(this) + kNodePrefixSize; }
    const char* KeysBase() const { return reinterpret_cast<const char*>(this) + kNodePrefixSize; }
    char* ChildrenBase() { return KeysBase() + static_cast<std::size_t>(Capacity()) * KeySize(); }
    const char* ChildrenBase() const { return KeysBase() + static_cast<std::size_t>(Capacity()) * KeySize(); }
};


// Header page (one per tree): remembers where the root is, the node size
// limits and the key size the tree was created with (so a reopened tree
// splits the same way and knows its keys).
struct TreeHeaderPage {
    PageHeader page;
    page_id_t root_page_id;
    std::int32_t leaf_max_size;      // split a leaf when it would exceed this
    std::int32_t internal_max_size;  // split an internal node beyond this many children
    std::int32_t key_size;           // bytes per key
};


// The node structs are laid over raw 4 KB page buffers, so they must have a
// plain C-like memory layout with the node header right after the page LSN.
static_assert(std::is_standard_layout_v<LeafNode> && std::is_trivially_copyable_v<LeafNode>);
static_assert(std::is_standard_layout_v<InternalNode> && std::is_trivially_copyable_v<InternalNode>);
static_assert(offsetof(LeafNode, header) == kPageHeaderSize, "node header must follow the page LSN");
static_assert(offsetof(InternalNode, header) == kPageHeaderSize, "node header must follow the page LSN");
static_assert(LeafCapacity(kMaxKeySize) >= 4 && InternalCapacity(kMaxKeySize) >= 4,
              "the largest key must still allow splits and merges");


// Peek at a node's type without knowing which struct it is.
// The node header sits right after the page header in both node structs.
inline NodeType GetNodeType(const char* page_data) {
    return reinterpret_cast<const NodeHeader*>(page_data + kPageHeaderSize)->type;
}

}  // namespace minidb
