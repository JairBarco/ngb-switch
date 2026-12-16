// SPDX-License-Identifier: GPL-3.0-or-later
#include "input_script.hpp"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <sstream>

namespace ngb::platform {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool to_int(const std::string& s, int64_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (*end || v < 0) return false;
    out = v;
    return true;
}

// "<axis>=<v>" with v in -1..1 (sticks) or "<button>=<v>" with v in 0..1 (analog buttons and triggers): a partial
// deflection or press. Plain decimal only ("0.5", "-.25", "1"); anything else is rejected.
bool to_fraction(const std::string& s, double lo, double& out) {
    if (s.empty() || s.size() > 12) return false;
    for (char c : s)
        if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.' && c != '-') return false;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (*end || !(v >= lo && v <= 1.0)) return false;
    out = v;
    return true;
}

bool add_valued(const std::string& name, const std::string& val, XboxPad& p) {
    static const struct { const char* n; int a; } kAnalog[] = {
        {"a", XA_A}, {"b", XA_B}, {"x", XA_X}, {"y", XA_Y}, {"black", XA_BLACK}, {"white", XA_WHITE},
        {"lt", XA_LT}, {"rt", XA_RT},
    };
    double v = 0;
    for (const auto& e : kAnalog) {
        if (name != e.n) continue;
        if (!to_fraction(val, 0.0, v)) return false;
        p.analog[e.a] = static_cast<uint8_t>(v * 255.0 + 0.5);
        return true;
    }
    int16_t* axis = name == "lx" ? &p.lx : name == "ly" ? &p.ly : name == "rx" ? &p.rx : name == "ry" ? &p.ry : nullptr;
    if (!axis || !to_fraction(val, -1.0, v)) return false;
    // -1 -> -32768, +1 -> 32767, 0 stays 0 (a zero value is "not deflected" for the merge in state()).
    *axis = static_cast<int16_t>(v < 0 ? v * 32768.0 - 0.5 : v * 32767.0 + 0.5);
    return true;
}

bool add_control(const std::string& name, XboxPad& p) {
    const size_t eq = name.find('=');
    if (eq != std::string::npos) return add_valued(name.substr(0, eq), name.substr(eq + 1), p);
    static const struct { const char* n; uint16_t d; int a; } kTable[] = {
        {"start", XB_START, -1}, {"back", XB_BACK, -1}, {"ls", XB_LEFT_THUMB, -1}, {"rs", XB_RIGHT_THUMB, -1},
        {"up", XB_DPAD_UP, -1}, {"down", XB_DPAD_DOWN, -1}, {"left", XB_DPAD_LEFT, -1}, {"right", XB_DPAD_RIGHT, -1},
        {"a", 0, XA_A}, {"b", 0, XA_B}, {"x", 0, XA_X}, {"y", 0, XA_Y}, {"black", 0, XA_BLACK},
        {"white", 0, XA_WHITE}, {"lt", 0, XA_LT}, {"rt", 0, XA_RT},
    };
    for (const auto& e : kTable) {
        if (name != e.n) continue;
        if (e.a < 0) p.buttons |= e.d;
        else p.analog[e.a] = 0xFF;
        return true;
    }
    if (name.size() == 3 && (name[2] == '+' || name[2] == '-')) {
        const int16_t v = name[2] == '+' ? 32767 : -32768;
        if (name.compare(0, 2, "lx") == 0) { p.lx = v; return true; }
        if (name.compare(0, 2, "ly") == 0) { p.ly = v; return true; }
        if (name.compare(0, 2, "rx") == 0) { p.rx = v; return true; }
        if (name.compare(0, 2, "ry") == 0) { p.ry = v; return true; }
    }
    return false;
}

bool parse_controls(const std::string& s, XboxPad& p) {
    // Names are '+'-joined; a stick name ends in its own sign, so "lx+" splits as {"lx", ""} and "lx++a" as
    // {"lx", "", "a"}: an empty piece after a stick axis is that axis's '+'.
    std::vector<std::string> parts;
    size_t i = 0;
    for (;;) {
        const size_t j = s.find('+', i);
        parts.push_back(s.substr(i, j == std::string::npos ? std::string::npos : j - i));
        if (j == std::string::npos) break;
        i = j + 1;
    }
    for (size_t k = 0; k < parts.size(); ++k) {
        std::string name = parts[k];
        if ((name == "lx" || name == "ly" || name == "rx" || name == "ry") && k + 1 < parts.size() && parts[k + 1].empty()) {
            name += '+';
            ++k;
        }
        if (!add_control(name, p)) return false;
    }
    return true;
}

}  // namespace

bool InputScript::parse(const std::string& text, std::string& err) {
    std::vector<ScriptedPress> out;
    unsigned ports = 1;
    int64_t last_at = 0;
    std::istringstream in(text);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        std::istringstream ls(lower(line));
        std::vector<std::string> f;
        for (std::string w; ls >> w;) f.push_back(w);
        if (f.empty()) continue;
        ScriptedPress p;
        bool ok;
        size_t ci;
        // "+<ms>" as the time of a timed line: relative to the previous timed line's time (0 for the first).
        bool rel = false;
        if (f[0] != "repeat" && f[0].size() > 1 && f[0][0] == '+') {
            rel = true;
            f[0].erase(0, 1);
        }
        if (f[0] == "repeat") {
            ok = f.size() >= 4 && to_int(f[1], p.every_ms) && p.every_ms > 0 && to_int(f[2], p.hold_ms);
            ci = 3;
            if (ok && f.size() >= 5) ok = to_int(f[4], p.at_ms);
            int64_t port = 0;
            if (ok && f.size() >= 6) ok = to_int(f[5], port) && port < 4, p.port = static_cast<unsigned>(port);
            ok = ok && f.size() <= 6;
        } else {
            ok = f.size() >= 3 && to_int(f[0], p.at_ms) && to_int(f[1], p.hold_ms);
            if (ok && rel) ok = p.at_ms <= INT64_MAX - last_at, p.at_ms += last_at;
            if (ok) last_at = p.at_ms;
            ci = 2;
            int64_t port = 0;
            if (ok && f.size() >= 4) ok = to_int(f[3], port) && port < 4, p.port = static_cast<unsigned>(port);
            ok = ok && f.size() <= 4;
        }
        if (!ok || !parse_controls(f[ci], p.pad)) {
            err = "input script line " + std::to_string(n) + ": expected '[+]<at_ms> <hold_ms> <controls> [port]' or "
                  "'repeat <every_ms> <hold_ms> <controls> [from_ms] [port]'";
            return false;
        }
        ports |= 1u << p.port;
        out.push_back(p);
    }
    presses_ = std::move(out);
    ports_ = ports;
    return true;
}

XboxPad InputScript::state(unsigned port, int64_t t) const {
    XboxPad r;
    for (const ScriptedPress& p : presses_) {
        if (p.port != port || t < p.at_ms) continue;
        const int64_t rel = p.every_ms > 0 ? (t - p.at_ms) % p.every_ms : t - p.at_ms;
        if (rel >= p.hold_ms) continue;
        r.buttons |= p.pad.buttons;
        for (int i = 0; i < XA_COUNT; ++i)
            if (p.pad.analog[i] > r.analog[i]) r.analog[i] = p.pad.analog[i];
        if (p.pad.lx) r.lx = p.pad.lx;
        if (p.pad.ly) r.ly = p.pad.ly;
        if (p.pad.rx) r.rx = p.pad.rx;
        if (p.pad.ry) r.ry = p.pad.ry;
    }
    return r;
}

}  // namespace ngb::platform
