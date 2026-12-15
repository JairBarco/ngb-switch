// SPDX-License-Identifier: GPL-3.0-or-later
// Import binding: the XBE kernel thunk table is a zero-terminated array of (0x80000000 | ordinal) words at the
// address the XBE header gives (tools/ngbtool/xbe.py reads it offline). At load time every slot is replaced:
//   data export -> the guest VA of the variable in the kernel data area
//   function    -> a call token, kFnTokenBase + 4 * ordinal, which the recompiler's indirect-call resolver passes
//                  to dispatch_icall(); tokens sit in the never-mapped NULL guard [0, 64 KB) so they can never
//                  collide with guest code or data
// The same table is produced offline by `tools/ngb bind-imports` from exports.def, so unimplemented imports are
// known before anything runs. Design: docs/architecture/KERNEL_SHIM.md section 8.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "exports.hpp"
#include "guest_mem.hpp"

namespace ngb::kshim {

class Kernel;
struct CpuRegs;

constexpr uint32_t kOrdinalFlag = 0x80000000u;
constexpr uint32_t kFnTokenBase = 0x0000E000u;
inline uint32_t fn_token(uint32_t ordinal) { return kFnTokenBase + 4 * ordinal; }
bool is_fn_token(uint32_t va, uint32_t& ordinal);

struct BoundImport {
    uint32_t slot = 0;      // index in the thunk table
    uint32_t slot_va = 0;   // guest VA of the slot
    uint32_t ordinal = 0;
    const ExportInfo* info = nullptr;  // nullptr: unknown ordinal
    uint32_t value = 0;     // what the slot receives
    bool callable = false;  // function with a bridge (IMPL/STUB/FWD)
};

struct BindingTable {
    std::vector<BoundImport> entries;
    uint32_t functions = 0, data = 0, unimplemented = 0, unknown = 0, duplicates = 0;
    std::vector<std::string> problems;  // one line per unknown/unimplemented/duplicate import
    bool ok() const { return unknown == 0 && duplicates == 0; }  // unimplemented imports are allowed but listed
};

// Reads the raw thunk table (stops at the zero terminator; at most max_entries).
std::vector<uint32_t> read_thunk_table(GuestMemory& mem, uint32_t thunk_va, uint32_t max_entries = 1024);
// ordinals: thunk order. `k` supplies data-export addresses and bridge availability (nullptr: offline, from the
// table status only, data values 0).
BindingTable bind_imports(const std::vector<uint32_t>& ordinals, uint32_t thunk_va, const Kernel* k);
// Writes every slot value into guest memory. False if a slot is not writable guest memory or the table is not ok().
bool apply_bindings(const BindingTable& t, GuestMemory& mem);
// Recompiler hook: if `target` is a kernel call token, perform the call and return true.
bool dispatch_icall(Kernel& k, uint32_t target, CpuRegs& regs);

}  // namespace ngb::kshim
