// SPDX-License-Identifier: GPL-3.0-or-later
#include "log_format.hpp"

#include <cstdio>

namespace ngb::platform {

const char* to_string(LogLevel l) {
    switch (l) {
        case LogLevel::Error: return "ERROR";
        case LogLevel::Warn: return "WARN";
        case LogLevel::Info: return "INFO";
        case LogLevel::Debug: return "DEBUG";
    }
    return "?";
}

std::string format_log_line(uint64_t ms, LogLevel level, std::string_view tag, std::string_view message) {
    const uint64_t d = ms % 86400000ull;
    char head[40];
    std::snprintf(head, sizeof head, "%02u:%02u:%02u.%03u %s ", static_cast<unsigned>(d / 3600000),
                  static_cast<unsigned>(d / 60000 % 60), static_cast<unsigned>(d / 1000 % 60), static_cast<unsigned>(d % 1000),
                  to_string(level));
    std::string s = head;
    s.append(tag);
    s += ": ";
    for (char c : message) s += (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) ? '?' : c;
    return s;
}

}  // namespace ngb::platform
