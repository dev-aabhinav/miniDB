#include "minidb/key_codec.h"

#include <stdexcept>

#include "minidb/b_plus_tree_page.h"   // EncodeInt64Key, kMaxKeySize

namespace minidb {

namespace {

constexpr std::size_t kSuffixSize = 8;

std::size_t PayloadSize(const Column& c) { return c.type == TypeId::kInteger ? 8 : c.length; }

}  // namespace


IndexKeyCodec::IndexKeyCodec(const Schema& schema, std::vector<std::size_t> key_columns, bool unique)
    : key_columns_(std::move(key_columns)), unique_(unique), key_size_(kSuffixSize) {
    if (key_columns_.empty()) {
        throw std::invalid_argument("an index needs at least one column");
    }
    for (std::size_t i = 0; i < key_columns_.size(); ++i) {
        if (key_columns_[i] >= schema.NumColumns()) {
            throw std::invalid_argument("index column out of range");
        }
        for (std::size_t j = 0; j < i; ++j) {
            if (key_columns_[j] == key_columns_[i]) {
                throw std::invalid_argument("index column repeated");
            }
        }
        columns_.push_back(schema.At(key_columns_[i]));
        key_size_ += 1 + PayloadSize(columns_.back());
    }
    if (key_size_ > static_cast<std::size_t>(kMaxKeySize)) {
        throw std::invalid_argument("index key would be " + std::to_string(key_size_) + " bytes; the limit is " +
                                    std::to_string(kMaxKeySize));
    }
}


void IndexKeyCodec::AppendColumn(std::string* out, std::size_t key_pos, const Value& v) const {
    const Column& c = columns_[key_pos];
    if (v.is_null) {
        out->push_back('\x00');
        out->append(PayloadSize(c), '\0');
        return;
    }
    if (v.type != c.type) {
        throw std::invalid_argument("index key value has the wrong type for column '" + c.name + "'");
    }
    out->push_back('\x01');
    if (c.type == TypeId::kInteger) {
        *out += EncodeInt64Key(v.integer);
    } else {
        if (v.text.size() > c.length) {
            throw std::invalid_argument("index key string longer than its column");
        }
        *out += v.text;
        out->append(c.length - v.text.size(), '\0');   // pad: see the header comment
    }
}


std::string IndexKeyCodec::Encode(const Row& row, RID rid) const {
    std::string key;
    key.reserve(key_size_);
    bool any_null = false;
    for (std::size_t i = 0; i < key_columns_.size(); ++i) {
        const Value& v = row.at(key_columns_[i]);
        any_null = any_null || v.is_null;
        AppendColumn(&key, i, v);
    }
    if (unique_ && !any_null) {
        key.append(kSuffixSize, '\0');           // equal values -> equal keys -> refused
    } else {
        key += EncodeInt64Key(rid.Pack());       // every entry distinct
    }
    return key;
}


std::string IndexKeyCodec::Prefix(const std::vector<Value>& values) const {
    if (values.size() > key_columns_.size()) {
        throw std::invalid_argument("more bound values than index columns");
    }
    std::string out;
    for (std::size_t i = 0; i < values.size(); ++i) {
        AppendColumn(&out, i, values[i]);
    }
    return out;
}


std::string IndexKeyCodec::LowerBound(const std::vector<Value>& values) const {
    std::string key = Prefix(values);
    key.append(key_size_ - key.size(), '\x00');
    return key;
}


std::string IndexKeyCodec::UpperBound(const std::vector<Value>& values) const {
    std::string key = Prefix(values);
    key.append(key_size_ - key.size(), '\xff');
    return key;
}

IndexKeyCodec::Decoded IndexKeyCodec::Decode(std::string_view key) const {
    Decoded out;
    std::size_t pos = 0;
    for (const Column& c : columns_) {
        bool present = key.at(pos) != '\0';
        ++pos;
        std::size_t width = PayloadSize(c);
        if (!present) {
            out.values.push_back(Value::Null());
        } else if (c.type == TypeId::kInteger) {
            out.values.push_back(Value::Integer(DecodeInt64Key(key.data() + pos)));
        } else {
            std::string_view s = key.substr(pos, width);
            std::size_t end = s.find('\0');   // padding starts at the first NUL (strings contain none)
            out.values.push_back(Value::Varchar(std::string(s.substr(0, end))));
        }
        pos += width;
    }
    std::string_view suffix = key.substr(pos, kSuffixSize);
    if (suffix.find_first_not_of('\0') != std::string_view::npos) {
        out.rid = RID::Unpack(DecodeInt64Key(suffix.data()));
    }
    return out;
}

}  // namespace minidb
