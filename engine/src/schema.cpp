#include "minidb/schema.h"

#include <cstring>
#include <sstream>
#include <stdexcept>

namespace minidb {

namespace {

bool IsIdentifier(std::string_view s) {
    if (s.empty() || s.size() > 64) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        bool ok = (c >= 'a' && c <= 'z') || c == '_' || (i > 0 && c >= '0' && c <= '9');
        if (!ok) return false;
    }
    return true;
}

std::size_t NullBitmapSize(std::size_t columns) { return (columns + 7) / 8; }

std::size_t FixedSize(const Column& c) { return c.type == TypeId::kInteger ? 8 : 4; }

std::string Trim(std::string_view s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && s[b] == ' ') ++b;
    while (e > b && s[e - 1] == ' ') --e;
    return std::string(s.substr(b, e - b));
}

// Little-endian helpers for the fixed part.
void PutU16(std::string* out, std::size_t pos, std::uint16_t v) {
    (*out)[pos] = static_cast<char>(v & 0xFF);
    (*out)[pos + 1] = static_cast<char>(v >> 8);
}
std::uint16_t GetU16(std::string_view in, std::size_t pos) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(in[pos]) |
                                      (static_cast<unsigned char>(in[pos + 1]) << 8));
}

}  // namespace


std::string Column::TypeName() const {
    return type == TypeId::kInteger ? "INTEGER" : "VARCHAR(" + std::to_string(length) + ")";
}


std::string Value::ToString() const {
    if (is_null) return "NULL";
    if (type == TypeId::kInteger) return std::to_string(integer);
    return "'" + text + "'";
}


int CompareValues(const Value& a, const Value& b) {
    if (a.is_null || b.is_null) {
        return (a.is_null ? 0 : 1) - (b.is_null ? 0 : 1);   // NULL first; NULL == NULL
    }
    if (a.type != b.type) {
        throw std::invalid_argument("CompareValues: different types");
    }
    if (a.type == TypeId::kInteger) {
        return a.integer < b.integer ? -1 : (a.integer > b.integer ? 1 : 0);
    }
    // std::string::compare orders bytes as unsigned char, like memcmp; a
    // proper prefix sorts first ("ab" < "abc").
    int c = a.text.compare(b.text);
    return c < 0 ? -1 : (c > 0 ? 1 : 0);
}


Schema::Schema(std::vector<Column> columns) : columns_(std::move(columns)) {
    if (columns_.empty() || columns_.size() > kMaxColumns) {
        throw std::invalid_argument("a table needs 1.." + std::to_string(kMaxColumns) + " columns");
    }
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        const Column& c = columns_[i];
        if (!IsIdentifier(c.name)) {
            throw std::invalid_argument("invalid column name '" + c.name + "'");
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (columns_[j].name == c.name) {
                throw std::invalid_argument("duplicate column name '" + c.name + "'");
            }
        }
        if (c.type == TypeId::kVarchar && (c.length < 1 || c.length > kMaxVarcharLength)) {
            throw std::invalid_argument("VARCHAR length must be 1.." + std::to_string(kMaxVarcharLength));
        }
        if (c.type == TypeId::kInteger && c.length != 0) {
            throw std::invalid_argument("INTEGER takes no length");
        }
        if (c.type != TypeId::kInteger && c.type != TypeId::kVarchar) {
            throw std::invalid_argument("unknown column type");
        }
    }
}


std::optional<std::size_t> Schema::IndexOf(std::string_view name) const {
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (columns_[i].name == name) return i;
    }
    return std::nullopt;
}


std::string Schema::ToString() const {
    std::string out;
    for (std::size_t i = 0; i < columns_.size(); ++i) {
        if (i > 0) out += ", ";
        out += columns_[i].name + " " + columns_[i].TypeName();
        if (!columns_[i].nullable) out += " NOT NULL";
    }
    return out;
}


Schema Schema::Parse(std::string_view text) {
    // Each comma-separated part: "<name> INTEGER|VARCHAR(<n>) [NOT NULL]".
    // Only ever reads what ToString wrote (the catalog), so a strict format is
    // enough; the SQL parser (M6) handles user input.
    std::vector<Column> cols;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t comma = text.find(',', start);
        std::string part = Trim(text.substr(start, comma == std::string_view::npos ? std::string_view::npos
                                                                                    : comma - start));
        std::istringstream in(part);
        std::string name, type, w1, w2, extra;
        in >> name >> type >> w1 >> w2 >> extra;
        Column c;
        c.name = name;
        if (type == "INTEGER") {
            c.type = TypeId::kInteger;
        } else if (type.rfind("VARCHAR(", 0) == 0 && type.size() > 9 && type.back() == ')') {
            c.type = TypeId::kVarchar;
            std::string digits = type.substr(8, type.size() - 9);
            if (digits.empty() || digits.size() > 5 || digits.find_first_not_of("0123456789") != std::string::npos) {
                throw std::invalid_argument("bad VARCHAR length in schema: " + part);
            }
            c.length = static_cast<std::uint16_t>(std::stoi(digits));
        } else {
            throw std::invalid_argument("bad column type in schema: " + part);
        }
        if (w1.empty() && w2.empty()) {
            c.nullable = true;
        } else if (w1 == "NOT" && w2 == "NULL" && extra.empty()) {
            c.nullable = false;
        } else {
            throw std::invalid_argument("bad column definition in schema: " + part);
        }
        cols.push_back(c);
        if (comma == std::string_view::npos) break;
        start = comma + 1;
    }
    return Schema(std::move(cols));   // validates names and lengths
}


