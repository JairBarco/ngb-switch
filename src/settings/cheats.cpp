// SPDX-License-Identifier: GPL-3.0-or-later
#include "cheats.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

#include "toml_lite.hpp"

namespace ngb::cheats {
namespace {

bool is_id_char(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-'; }

bool parse_patch(const std::string& s, Patch* out, std::string* why) {
    const std::size_t eq = s.find('=');
    if (eq == std::string::npos) { *why = "expected ADDRESS=bytes"; return false; }
    std::string a = s.substr(0, eq);
    a.erase(std::remove_if(a.begin(), a.end(), [](unsigned char c) { return std::isspace(c); }), a.end());
    if (a.rfind("0x", 0) == 0 || a.rfind("0X", 0) == 0) a = a.substr(2);
    if (a.empty() || a.size() > 8 || !std::all_of(a.begin(), a.end(), [](unsigned char c) { return std::isxdigit(c); })) {
        *why = "bad address";
        return false;
    }
    out->addr = static_cast<std::uint32_t>(std::strtoul(a.c_str(), nullptr, 16));
    out->bytes.clear();
    std::string hex;
    for (char c : s.substr(eq + 1))
        if (!std::isspace(static_cast<unsigned char>(c))) hex += c;
    if (hex.empty() || hex.size() % 2 != 0 || !std::all_of(hex.begin(), hex.end(), [](unsigned char c) { return std::isxdigit(c); })) {
        *why = "bytes must be whole hex bytes";
        return false;
    }
    if (hex.size() / 2 > kMaxPatchBytes) { *why = "too many bytes"; return false; }
    for (std::size_t i = 0; i < hex.size(); i += 2) out->bytes.push_back(static_cast<std::uint8_t>(std::strtoul(hex.substr(i, 2).c_str(), nullptr, 16)));
    return true;
}

std::size_t chars(const std::string& s) {
    std::size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}

}  // namespace

Table parse(const std::string& text) {
    Table t;
    const toml_lite::ParseResult pr = toml_lite::parse(text);
    if (!pr.ok) {
        t.warnings.push_back("cheats.toml: " + pr.error);
        return t;
    }
    for (const auto& kv : pr.doc.tables) {
        const std::string& name = kv.first;
        const toml_lite::Table& table = kv.second;
        if (name.empty()) continue;
        if (name.rfind("cheat_", 0) != 0) { t.warnings.push_back("[" + name + "]: unknown table, ignored"); continue; }
        const std::string rest = name.substr(6);
        const std::size_t us = rest.find('_');
        std::string disc = us == std::string::npos ? "" : rest.substr(0, us);
        const std::string id = us == std::string::npos ? "" : rest.substr(us + 1);
        const bool hex = !disc.empty() && std::all_of(disc.begin(), disc.end(), [](unsigned char c) { return std::isxdigit(c); });
        if (!hex || id.empty() || !std::all_of(id.begin(), id.end(), [](char c) { return is_id_char(c) || c == '_'; })) {
            t.warnings.push_back("[" + name + "]: expected [cheat_<hex disc hash>_<id>], skipped");
            continue;
        }
        std::transform(disc.begin(), disc.end(), disc.begin(), [](unsigned char c) { return std::tolower(c); });
        Row row;
        row.id = id;
        bool bad = false;
        auto str = [&](const char* k, std::string* out) {
            auto it = table.find(k);
            if (it == table.end()) return false;
            if (it->second.type != toml_lite::Value::Type::String) { t.warnings.push_back("[" + name + "] " + k + ": expected a string"); bad = true; return false; }
            *out = it->second.s;
            return true;
        };
        if (!str("label", &row.label) || row.label.empty()) { t.warnings.push_back("[" + name + "]: label missing, skipped"); continue; }
        str("help", &row.help);
        if (chars(row.label) > kMaxLabelChars || chars(row.help) > kMaxHelpChars) { t.warnings.push_back("[" + name + "]: label or help too long, skipped"); continue; }
        if (auto it = table.find("order"); it != table.end() && it->second.type == toml_lite::Value::Type::Int) row.order = static_cast<int>(it->second.i);
        for (std::size_t k = 0; k < kMaxPatches && !bad; ++k) {
            const std::string key = "patch" + std::to_string(k);
            std::string v;
            if (!str(key.c_str(), &v)) break;
            Patch p;
            std::string why;
            if (!parse_patch(v, &p, &why)) { t.warnings.push_back("[" + name + "] " + key + ": " + why + ", row skipped"); bad = true; break; }
            row.patches.push_back(std::move(p));
        }
        if (bad) continue;
        if (row.patches.empty()) { t.warnings.push_back("[" + name + "]: no patch0, skipped"); continue; }
        auto& v = t.by_disc[disc];
        if (v.size() >= kMaxRows) { t.warnings.push_back("[" + name + "]: more than " + std::to_string(kMaxRows) + " rows for this disc, skipped"); continue; }
        v.push_back(std::move(row));
    }
    for (auto& kv : t.by_disc)
        std::stable_sort(kv.second.begin(), kv.second.end(), [](const Row& a, const Row& b) { return a.order != b.order ? a.order < b.order : a.id < b.id; });
    return t;
}

Table load_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return parse(text);
}

const std::vector<Row>& rows_for(const Table& t, const std::string& disc_hash) {
    static const std::vector<Row> none;
    std::string k = disc_hash;
    std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return std::tolower(c); });
    auto it = t.by_disc.find(k);
    return it == t.by_disc.end() ? none : it->second;
}

