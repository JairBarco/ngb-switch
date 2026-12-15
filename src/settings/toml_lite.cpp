// SPDX-License-Identifier: GPL-3.0-or-later
#include "toml_lite.hpp"

#include <cctype>
#include <cerrno>
#include <cstdlib>

namespace ngb::toml_lite {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) --b;
    return s.substr(a, b - a);
}

bool valid_key(const std::string& k) {
    if (k.empty()) return false;
    for (char c : k)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) return false;
    return true;
}

// Parses the value part (already trimmed of leading space). Strips trailing comment.
bool parse_value(const std::string& in, Value& v, std::string& err) {
    if (in.empty()) { err = "missing value"; return false; }
    if (in[0] == '"') {
        std::string out;
        size_t i = 1;
        for (; i < in.size(); ++i) {
            char c = in[i];
            if (c == '\\') {
                if (++i >= in.size()) { err = "bad escape"; return false; }
                switch (in[i]) {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    default: err = "unsupported escape"; return false;
                }
            } else if (c == '"') {
                break;
            } else {
                out += c;
            }
        }
        if (i >= in.size()) { err = "unterminated string"; return false; }
        std::string rest = trim(in.substr(i + 1));
        if (!rest.empty() && rest[0] != '#') { err = "unexpected text after string"; return false; }
        v.type = Value::Type::String; v.s = out;
        return true;
    }
    if (in[0] == '\'') {
        size_t e = in.find('\'', 1);
        if (e == std::string::npos) { err = "unterminated string"; return false; }
        std::string rest = trim(in.substr(e + 1));
        if (!rest.empty() && rest[0] != '#') { err = "unexpected text after string"; return false; }
        v.type = Value::Type::String; v.s = in.substr(1, e - 1);
        return true;
    }
    if (in[0] == '[' || in[0] == '{') { err = "arrays and inline tables are not supported"; return false; }
    std::string tok = in;
    size_t h = tok.find('#');
    if (h != std::string::npos) tok = tok.substr(0, h);
    tok = trim(tok);
    if (tok == "true") { v.type = Value::Type::Bool; v.b = true; return true; }
    if (tok == "false") { v.type = Value::Type::Bool; v.b = false; return true; }
    if (tok.empty()) { err = "missing value"; return false; }
    std::string clean;
    for (char c : tok) if (c != '_') clean += c;
    char* end = nullptr;
    bool floaty = clean.find_first_of(".eE") != std::string::npos;
    errno = 0;
    if (!floaty) {
        long long n = std::strtoll(clean.c_str(), &end, 10);
        if (end && *end == '\0' && errno == 0) { v.type = Value::Type::Int; v.i = n; return true; }
    } else {
        double d = std::strtod(clean.c_str(), &end);
        if (end && *end == '\0' && errno == 0) { v.type = Value::Type::Float; v.f = d; return true; }
    }
    err = "unrecognised value '" + tok + "'";
    return false;
}

}  // namespace

ParseResult parse(const std::string& text) {
    ParseResult r;
    r.doc.tables[""];
    std::string cur;
    int lineno = 0;
    size_t pos = 0;
    auto fail = [&](const std::string& m) {
        r.ok = false;
        r.error = "line " + std::to_string(lineno) + ": " + m;
    };
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? text.size() + 1 : nl + 1;
        ++lineno;
        if (lineno == 1 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line = line.substr(3);  // BOM
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {
            if (line.size() > 1 && line[1] == '[') { fail("array of tables is not supported"); return r; }
            size_t e = line.find(']');
            if (e == std::string::npos) { fail("unterminated table header"); return r; }
            std::string rest = trim(line.substr(e + 1));
            if (!rest.empty() && rest[0] != '#') { fail("unexpected text after table header"); return r; }
            std::string name = trim(line.substr(1, e - 1));
            if (!valid_key(name)) { fail("invalid table name"); return r; }
            if (r.doc.tables.count(name)) { fail("duplicate table [" + name + "]"); return r; }
            r.doc.tables[name];
            cur = name;
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) { fail("expected key = value"); return r; }
        std::string key = trim(line.substr(0, eq));
        if (!valid_key(key)) { fail("invalid key '" + key + "'"); return r; }
        Value v;
        v.line = lineno;
        std::string err;
        if (!parse_value(trim(line.substr(eq + 1)), v, err)) { fail(err); return r; }
        Table& t = r.doc.tables[cur];
        if (t.count(key)) { fail("duplicate key '" + key + "'"); return r; }
        t[key] = v;
    }
    return r;
}

std::string quote(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"') o += "\\\"";
        else if (c == '\\') o += "\\\\";
        else if (c == '\n') o += "\\n";
        else if (c == '\t') o += "\\t";
        else o += c;
    }
    return o + "\"";
}

}  // namespace ngb::toml_lite
