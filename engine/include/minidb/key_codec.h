#pragma once

// Index keys (M5): turning column values into B+ tree keys.
//
// A B+ tree compares keys with memcmp (b_plus_tree_page.h). An index key is
// therefore built so that memcmp order equals the order of the values:
//
//   for each key column, in index order:
//     1 byte   0x00 = NULL, 0x01 = a value      (NULL sorts first)
//     payload  INTEGER:     8 bytes, EncodeInt64Key (big-endian, sign flipped)
//              VARCHAR(n):  n bytes, the string padded with 0x00
//              (zeros for NULL)
//   then the SUFFIX, 8 bytes:
//     non-unique index:  the row's RID (EncodeInt64Key of RID::Pack)
//     unique index:      8 zero bytes, unless a key column is NULL: then the RID
//
// Why padding with 0x00 orders strings correctly: "ab" becomes "ab\0\0..."
// and "abc" becomes "abc\0...". They first differ at the third byte, where
// 0x00 < 'c', so "ab" < "abc", as in string order. That is only true if no
// string CONTAINS 0x00 (then "a\0" and "a" would encode the same), which is
// why VARCHAR values may not contain NUL bytes (Schema::Validate).
//
// Why the suffix: the tree's keys are unique, but an index may hold the same
// value many times. Appending the RID makes every entry unique (and sorts
// equal values by RID). A UNIQUE index instead appends zeros, so a second
// row with the same value produces the SAME key and the tree refuses it:
// that is the uniqueness check. Rows with a NULL key column get their RID
// appended even in a unique index, because in SQL NULL is not equal to NULL
// (many rows may have NULL in a UNIQUE column).
//
// Every key of one index has the same size (the tree needs fixed-size keys),
// at most kMaxKeySize (256) bytes.

#include <cstddef>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

#include "minidb/rid.h"
#include "minidb/schema.h"

namespace minidb {

class IndexKeyCodec {
public:
    // key_columns: positions in `schema`, in index order. Throws
    // std::invalid_argument if a column does not exist, is repeated, or the
    // key would exceed kMaxKeySize.
    IndexKeyCodec(const Schema& schema, std::vector<std::size_t> key_columns, bool unique);

    std::size_t KeySize() const { return key_size_; }

    // The key of `row` (a full table row) stored at `rid`.
    std::string Encode(const Row& row, RID rid) const;

    // Range bounds for a scan on the FIRST `values.size()` key columns
    // (a prefix of the index; values must match their columns' types):
    //   LowerBound: the smallest key whose prefix is `values`  (rest 0x00)
    //   UpperBound: the largest key whose prefix is `values`   (rest 0xFF)
    // Every key with that prefix is in [LowerBound, UpperBound].
    std::string LowerBound(const std::vector<Value>& values) const;
    std::string UpperBound(const std::vector<Value>& values) const;

    const std::vector<std::size_t>& KeyColumns() const { return key_columns_; }

    // The inverse of Encode, for display (the dashboard's tree view): the
    // key column values and the RID suffix (nullopt when it is the UNIQUE
    // index's zero suffix). Range bounds (0x00 / 0xFF fills) decode to
    // values too, but meaningless ones.
    struct Decoded {
        std::vector<Value> values;
        std::optional<RID> rid;
    };
    Decoded Decode(std::string_view key) const;

private:
    void AppendColumn(std::string* out, std::size_t key_pos, const Value& v) const;
    std::string Prefix(const std::vector<Value>& values) const;

    std::vector<Column> columns_;            // the key columns, in index order
    std::vector<std::size_t> key_columns_;   // their positions in the table row
    bool unique_;
    std::size_t key_size_;
};

}  // namespace minidb
