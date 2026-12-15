// SPDX-License-Identifier: GPL-3.0-or-later
// Import binding: reading a synthetic thunk table from guest memory, producing the binding table (data addresses,
// call tokens, unimplemented/unknown/duplicate detection), patching the slots, and calling through a token.
#include "kshim_test.hpp"

using namespace kt;

namespace {
// A synthetic thunk table as an XBE would carry it: (0x80000000 | ordinal) words, zero-terminated.
uint32_t write_thunks(Env& e, const std::vector<uint32_t>& ords) {
    const uint32_t va = e.buf(4 * static_cast<uint32_t>(ords.size() + 1));
    for (size_t i = 0; i < ords.size(); ++i) e.k.mem.wr32(va + 4 * static_cast<uint32_t>(i), kOrdinalFlag | ords[i]);
    return va;
}
}  // namespace

TEST(read_thunk_table_stops_at_terminator) {
    Env e;
    const uint32_t va = write_thunks(e, {187, 156, 14});
    const auto ords = read_thunk_table(e.k.mem, va);
    CHECK(ords.size() == 3 && ords[0] == 187 && ords[1] == 156 && ords[2] == 14);
    e.k.mem.wr32(va + 4, 0x00012345);  // an import by name: not valid for the kernel
    CHECK(read_thunk_table(e.k.mem, va)[1] == 0xFFFFFFFFu);
    CHECK(read_thunk_table(e.k.mem, va, 1).size() == 1);
}

TEST(bind_imports_resolves_functions_and_data) {
    Env e;
    const std::vector<uint32_t> ords = {187, 156, 14, 312, 322};
    const uint32_t va = write_thunks(e, ords);
    const BindingTable t = bind_imports(read_thunk_table(e.k.mem, va), va, &e.k);
    CHECK(t.ok());
    CHECK(t.entries.size() == 5);
    CHECK(t.functions == 3 && t.data == 2 && t.unimplemented == 1 && t.unknown == 0);
    CHECK(t.entries[0].value == fn_token(187) && t.entries[0].callable);
    CHECK(t.entries[1].value == e.k.data_address(156));
    CHECK(t.entries[3].info && std::string(t.entries[3].info->name) == "RtlUnwind" && !t.entries[3].callable);
    CHECK(t.problems.size() == 1 && t.problems[0].find("RtlUnwind (ordinal 312, CORE)") != std::string::npos);
    CHECK(t.entries[4].slot_va == va + 16);
    CHECK(apply_bindings(t, e.k.mem));
    CHECK(e.k.mem.rd32(va) == fn_token(187));
    CHECK(e.k.mem.rd32(va + 4) == e.k.data_address(156));
}

TEST(bind_imports_flags_unknown_and_duplicates) {
    Env e;
    const BindingTable t = bind_imports({14, 14, 0, 367, 0xFFFFFFFFu}, 0x00020000, &e.k);
    CHECK(!t.ok());
    CHECK(t.duplicates == 1 && t.unknown == 3);
    CHECK(!apply_bindings(t, e.k.mem));
    bool by_name = false;
    for (const auto& p : t.problems) by_name |= p.find("(import by name)") != std::string::npos;
    CHECK(by_name);
}

TEST(offline_binding_uses_the_table_status) {
    const BindingTable t = bind_imports({190, 156, 26}, 0x00020000, nullptr);
    CHECK(t.ok());
    CHECK(t.entries[0].callable);       // NtCreateFile: IMPL
    CHECK(t.entries[1].value == 0);     // data address unknown offline
    CHECK(!t.entries[2].callable);      // ExRaiseException: TRACE
    CHECK(t.unimplemented == 1);
}

TEST(call_tokens_dispatch_to_the_kernel) {
    Env e;
    uint32_t ord = 0;
    CHECK(is_fn_token(fn_token(1), ord) && ord == 1);
    CHECK(is_fn_token(fn_token(366), ord) && ord == 366);
    CHECK(!is_fn_token(fn_token(367), ord));
    CHECK(!is_fn_token(fn_token(5) + 2, ord));
    CHECK(!is_fn_token(0x00011000, ord));
    CHECK(fn_token(366) < kNullGuard);  // tokens can never be real guest code
    const uint32_t va = write_thunks(e, {53});  // InterlockedIncrement
    const BindingTable t = bind_imports(read_thunk_table(e.k.mem, va), va, &e.k);
    apply_bindings(t, e.k.mem);
    const uint32_t counter = e.buf(4);
    CpuRegs r = e.stack({}, counter);
    // What recompiled `call dword ptr [slot]` does: load the slot, hand the target to the ICALL resolver.
    CHECK(dispatch_icall(e.k, e.k.mem.rd32(va), r));
    CHECK(r.eax == 1 && e.k.mem.rd32(counter) == 1);
    CHECK(!dispatch_icall(e.k, 0x00011000, r));
}
