// SPDX-License-Identifier: GPL-3.0-or-later
// The xboxkrnl.exe export table (exports.def) as C++ data: lookup by ordinal and by name.
#pragma once
#include <cstdint>
#include <string_view>

namespace ngb::kshim {

enum class ExpKind : uint8_t { FN, DATA };
enum class ExpCc : uint8_t { STD, FAST, CDECL, NONE };
enum class ExpCat : uint8_t { AV, DBG, EX, FSC, HAL, IO, KE, MM, NT, OB, PHY, PS, RTL, XBOX, XE, XC, PORT };
enum class ExpTier : uint8_t { CORE, COMMON, RARE };
enum class ExpStatus : uint8_t { IMPL, STUB, FWD, DATA, TRACE };

struct ExportInfo {
    uint16_t ordinal;
    const char* name;
    ExpKind kind;
    ExpCc cc;
    uint8_t argbytes;
    ExpCat cat;
    ExpTier tier;
    ExpStatus status;
};

constexpr uint32_t kFirstOrdinal = 1, kLastOrdinal = 366;

const ExportInfo* exports_begin();
const ExportInfo* exports_end();
size_t export_count();
const ExportInfo* find_export(uint32_t ordinal);  // nullptr if unknown
const ExportInfo* find_export(std::string_view name);
const char* export_name(uint32_t ordinal);         // "?" if unknown

const char* to_string(ExpKind);
const char* to_string(ExpCc);
const char* to_string(ExpCat);
const char* to_string(ExpTier);
const char* to_string(ExpStatus);

}  // namespace ngb::kshim
