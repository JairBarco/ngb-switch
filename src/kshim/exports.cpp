// SPDX-License-Identifier: GPL-3.0-or-later
#include "exports.hpp"

#include <cstring>

namespace ngb::kshim {

namespace {
#define KX(ord, Name, kind, cc, argbytes, cat, tier, status) \
    {ord, #Name, ExpKind::kind, ExpCc::cc, argbytes, ExpCat::cat, ExpTier::tier, ExpStatus::status},
constexpr ExportInfo kTable[] = {
#include "exports.def"
};
#undef KX
constexpr size_t kCount = sizeof(kTable) / sizeof(kTable[0]);
}  // namespace

const ExportInfo* exports_begin() { return kTable; }
const ExportInfo* exports_end() { return kTable + kCount; }
size_t export_count() { return kCount; }

const ExportInfo* find_export(uint32_t ordinal) {
    // Rows are in ordinal order with no gaps (tests enforce it), but do not rely on that here.
    if (ordinal >= kFirstOrdinal && ordinal <= kCount && kTable[ordinal - 1].ordinal == ordinal) return &kTable[ordinal - 1];
    for (const auto& e : kTable)
        if (e.ordinal == ordinal) return &e;
    return nullptr;
}

const ExportInfo* find_export(std::string_view name) {
    for (const auto& e : kTable)
        if (name == e.name) return &e;
    return nullptr;
}

const char* export_name(uint32_t ordinal) {
    const ExportInfo* e = find_export(ordinal);
    return e ? e->name : "?";
}

const char* to_string(ExpKind k) { return k == ExpKind::FN ? "FN" : "DATA"; }
const char* to_string(ExpCc c) {
    switch (c) {
        case ExpCc::STD: return "STD";
        case ExpCc::FAST: return "FAST";
        case ExpCc::CDECL: return "CDECL";
        case ExpCc::NONE: return "NONE";
    }
    return "?";
}
const char* to_string(ExpCat c) {
    static const char* const n[] = {"AV", "DBG", "EX", "FSC", "HAL", "IO", "KE", "MM", "NT",
                                    "OB", "PHY", "PS", "RTL", "XBOX", "XE", "XC", "PORT"};
    return n[static_cast<int>(c)];
}
const char* to_string(ExpTier t) {
    static const char* const n[] = {"CORE", "COMMON", "RARE"};
    return n[static_cast<int>(t)];
}
const char* to_string(ExpStatus s) {
    static const char* const n[] = {"IMPL", "STUB", "FWD", "DATA", "TRACE"};
    return n[static_cast<int>(s)];
}

}  // namespace ngb::kshim
