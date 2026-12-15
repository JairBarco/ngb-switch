// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal TOML-subset reader used by the settings library. Original code, no third-party source.
// Supported: comments, [table] headers, key = value with bool / integer / float / string
// (basic "..." with \" \\ \n \t escapes, and literal '...'). Not supported (reported as errors):
// arrays, inline tables, dotted keys, multi-line strings, dates.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ngb::toml_lite {

struct Value {
    enum class Type { Bool, Int, Float, String } type = Type::String;
    bool b = false;
    std::int64_t i = 0;
    double f = 0.0;
    std::string s;
    int line = 0;
};

using Table = std::map<std::string, Value>;

struct Document {
    std::map<std::string, Table> tables;  // "" is the root table
    Table& root() { return tables[""]; }
};

struct ParseResult {
    Document doc;
    bool ok = true;
    std::string error;  // "line N: message" when !ok
};

ParseResult parse(const std::string& text);

// Quote a string as a TOML basic string.
std::string quote(const std::string& s);

}  // namespace ngb::toml_lite
