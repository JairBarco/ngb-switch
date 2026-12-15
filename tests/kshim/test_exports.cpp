// SPDX-License-Identifier: GPL-3.0-or-later
// The export table as data: no duplicates, covers ordinals 1..366 exactly, consistent columns, and the table's
// status column matches what the shim actually implements (bridges, data exports).
#include <cstring>
#include <set>
#include <string>

#include "kshim_test.hpp"

using namespace kt;

TEST(table_covers_1_to_366_without_duplicates) {
    std::set<uint32_t> ords;
    std::set<std::string> names;
    uint32_t prev = 0;
    for (const ExportInfo* e = exports_begin(); e != exports_end(); ++e) {
        CHECK(ords.insert(e->ordinal).second);
        CHECK(names.insert(e->name).second);
        CHECK(e->ordinal == prev + 1);  // sorted, no gaps
        prev = e->ordinal;
    }
    CHECK(export_count() == 366);
    CHECK(ords.size() == 366);
    CHECK(*ords.begin() == kFirstOrdinal);
    CHECK(*ords.rbegin() == kLastOrdinal);
    for (uint32_t o = 1; o <= 366; ++o) CHECK(ords.count(o) == 1);
}

TEST(columns_are_consistent) {
    for (const ExportInfo* e = exports_begin(); e != exports_end(); ++e) {
        if (e->kind == ExpKind::DATA) {
            CHECK(e->cc == ExpCc::NONE);
            CHECK(e->argbytes == 0);
            CHECK(e->status == ExpStatus::DATA);
        } else {
            CHECK(e->cc != ExpCc::NONE);
            CHECK(e->status != ExpStatus::DATA);
            CHECK(e->argbytes % 4 == 0);
            if (e->cc == ExpCc::CDECL) CHECK(e->argbytes == 0);
        }
        CHECK(std::strlen(e->name) > 0);
    }
}

TEST(well_known_ordinals) {
    CHECK(std::string(export_name(1)) == "AvGetSavedDataAddress");
    CHECK(std::string(export_name(156)) == "KeTickCount");
    CHECK(std::string(export_name(187)) == "NtClose");
    CHECK(std::string(export_name(190)) == "NtCreateFile");
    CHECK(std::string(export_name(322)) == "XboxHardwareInfo");
    CHECK(std::string(export_name(366)) == "HalWriteSMCScratchRegister");
    CHECK(std::string(export_name(0)) == "?");
    CHECK(std::string(export_name(367)) == "?");
    CHECK(find_export("NtReadFile")->ordinal == 219);
    CHECK(find_export("NtReadFile")->argbytes == 32);
    CHECK(find_export("KfRaiseIrql")->cc == ExpCc::FAST);
    CHECK(find_export("DbgPrint")->cc == ExpCc::CDECL);
    CHECK(find_export("KeSetTimer")->argbytes == 16);  // LARGE_INTEGER by value
    CHECK(find_export("NoSuchExport") == nullptr);
    CHECK(find_export(9999) == nullptr);
}

TEST(status_column_matches_the_implementation) {
    Env env;
    uint32_t impl = 0, stub = 0, fwd = 0, data = 0, trace = 0;
    std::set<uint32_t> data_vas;
    for (const ExportInfo* e = exports_begin(); e != exports_end(); ++e) {
        switch (e->status) {
            case ExpStatus::IMPL: case ExpStatus::STUB: case ExpStatus::FWD:
                if (!env.k.has_bridge(e->ordinal)) std::printf("  no bridge for %s\n", e->name);
                CHECK(env.k.has_bridge(e->ordinal));
                (e->status == ExpStatus::IMPL ? impl : e->status == ExpStatus::STUB ? stub : fwd)++;
                break;
            case ExpStatus::TRACE:
                if (env.k.has_bridge(e->ordinal)) std::printf("  TRACE export has a bridge: %s\n", e->name);
                CHECK(!env.k.has_bridge(e->ordinal));
                ++trace;
                break;
            case ExpStatus::DATA:
                CHECK(env.k.data_address(e->ordinal) != 0);
                CHECK(!env.k.has_bridge(e->ordinal));
                CHECK(data_vas.insert(env.k.data_address(e->ordinal)).second);
                ++data;
                break;
        }
    }
    std::printf("  exports: %u IMPL, %u STUB, %u FWD, %u DATA, %u TRACE\n", impl, stub, fwd, data, trace);
    CHECK(impl + stub + fwd + data + trace == 366);
}

TEST(core_tier_is_mostly_covered) {
    uint32_t core = 0, core_missing = 0;
    for (const ExportInfo* e = exports_begin(); e != exports_end(); ++e) {
        if (e->tier != ExpTier::CORE) continue;
        ++core;
        if (e->status == ExpStatus::TRACE) {
            ++core_missing;
            std::printf("  CORE but TRACE: %s (%u)\n", e->name, e->ordinal);
        }
    }
    std::printf("  CORE exports: %u, not implemented: %u\n", core, core_missing);
    CHECK(core > 80);
    CHECK(core_missing <= 2);  // RtlUnwind (SEH, owned by the recompiler) is the known gap
}

TEST(to_string_helpers) {
    CHECK(std::string(to_string(ExpKind::DATA)) == "DATA");
    CHECK(std::string(to_string(ExpCc::FAST)) == "FAST");
    CHECK(std::string(to_string(ExpCat::RTL)) == "RTL");
    CHECK(std::string(to_string(ExpTier::COMMON)) == "COMMON");
    CHECK(std::string(to_string(ExpStatus::TRACE)) == "TRACE");
}
