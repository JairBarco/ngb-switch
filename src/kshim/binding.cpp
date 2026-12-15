// SPDX-License-Identifier: GPL-3.0-or-later
#include "binding.hpp"

#include <set>

#include "kernel.hpp"

namespace ngb::kshim {

bool is_fn_token(uint32_t va, uint32_t& ordinal) {
    if (va < fn_token(kFirstOrdinal) || va > fn_token(kLastOrdinal) || (va - kFnTokenBase) % 4) return false;
    ordinal = (va - kFnTokenBase) / 4;
    return true;
}

std::vector<uint32_t> read_thunk_table(GuestMemory& mem, uint32_t thunk_va, uint32_t max_entries) {
    std::vector<uint32_t> out;
    for (uint32_t i = 0; i < max_entries; ++i) {
        if (!mem.valid(thunk_va + 4 * i, 4)) break;
        const uint32_t v = mem.rd32(thunk_va + 4 * i);
        if (!v) break;
        out.push_back((v & kOrdinalFlag) ? (v & ~kOrdinalFlag) : 0xFFFFFFFFu);  // non-ordinal import: invalid
    }
    return out;
}

BindingTable bind_imports(const std::vector<uint32_t>& ordinals, uint32_t thunk_va, const Kernel* k) {
    BindingTable t;
    std::set<uint32_t> seen;
    for (size_t i = 0; i < ordinals.size(); ++i) {
        BoundImport b;
        b.slot = static_cast<uint32_t>(i);
        b.slot_va = thunk_va + 4 * static_cast<uint32_t>(i);
        b.ordinal = ordinals[i];
        b.info = find_export(b.ordinal);
        if (!seen.insert(b.ordinal).second) {
            ++t.duplicates;
            t.problems.push_back("slot " + std::to_string(i) + ": ordinal " + std::to_string(b.ordinal) + " imported twice");
        }
        if (!b.info) {
            ++t.unknown;
            t.problems.push_back("slot " + std::to_string(i) + ": unknown kernel ordinal " +
                                 (b.ordinal == 0xFFFFFFFFu ? std::string("(import by name)") : std::to_string(b.ordinal)));
            t.entries.push_back(b);
            continue;
        }
        if (b.info->kind == ExpKind::DATA) {
            ++t.data;
            b.value = k ? k->data_address(b.ordinal) : 0;
        } else {
            ++t.functions;
            b.value = fn_token(b.ordinal);
            b.callable = k ? k->has_bridge(b.ordinal) : b.info->status != ExpStatus::TRACE;
            if (!b.callable) {
                ++t.unimplemented;
                t.problems.push_back("slot " + std::to_string(i) + ": " + b.info->name + " (ordinal " +
                                     std::to_string(b.ordinal) + ", " + to_string(b.info->tier) +
                                     ") is not implemented and will fail loudly if called");
            }
        }
        t.entries.push_back(b);
    }
    return t;
}

bool apply_bindings(const BindingTable& t, GuestMemory& mem) {
    if (!t.ok()) return false;
    for (const auto& b : t.entries) {
        if (!mem.valid(b.slot_va, 4)) return false;
        mem.wr32(b.slot_va, b.value);
    }
    return true;
}

bool dispatch_icall(Kernel& k, uint32_t target, CpuRegs& regs) {
    uint32_t ordinal;
    if (!is_fn_token(target, ordinal)) return false;
    k.call(ordinal, regs);
    return true;
}

}  // namespace ngb::kshim
