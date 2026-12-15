// SPDX-License-Identifier: GPL-3.0-or-later
// Log line format from PLATFORM_LAYER.md section 8: "HH:MM:SS.mmm LEVEL tag: message".
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace ngb::platform {

enum class LogLevel : uint8_t { Error, Warn, Info, Debug };
const char* to_string(LogLevel);
// ms_of_day since midnight (or since start when no RTC is read). Message control characters are replaced by '?',
// so a log line is always exactly one line.
std::string format_log_line(uint64_t ms_of_day, LogLevel level, std::string_view tag, std::string_view message);

}  // namespace ngb::platform
