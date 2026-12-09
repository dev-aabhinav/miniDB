#pragma once

// Column types, schemas, values and the on-page row format (M5).
//
// Two types:
//   INTEGER     64-bit signed integer
//   VARCHAR(n)  a string of at most n bytes (1 <= n <= kMaxVarcharLength);
//               NUL bytes are not allowed (index keys pad with them, see key_codec.h)
// Any column may hold NULL unless it is declared NOT NULL.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace minidb {

enum class TypeId : std::uint8_t {
    kInteger = 1,
    kVarchar = 2,
};

// Largest VARCHAR(n). A row must fit in one page (see slotted_page.h), and
// an index on one VARCHAR column must fit the 256-byte key limit.
constexpr std::uint16_t kMaxVarcharLength = 200;


struct Column {
    std::string name;            // lowercase identifier: [a-z_][a-z0-9_]*, at most 64 chars
    TypeId type = TypeId::kInteger;
    std::uint16_t length = 0;    // VARCHAR(n): n; 0 for INTEGER
    bool nullable = true;

    static Column Integer(std::string name, bool nullable = true) {
        return Column{std::move(name), TypeId::kInteger, 0, nullable};
    }
    static Column Varchar(std::string name, std::uint16_t length, bool nullable = true) {
        return Column{std::move(name), TypeId::kVarchar, length, nullable};
    }

    // "INTEGER" or "VARCHAR(32)"
    std::string TypeName() const;

    bool operator==(const Column& o) const {
        return name == o.name && type == o.type && length == o.length && nullable == o.nullable;
    }
};


// One value of a row: NULL, an integer or a string.
//
// A plain struct rather than std::variant: three cases, and the fields read
// naturally (v.is_null, v.integer, v.text). Which field is meaningful
// follows from `type` and `is_null`.
struct Value {
    bool is_null = true;
    TypeId type = TypeId::kInteger;
    std::int64_t integer = 0;
    std::string text;

    static Value Null() { return Value{}; }
    static Value Integer(std::int64_t v) { return Value{false, TypeId::kInteger, v, {}}; }
    static Value Varchar(std::string s) { return Value{false, TypeId::kVarchar, 0, std::move(s)}; }

    // For tests and the dashboard: NULL, 42 or 'text'.
    std::string ToString() const;

    bool operator==(const Value& o) const {
        if (is_null || o.is_null) return is_null == o.is_null;
        if (type != o.type) return false;
        return type == TypeId::kInteger ? integer == o.integer : text == o.text;
    }
    bool operator!=(const Value& o) const { return !(*this == o); }
};

// Total order used by indexes and range predicates: NULL first, then
// integers by value / strings byte by byte (unsigned, like memcmp).
// Both values must have the same type unless one is NULL.
int CompareValues(const Value& a, const Value& b);

using Row = std::vector<Value>;


class Schema {
public:
    Schema() = default;

    // Throws std::invalid_argument on an invalid schema: no columns, more
    // than kMaxColumns, a bad or duplicate name, VARCHAR length out of range.
    explicit Schema(std::vector<Column> columns);

    static constexpr std::size_t kMaxColumns = 32;

    const std::vector<Column>& Columns() const { return columns_; }
    std::size_t NumColumns() const { return columns_.size(); }
    const Column& At(std::size_t i) const { return columns_[i]; }

    // Position of the column with this name, or nullopt.
    std::optional<std::size_t> IndexOf(std::string_view name) const;

    // SQL-like text, stored in the catalog and shown to users:
    //   "id INTEGER NOT NULL, name VARCHAR(32)"
    std::string ToString() const;
    // The inverse of ToString. Throws std::invalid_argument on bad text.
    static Schema Parse(std::string_view text);

    // "" if `row` fits this schema, else what is wrong: wrong number of
    // values, a type mismatch, NULL in a NOT NULL column, a string longer
    // than its VARCHAR(n) or containing a NUL byte.
    std::string Validate(const Row& row) const;

    // Largest encoded row this schema can produce (every string at its
    // maximum length).
    std::size_t MaxRowSize() const;

    bool operator==(const Schema& o) const { return columns_ == o.columns_; }

private:
    std::vector<Column> columns_;
};


// ---------------------------------------------------------------
// Row format (the bytes stored in a slotted page)
// ---------------------------------------------------------------
//
//   null bitmap   ceil(n / 8) bytes, bit i set = column i is NULL
//   fixed part    per column, in order:
//                   INTEGER     8 bytes, little-endian
//                   VARCHAR     u16 offset (from the start of the row) + u16 length
//                 (present even for NULL columns, as zeros, so every column's
//                 fixed part is at a position known from the schema alone)
//   variable part the VARCHAR bytes, in column order
//
// Reading one column never needs to parse the columns before it: its fixed
// part is at a computed offset, and a string's offset points straight at it.

// Encodes a row that passed schema.Validate (throws std::invalid_argument
// otherwise).
std::string EncodeRow(const Schema& schema, const Row& row);

// Decodes bytes written by EncodeRow with the same schema. Throws
// std::runtime_error if the bytes are malformed (too short, an offset out of
// range): stored rows are checked, never trusted blindly.
Row DecodeRow(const Schema& schema, std::string_view bytes);

}  // namespace minidb
