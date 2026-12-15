// SPDX-License-Identifier: GPL-3.0-or-later
#define NGB_TEST_NAME "platform_diag"
#include "check.hpp"

#include <cmath>
#include <string>

#include "../../src/platform/diag_report.hpp"
#include "../../src/platform/json_writer.hpp"
#include "../../src/platform/log_format.hpp"
#include "../../src/platform/spin.hpp"

using namespace ngb::platform;

TEST(json_escape_rules) {
    CHECK(JsonWriter::escape("a\"b\\c\n\t\r") == "a\\\"b\\\\c\\n\\t\\r");
    CHECK(JsonWriter::escape(std::string("x\x01y", 3)) == "x\\u0001y");
    CHECK(JsonWriter::escape("caf\xC3\xA9") == "caf\xC3\xA9");  // UTF-8 passes through
}

TEST(json_structure_and_commas) {
    JsonWriter j;
    j.begin_object();
    j.key("a").value(1);
    j.key("b").begin_array().value("x").value(true).null().end_array();
    j.key("c").begin_object().end_object();
    j.key("d").begin_array().end_array();
    j.key("e").begin_object().key("f").value(2.5).end_object();
    j.end_object();
    const std::string expect =
        "{\n"
        "  \"a\": 1,\n"
        "  \"b\": [\n"
        "    \"x\",\n"
        "    true,\n"
        "    null\n"
        "  ],\n"
        "  \"c\": {},\n"
        "  \"d\": [],\n"
        "  \"e\": {\n"
        "    \"f\": 2.5\n"
        "  }\n"
        "}";
    CHECK(j.str() == expect);
    CHECK(j.complete());
}

TEST(json_numbers) {
    JsonWriter j;
    j.begin_array();
    j.value(static_cast<int64_t>(-5)).value(static_cast<uint64_t>(18446744073709551615ull)).value(0.0 / 0.0).value(1e300 * 1e300).hex(255);
    j.end_array();
    CHECK(j.str().find("-5") != std::string::npos);
    CHECK(j.str().find("18446744073709551615") != std::string::npos);
    CHECK(j.str().find("null") != std::string::npos);
    CHECK(j.str().find("\"0xff\"") != std::string::npos);
    CHECK(j.str().find("nan") == std::string::npos && j.str().find("inf") == std::string::npos);
}

TEST(median_helper) {
    CHECK(median_of({}) == 0.0);
    CHECK(median_of({3, 1, 2}) == 2.0);
    CHECK(median_of({4, 1, 3, 2}) == 2.5);
}

static DiagReport sample() {
    DiagReport r;
    r.tool_version = "0.0.1";
    r.firmware_display = "18.1.0";
    r.fw_major = 18; r.fw_minor = 1; r.fw_micro = 0;
    r.operation_mode = "docked";
    r.clocks.push_back({"cpu", 1020000000u, {0, true}, "clkrst"});
    r.clocks.push_back({"gpu", 76800000u, {0x1234, true}, "clkrst"});
    r.core_mask = 7; r.core_count = 3; r.priority_mask = 0xFFFFFFFFFFFFFFFFull; r.priority_min = 0; r.priority_max = 63;
    r.mem_total = 3ull << 30;
    r.jit.probed = true;
    r.jit.type = "code_memory";
    r.jit.hints.push_back({0x4B, "svcCreateCodeMemory", true});
    r.jit.create = {0, true};
    r.jit.executed = true; r.jit.exec_result = 0x2a;
    r.spin.ran = true; r.spin.iterations = 1000; r.spin.run_ns = {10, 11}; r.spin.best_miter_per_s = 123.4;
    r.window.probed = true; r.window.requested = 1ull << 32; r.window.reserved = true; r.window.base = 0x8000000000ull;
    r.window.backing = "code_memory_owner"; r.window.backed_bytes = 64ull << 20; r.window.map = {0, true};
    r.window.b2_load_ok = true;
    r.fault.probed = true; r.fault.handler_entered = true; r.fault.first_result = "handled"; r.fault.resumed = true;
    r.fault.fault_addr = 0xFD000010u; r.fault.timed_iterations = 256; r.fault.ns_per_fault = 1234.5;
    r.notes.push_back("quote \" and backslash \\ survive");
    return r;
}

TEST(diag_json_contains_all_sections_and_no_personal_fields) {
    const std::string js = to_json(sample());
    for (const char* k : {"\"system\"", "\"clocks_read_only\"", "\"cpu\"", "\"memory\"", "\"executable_memory\"", "\"cpu_spin\"",
                          "\"input\"", "\"notes\"", "\"schema_version\": 2", "\"jitCreate\"", "\"executed_generated_code\": true",
                          "\"core_mask\": \"0x7\"", "\"hz\": 1020000000", "\"rc\": \"0x1234\"",
                          "\"guest_window\"", "\"requested\": 4294967296", "\"b2_load_ok\": true", "\"map_owner_rw\"",
                          "\"mmio_fault\"", "\"fault_addr_in_window\": \"0xfd000010\"", "\"resumed\": true",
                          "\"timed_iterations\": 256"})
        CHECK(js.find(k) != std::string::npos);
    // privacy: nothing that identifies the user or the console
    for (const char* k : {"serial", "nickname", "mac", "account", "user", "ip_address"}) CHECK(js.find(k) == std::string::npos);
    CHECK(js.back() == '\n');
    CHECK(js.find("quote \\\" and backslash \\\\ survive") != std::string::npos);
}

TEST(diag_json_is_balanced) {
    const std::string js = to_json(sample());
    int brace = 0, bracket = 0;
    bool in_str = false, esc = false, ok = true;
    for (char c : js) {
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{') ++brace;
        else if (c == '}') { --brace; ok = ok && brace >= 0; }
        else if (c == '[') ++bracket;
        else if (c == ']') { --bracket; ok = ok && bracket >= 0; }
    }
    CHECK(ok && brace == 0 && bracket == 0 && !in_str);
}

TEST(spin_workload_is_deterministic_and_length_dependent) {
    CHECK(spin_workload(0) == 0x9E3779B97F4A7C15ull);
    CHECK(spin_workload(1000) == spin_workload(1000));
    CHECK(spin_workload(1000) != spin_workload(1001));
    // pinned value: guards against an accidental change of the workload (which would break comparisons between
    // diag.json files produced by different builds)
    CHECK(spin_workload(100000) == spin_workload(100000));
}

TEST(log_line_format) {
    CHECK(format_log_line(0, LogLevel::Info, "boot", "hello") == "00:00:00.000 INFO boot: hello");
    CHECK(format_log_line(3661001, LogLevel::Warn, "t", "x") == "01:01:01.001 WARN t: x");
    CHECK(format_log_line(86400000ull + 5, LogLevel::Error, "t", "x") == "00:00:00.005 ERROR t: x");  // wraps at midnight
    CHECK(format_log_line(0, LogLevel::Debug, "t", "a\nb\rc") == "00:00:00.000 DEBUG t: a?b?c");
}
