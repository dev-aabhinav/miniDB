// Schemas, the row format and index key encoding (M5).

#include <gtest/gtest.h>

#include <algorithm>
#include <random>
#include <stdexcept>
#include <string>

#include "minidb/b_plus_tree_page.h"
#include "minidb/key_codec.h"
#include "minidb/schema.h"

namespace minidb {
namespace {

Schema UsersSchema() {
    return Schema({Column::Integer("id", false), Column::Varchar("name", 16), Column::Integer("age"),
                   Column::Varchar("city", 8)});
}


TEST(SchemaTest, ToStringAndParseRoundTrip) {
    Schema s = UsersSchema();
    EXPECT_EQ(s.ToString(), "id INTEGER NOT NULL, name VARCHAR(16), age INTEGER, city VARCHAR(8)");
    EXPECT_EQ(Schema::Parse(s.ToString()), s);
    EXPECT_EQ(s.IndexOf("age"), 2u);
    EXPECT_EQ(s.IndexOf("nope"), std::nullopt);
}


TEST(SchemaTest, InvalidSchemasAreRejected) {
    EXPECT_THROW(Schema(std::vector<Column>{}), std::invalid_argument);
    EXPECT_THROW(Schema({Column::Integer("a"), Column::Integer("a")}), std::invalid_argument);
    EXPECT_THROW(Schema({Column::Integer("Bad")}), std::invalid_argument);      // names are lowercase
    EXPECT_THROW(Schema({Column::Integer("1x")}), std::invalid_argument);
    EXPECT_THROW(Schema({Column::Varchar("s", 0)}), std::invalid_argument);
    EXPECT_THROW(Schema({Column::Varchar("s", kMaxVarcharLength + 1)}), std::invalid_argument);
    EXPECT_THROW(Schema::Parse("id INTEGER NOT"), std::invalid_argument);
    EXPECT_THROW(Schema::Parse("id TEXT"), std::invalid_argument);
    EXPECT_THROW(Schema::Parse("id VARCHAR(x)"), std::invalid_argument);
    EXPECT_THROW(Schema::Parse(""), std::invalid_argument);
}


TEST(SchemaTest, ValidateExplainsWhatIsWrong) {
    Schema s = UsersSchema();
    Row ok = {Value::Integer(1), Value::Varchar("ann"), Value::Null(), Value::Varchar("pune")};
    EXPECT_EQ(s.Validate(ok), "");

    Row too_few = {Value::Integer(1)};
    EXPECT_EQ(s.Validate(too_few), "expected 4 values, got 1");

    Row null_id = ok;
    null_id[0] = Value::Null();
    EXPECT_EQ(s.Validate(null_id), "column 'id' is NOT NULL");

    Row wrong_type = ok;
    wrong_type[2] = Value::Varchar("x");
    EXPECT_EQ(s.Validate(wrong_type), "column 'age' is INTEGER, got 'x'");

    Row too_long = ok;
    too_long[3] = Value::Varchar("bengaluru");   // 9 bytes > 8
    EXPECT_EQ(s.Validate(too_long), "value for 'city' is longer than 8 bytes");

    Row nul = ok;
    nul[1] = Value::Varchar(std::string("a\0b", 3));
    EXPECT_EQ(s.Validate(nul), "value for 'name' contains a NUL byte");
    EXPECT_THROW(EncodeRow(s, nul), std::invalid_argument);
}


TEST(SchemaTest, RowsRoundTripIncludingNullsAndEmptyStrings) {
    Schema s = UsersSchema();
    std::vector<Row> rows = {
        {Value::Integer(1), Value::Varchar("ann"), Value::Integer(31), Value::Varchar("pune")},
        {Value::Integer(-5), Value::Null(), Value::Null(), Value::Null()},
        {Value::Integer(std::numeric_limits<std::int64_t>::min()), Value::Varchar(""),
         Value::Integer(std::numeric_limits<std::int64_t>::max()), Value::Varchar("12345678")},
    };
    for (const Row& r : rows) {
        std::string bytes = EncodeRow(s, r);
        EXPECT_LE(bytes.size(), s.MaxRowSize());
        EXPECT_EQ(DecodeRow(s, bytes), r);
    }
    // bitmap 1 + fixed 8+4+8+4 = 25 bytes, plus the strings
    EXPECT_EQ(EncodeRow(s, rows[0]).size(), 25u + 3 + 4);
    EXPECT_EQ(EncodeRow(s, rows[1]).size(), 25u);
    EXPECT_EQ(s.MaxRowSize(), 25u + 16 + 8);
}


TEST(SchemaTest, MalformedRowBytesAreDetected) {
    Schema s = UsersSchema();
    std::string bytes = EncodeRow(s, {Value::Integer(1), Value::Varchar("ann"), Value::Null(), Value::Null()});
    EXPECT_THROW(DecodeRow(s, bytes.substr(0, 10)), std::runtime_error);   // cut short
    std::string bad = bytes;
    bad[9] = static_cast<char>(0xF0);   // name's offset now points far past the end
    EXPECT_THROW(DecodeRow(s, bad), std::runtime_error);
}


TEST(SchemaTest, CompareValuesPutsNullFirst) {
    EXPECT_LT(CompareValues(Value::Null(), Value::Integer(-100)), 0);
    EXPECT_EQ(CompareValues(Value::Null(), Value::Null()), 0);
    EXPECT_LT(CompareValues(Value::Integer(-1), Value::Integer(0)), 0);
    EXPECT_LT(CompareValues(Value::Varchar("ab"), Value::Varchar("abc")), 0);
    EXPECT_LT(CompareValues(Value::Varchar("Z"), Value::Varchar("a")), 0);   // bytes: 'Z' (0x5A) < 'a' (0x61)
    EXPECT_GT(CompareValues(Value::Varchar("\xc3\xa9"), Value::Varchar("z")), 0);   // unsigned: 0xC3 > 'z'
    EXPECT_THROW(CompareValues(Value::Integer(1), Value::Varchar("1")), std::invalid_argument);
}


// ---------------------------------------------------------------
// Index keys
// ---------------------------------------------------------------

Value RandomValue(std::mt19937_64& rng, const Column& c) {
    if (rng() % 6 == 0) return Value::Null();
    if (c.type == TypeId::kInteger) {
        // Small range (many duplicates) mixed with extremes.
        switch (rng() % 5) {
            case 0: return Value::Integer(std::numeric_limits<std::int64_t>::min());
            case 1: return Value::Integer(std::numeric_limits<std::int64_t>::max());
            default: return Value::Integer(static_cast<std::int64_t>(rng() % 21) - 10);
        }
    }
    static const char kChars[] = {'a', 'b', 'z', 'A', '\x01', '\x7f', '\x80', '\xff'};
    std::string s(rng() % (c.length + 1), 'a');
    for (char& ch : s) ch = kChars[rng() % sizeof(kChars)];
    return Value::Varchar(s);
}


// The property the B+ tree relies on: for random rows, memcmp order of the
// encoded keys equals the order of (column values..., RID) compared with
// CompareValues. Includes NULLs, negative numbers, extremes, empty strings,
// prefixes of each other and bytes >= 0x80.
TEST(IndexKeyCodecTest, MemcmpOrderEqualsValueOrder) {
    Schema s({Column::Varchar("name", 4), Column::Integer("n"), Column::Integer("other")});
    IndexKeyCodec codec(s, {0, 1}, /*unique=*/false);
    EXPECT_EQ(codec.KeySize(), (1 + 4) + (1 + 8) + 8u);

    std::mt19937_64 rng(11);
    struct Entry {
        Row row;
        RID rid;
        std::string key;
    };
    std::vector<Entry> entries;
    for (int i = 0; i < 400; ++i) {
        Row r = {RandomValue(rng, s.At(0)), RandomValue(rng, s.At(1)), Value::Integer(0)};
        RID rid{static_cast<page_id_t>(rng() % 50), static_cast<std::uint16_t>(rng() % 100)};
        entries.push_back({r, rid, codec.Encode(r, rid)});
        ASSERT_EQ(entries.back().key.size(), codec.KeySize());
    }
    auto value_order = [](const Entry& a, const Entry& b) {
        for (std::size_t c = 0; c < 2; ++c) {
            int x = CompareValues(a.row[c], b.row[c]);
            if (x != 0) return x;
        }
        return a.rid < b.rid ? -1 : (b.rid < a.rid ? 1 : 0);
    };
    for (const Entry& a : entries) {
        for (const Entry& b : entries) {
            int bytes = CompareKeys(a.key.data(), b.key.data(), static_cast<int>(codec.KeySize()));
            int values = value_order(a, b);
            ASSERT_EQ(bytes < 0, values < 0) << a.row[0].ToString() << "," << a.row[1].ToString() << " vs "
                                             << b.row[0].ToString() << "," << b.row[1].ToString();
            ASSERT_EQ(bytes == 0, values == 0);
        }
    }
}


TEST(IndexKeyCodecTest, UniqueKeysCollideExceptForNull) {
    Schema s({Column::Varchar("email", 20), Column::Integer("id")});
    IndexKeyCodec codec(s, {0}, /*unique=*/true);
    Row a = {Value::Varchar("a@x.org"), Value::Integer(1)};
    Row b = {Value::Varchar("a@x.org"), Value::Integer(2)};
    EXPECT_EQ(codec.Encode(a, RID{1, 1}), codec.Encode(b, RID{1, 2}));   // same value: same key -> refused
    Row n1 = {Value::Null(), Value::Integer(3)};
    Row n2 = {Value::Null(), Value::Integer(4)};
    EXPECT_NE(codec.Encode(n1, RID{1, 3}), codec.Encode(n2, RID{1, 4}));   // NULL != NULL in SQL
}


// LowerBound/UpperBound of a prefix bracket exactly the keys with that prefix.
TEST(IndexKeyCodecTest, PrefixBoundsBracketExactlyTheMatchingKeys) {
    Schema s({Column::Integer("a"), Column::Varchar("b", 3)});
    IndexKeyCodec codec(s, {0, 1}, false);
    std::string lo = codec.LowerBound({Value::Integer(5)});
    std::string hi = codec.UpperBound({Value::Integer(5)});
    auto inside = [&](const std::string& k) { return k >= lo && k <= hi; };   // std::string: unsigned order

    EXPECT_TRUE(inside(codec.Encode({Value::Integer(5), Value::Null()}, RID{0, 0})));
    EXPECT_TRUE(inside(codec.Encode({Value::Integer(5), Value::Varchar("zzz")}, RID{999, 65535})));
    EXPECT_FALSE(inside(codec.Encode({Value::Integer(4), Value::Varchar("zzz")}, RID{999, 65535})));
    EXPECT_FALSE(inside(codec.Encode({Value::Integer(6), Value::Null()}, RID{0, 0})));
    EXPECT_FALSE(inside(codec.Encode({Value::Null(), Value::Null()}, RID{0, 0})));

    // Full-key bounds work too.
    std::string lo2 = codec.LowerBound({Value::Integer(5), Value::Varchar("ab")});
    std::string hi2 = codec.UpperBound({Value::Integer(5), Value::Varchar("ab")});
    std::string k = codec.Encode({Value::Integer(5), Value::Varchar("ab")}, RID{3, 3});
    EXPECT_TRUE(k >= lo2 && k <= hi2);
    std::string k2 = codec.Encode({Value::Integer(5), Value::Varchar("abc")}, RID{3, 3});
    EXPECT_FALSE(k2 >= lo2 && k2 <= hi2);
}


TEST(IndexKeyCodecTest, DecodeIsTheInverseOfEncode) {
    Schema s({Column::Varchar("city", 8), Column::Integer("age"), Column::Integer("id")});
    IndexKeyCodec plain(s, {0, 1}, false);
    IndexKeyCodec unique(s, {2}, true);
    Row r = {Value::Varchar("pune"), Value::Integer(-7), Value::Integer(42)};
    IndexKeyCodec::Decoded d = plain.Decode(plain.Encode(r, RID{12, 3}));
    EXPECT_EQ(d.values, (std::vector<Value>{Value::Varchar("pune"), Value::Integer(-7)}));
    ASSERT_TRUE(d.rid.has_value());
    EXPECT_EQ(*d.rid, (RID{12, 3}));
    Row n = {Value::Varchar(""), Value::Null(), Value::Integer(1)};
    d = plain.Decode(plain.Encode(n, RID{0, 1}));
    EXPECT_EQ(d.values, (std::vector<Value>{Value::Varchar(""), Value::Null()}));
    d = unique.Decode(unique.Encode(r, RID{5, 5}));
    EXPECT_EQ(d.values, (std::vector<Value>{Value::Integer(42)}));
    EXPECT_FALSE(d.rid.has_value());   // UNIQUE: zero suffix
}


TEST(IndexKeyCodecTest, InvalidIndexesAreRejected) {
    Schema s({Column::Varchar("a", 200), Column::Varchar("b", 200), Column::Integer("c")});
    EXPECT_NO_THROW(IndexKeyCodec(s, {0}, false));          // 1 + 200 + 8 = 209
    EXPECT_THROW(IndexKeyCodec(s, {0, 1}, false), std::invalid_argument);   // 418 > 256
    EXPECT_THROW(IndexKeyCodec(s, {}, false), std::invalid_argument);
    EXPECT_THROW(IndexKeyCodec(s, {2, 2}, false), std::invalid_argument);
    EXPECT_THROW(IndexKeyCodec(s, {3}, false), std::invalid_argument);
}

}  // namespace
}  // namespace minidb
