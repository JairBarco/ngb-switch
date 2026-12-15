// SPDX-License-Identifier: GPL-3.0-or-later
#include "json_writer.hpp"

#include <cmath>
#include <cstdio>

namespace ngb::platform {

std::string JsonWriter::escape(std::string_view s) {
    std::string r;
    for (char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"': r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\r': r += "\\r"; break;
            case '\t': r += "\\t"; break;
            default:
                if (c < 0x20 || c == 0x7F) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); r += b; }
                else r += ch;
        }
    }
    return r;
}

void JsonWriter::newline() {
    out_ += '\n';
    out_.append(stack_.size() * 2, ' ');
}

void JsonWriter::before_value() {
    started_ = true;
    if (after_key_) { after_key_ = false; return; }
    if (!stack_.empty()) {
        if (stack_.back().has_items) out_ += ',';
        stack_.back().has_items = true;
        newline();
    }
}

JsonWriter& JsonWriter::begin_object() { before_value(); out_ += '{'; stack_.push_back({true, false}); return *this; }
JsonWriter& JsonWriter::begin_array() { before_value(); out_ += '['; stack_.push_back({false, false}); return *this; }
JsonWriter& JsonWriter::end_object() {
    const bool items = !stack_.empty() && stack_.back().has_items;
    if (!stack_.empty()) stack_.pop_back();
    if (items) newline();
    out_ += '}';
    return *this;
}
JsonWriter& JsonWriter::end_array() {
    const bool items = !stack_.empty() && stack_.back().has_items;
    if (!stack_.empty()) stack_.pop_back();
    if (items) newline();
    out_ += ']';
    return *this;
}
JsonWriter& JsonWriter::key(std::string_view k) {
    if (!stack_.empty()) {
        if (stack_.back().has_items) out_ += ',';
        stack_.back().has_items = true;
        newline();
    }
    out_ += '"' + escape(k) + "\": ";
    after_key_ = true;
    return *this;
}
JsonWriter& JsonWriter::value(std::string_view s) { before_value(); out_ += '"' + escape(s) + '"'; return *this; }
JsonWriter& JsonWriter::value(bool b) { before_value(); out_ += b ? "true" : "false"; return *this; }
JsonWriter& JsonWriter::value(int64_t v) { before_value(); out_ += std::to_string(v); return *this; }
JsonWriter& JsonWriter::value(uint64_t v) { before_value(); out_ += std::to_string(v); return *this; }
JsonWriter& JsonWriter::value(double v) {
    before_value();
    if (!std::isfinite(v)) { out_ += "null"; return *this; }
    char b[48];
    std::snprintf(b, sizeof b, "%.6g", v);
    out_ += b;
    return *this;
}
JsonWriter& JsonWriter::null() { before_value(); out_ += "null"; return *this; }
JsonWriter& JsonWriter::hex(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v));
    return value(std::string_view(b));
}

}  // namespace ngb::platform
