#include "minidb_server/json.h"

#include <cmath>
#include <cstdio>

namespace minidb {
namespace server {

namespace {

// Length of the valid UTF-8 sequence starting at s[i], or 0 if invalid.
std::size_t Utf8Length(std::string_view s, std::size_t i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    std::size_t n;
    std::uint32_t cp;
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) {
        n = 2;
        cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        cp = c & 0x07;
    } else {
        return 0;   // a continuation byte or 0xF8..0xFF cannot start a character
    }
    if (i + n > s.size()) return 0;
    for (std::size_t k = 1; k < n; ++k) {
        unsigned char cc = static_cast<unsigned char>(s[i + k]);
        if ((cc & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (cc & 0x3F);
    }
    // Overlong encodings, UTF-16 surrogates and values past U+10FFFF are invalid.
    if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) || (n == 4 && cp < 0x10000)) return 0;
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) return 0;
    return n;
}

}  // namespace


std::string JsonQuote(std::string_view s) {
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"': out += "\\\""; ++i; continue;
            case '\\': out += "\\\\"; ++i; continue;
            case '\n': out += "\\n"; ++i; continue;
            case '\r': out += "\\r"; ++i; continue;
            case '\t': out += "\\t"; ++i; continue;
            default: break;
        }
        if (c < 0x20) {   // other control characters: \u00XX
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
            ++i;
            continue;
        }
        std::size_t n = Utf8Length(s, i);
        if (n == 0) {
            out += "\xEF\xBF\xBD";   // U+FFFD REPLACEMENT CHARACTER
            ++i;
        } else {
            out.append(s.substr(i, n));
            i += n;
        }
    }
    return out + "\"";
}


void JsonWriter::Separate() {
    if (after_key_) {
        after_key_ = false;   // a value right after its key: no comma
        return;
    }
    if (!has_item_.empty()) {
        if (has_item_.back()) out_ += ',';
        has_item_.back() = true;
    }
}

void JsonWriter::BeginObject() {
    Separate();
    out_ += '{';
    has_item_.push_back(false);
}

void JsonWriter::EndObject() {
    out_ += '}';
    has_item_.pop_back();
}

void JsonWriter::BeginArray() {
    Separate();
    out_ += '[';
    has_item_.push_back(false);
}

void JsonWriter::EndArray() {
    out_ += ']';
    has_item_.pop_back();
}

void JsonWriter::Key(std::string_view key) {
    Separate();
    out_ += JsonQuote(key);
    out_ += ':';
    after_key_ = true;
}

void JsonWriter::String(std::string_view s) {
    Separate();
    out_ += JsonQuote(s);
}

void JsonWriter::Int(std::int64_t v) {
    Separate();
    out_ += std::to_string(v);
}

void JsonWriter::Uint(std::uint64_t v) {
    Separate();
    out_ += std::to_string(v);
}

void JsonWriter::Double(double v) {
    Separate();
    if (!std::isfinite(v)) {
        out_ += "null";
        return;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", v);
    out_ += buf;
}

void JsonWriter::Bool(bool v) {
    Separate();
    out_ += v ? "true" : "false";
}

void JsonWriter::Null() {
    Separate();
    out_ += "null";
}

void JsonWriter::Val(const Value& v) {
    if (v.is_null) {
        Null();
    } else if (v.type == TypeId::kInteger) {
        // JSON numbers lose precision above 2^53 in JavaScript; integers
        // beyond that are sent as strings so the browser shows them exactly.
        const std::int64_t kSafe = (std::int64_t{1} << 53);
        if (v.integer > kSafe || v.integer < -kSafe) {
            String(std::to_string(v.integer));
        } else {
            Int(v.integer);
        }
    } else {
        String(v.text);
    }
}

}  // namespace server
}  // namespace minidb
