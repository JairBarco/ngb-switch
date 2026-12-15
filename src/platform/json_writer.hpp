// SPDX-License-Identifier: GPL-3.0-or-later
// Tiny dependency-free JSON writer (pretty-printed, 2-space indent) for diag.json.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ngb::platform {

class JsonWriter {
public:
    JsonWriter& begin_object();
    JsonWriter& end_object();
    JsonWriter& begin_array();
    JsonWriter& end_array();
    JsonWriter& key(std::string_view k);   // inside an object, before a value
    JsonWriter& value(std::string_view s);
    JsonWriter& value(const char* s) { return value(std::string_view(s)); }
    JsonWriter& value(bool b);
    JsonWriter& value(int64_t v);
    JsonWriter& value(uint64_t v);
    JsonWriter& value(int v) { return value(static_cast<int64_t>(v)); }
    JsonWriter& value(unsigned v) { return value(static_cast<uint64_t>(v)); }
    JsonWriter& value(double v);           // NaN/Inf become null
    JsonWriter& null();
    JsonWriter& hex(uint64_t v);           // "0x..." string
    const std::string& str() const { return out_; }
    bool complete() const { return stack_.empty() && started_; }
    static std::string escape(std::string_view s);

private:
    struct Level { bool object; bool has_items; };
    void before_value();
    void newline();
    std::string out_;
    std::vector<Level> stack_;
    bool after_key_ = false;
    bool started_ = false;
};

}  // namespace ngb::platform
