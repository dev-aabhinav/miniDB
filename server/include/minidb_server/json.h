#pragma once

// A small JSON writer (M7).
//
// The API only ever SENDS structured JSON; requests carry plain SQL text or
// query parameters. So a writer is all we need: no parser, no dependency.
//
//   JsonWriter w;
//   w.BeginObject();
//   w.Key("ok"); w.Bool(true);
//   w.Key("rows"); w.BeginArray(); w.Int(1); w.String("ann"); w.EndArray();
//   w.EndObject();
//   w.Str()  ->  {"ok":true,"rows":[1,"ann"]}
//
// Commas are inserted automatically (the writer remembers, per open
// container, whether something was already written in it). Strings are
// escaped as JSON requires, and bytes that are not valid UTF-8 (a VARCHAR
// can hold any bytes) are replaced by U+FFFD so the output is always valid.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "minidb/schema.h"

namespace minidb {
namespace server {

class JsonWriter {
public:
    void BeginObject();
    void EndObject();
    void BeginArray();
    void EndArray();
    void Key(std::string_view key);

    void String(std::string_view s);
    void Int(std::int64_t v);
    void Uint(std::uint64_t v);
    void Double(double v);   // finite values; NaN / infinity become null
    void Bool(bool v);
    void Null();
    void Val(const Value& v);   // a SQL value: null, number or string

    const std::string& Str() const { return out_; }

private:
    void Separate();   // the comma before a value, if needed

    std::string out_;
    std::vector<bool> has_item_;   // per open container: something written already?
    bool after_key_ = false;
};

// `s` as a JSON string literal, quotes included.
std::string JsonQuote(std::string_view s);

}  // namespace server
}  // namespace minidb