std::string Schema::Validate(const Row& row) const {
    if (row.size() != columns_.size()) {
        return "expected " + std::to_string(columns_.size()) + " values, got " + std::to_string(row.size());
    }
    for (std::size_t i = 0; i < row.size(); ++i) {
        const Column& c = columns_[i];
        const Value& v = row[i];
        if (v.is_null) {
            if (!c.nullable) return "column '" + c.name + "' is NOT NULL";
            continue;
        }
        if (v.type != c.type) {
            return "column '" + c.name + "' is " + c.TypeName() + ", got " + v.ToString();
        }
        if (c.type == TypeId::kVarchar) {
            if (v.text.size() > c.length) {
                return "value for '" + c.name + "' is longer than " + std::to_string(c.length) + " bytes";
            }
            if (v.text.find('\0') != std::string::npos) {
                return "value for '" + c.name + "' contains a NUL byte";
            }
        }
    }
    return "";
}


std::size_t Schema::MaxRowSize() const {
    std::size_t size = NullBitmapSize(columns_.size());
    for (const Column& c : columns_) {
        size += FixedSize(c) + (c.type == TypeId::kVarchar ? c.length : 0);
    }
    return size;
}


std::string EncodeRow(const Schema& schema, const Row& row) {
    std::string error = schema.Validate(row);
    if (!error.empty()) {
        throw std::invalid_argument(error);
    }
    std::size_t n = schema.NumColumns();
    std::size_t fixed_size = NullBitmapSize(n);
    for (const Column& c : schema.Columns()) fixed_size += FixedSize(c);

    std::string out(fixed_size, '\0');   // bitmap and fixed part, zeroed
    std::size_t pos = NullBitmapSize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Column& c = schema.At(i);
        const Value& v = row[i];
        if (v.is_null) {
            out[i / 8] = static_cast<char>(static_cast<unsigned char>(out[i / 8]) | (1u << (i % 8)));
        } else if (c.type == TypeId::kInteger) {
            std::uint64_t u = static_cast<std::uint64_t>(v.integer);
            for (int b = 0; b < 8; ++b) {
                out[pos + static_cast<std::size_t>(b)] = static_cast<char>((u >> (8 * b)) & 0xFF);
            }
        } else {
            // The string goes at the end; its offset and length go here.
            PutU16(&out, pos, static_cast<std::uint16_t>(out.size()));
            PutU16(&out, pos + 2, static_cast<std::uint16_t>(v.text.size()));
            out += v.text;
        }
        pos += FixedSize(c);
    }
    return out;
}


Row DecodeRow(const Schema& schema, std::string_view bytes) {
    std::size_t n = schema.NumColumns();
    std::size_t pos = NullBitmapSize(n);
    auto fail = [](const std::string& what) { throw std::runtime_error("malformed row: " + what); };

    Row row;
    row.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const Column& c = schema.At(i);
        if (pos + FixedSize(c) > bytes.size()) fail("too short");
        bool is_null = (static_cast<unsigned char>(bytes[i / 8]) >> (i % 8)) & 1u;
        if (is_null) {
            row.push_back(Value::Null());
        } else if (c.type == TypeId::kInteger) {
            std::uint64_t u = 0;
            for (int b = 7; b >= 0; --b) {
                u = (u << 8) | static_cast<unsigned char>(bytes[pos + static_cast<std::size_t>(b)]);
            }
            row.push_back(Value::Integer(static_cast<std::int64_t>(u)));
        } else {
            std::uint16_t off = GetU16(bytes, pos);
            std::uint16_t len = GetU16(bytes, pos + 2);
            if (static_cast<std::size_t>(off) + len > bytes.size() || len > c.length) fail("bad string offset");
            row.push_back(Value::Varchar(std::string(bytes.substr(off, len))));
        }
        pos += FixedSize(c);
    }
    return row;
}

}  // namespace minidb