bool Engine::apply(std::size_t i) {
    if (applied_[i]) return true;
    saved_[i].clear();
    for (const Patch& p : rows_[i].patches) {
        std::vector<std::uint8_t> orig(p.bytes.size());
        if (!guest_.read(p.addr, orig.data(), orig.size())) { saved_[i].clear(); return false; }
        saved_[i].push_back(std::move(orig));
    }
    std::size_t done = 0;
    for (const Patch& p : rows_[i].patches) {
        if (!guest_.write(p.addr, p.bytes.data(), p.bytes.size())) break;
        ++done;
    }
    if (done != rows_[i].patches.size()) {   // roll back what was written
        for (std::size_t k = 0; k < done; ++k) guest_.write(rows_[i].patches[k].addr, saved_[i][k].data(), saved_[i][k].size());
        saved_[i].clear();
        return false;
    }
    applied_[i] = true;
    order_.push_back(i);
    tainted_ = true;
    return true;
}

void Engine::unwind(std::size_t i) {
    // reverse order inside the row: overlapping patches restore the oldest bytes last
    for (std::size_t k = rows_[i].patches.size(); k-- > 0;) guest_.write(rows_[i].patches[k].addr, saved_[i][k].data(), saved_[i][k].size());
    saved_[i].clear();
    applied_[i] = false;
}

void Engine::revert(std::size_t i) {
    if (i >= applied_.size() || !applied_[i]) return;
    // Rows that overlap saved each other's patched bytes as "originals", so taking one out of the middle would leave stale
    // bytes. Unwind the newer rows and this one in reverse application order, then apply the newer ones again.
    std::vector<std::size_t> later;
    while (!order_.empty()) {
        const std::size_t r = order_.back();
        order_.pop_back();
        unwind(r);
        if (r == i) break;
        later.push_back(r);
    }
    for (auto it = later.rbegin(); it != later.rend(); ++it) apply(*it);
}

bool Engine::set_master(bool on) {
    if (on == master_) return true;
    master_ = on;
    bool all = true;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        if (on) {
            if (on_[i] && !apply(i)) { on_[i] = false; all = false; }
        }
    }
    if (!on) {
        while (!order_.empty()) {   // off: newest first
            const std::size_t r = order_.back();
            order_.pop_back();
            unwind(r);
        }
    }
    return all;
}

bool Engine::set_row(std::size_t i, bool on) {
    if (i >= rows_.size()) return false;
    on_[i] = on;
    if (!master_) return true;
    if (on) {
        if (!apply(i)) { on_[i] = false; return false; }
    } else {
        revert(i);
    }
    return true;
}

std::size_t Engine::active_count() const {
    std::size_t n = 0;
    for (std::size_t i = 0; i < rows_.size(); ++i) n += row_on(i);
    return n;
}

void Engine::kill() {
    while (!order_.empty()) {
        const std::size_t r = order_.back();
        order_.pop_back();
        unwind(r);
    }
    master_ = false;
}

}  // namespace ngb::cheats
