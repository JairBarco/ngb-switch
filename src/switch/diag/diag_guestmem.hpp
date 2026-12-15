// SPDX-License-Identifier: GPL-3.0-or-later
// ngb-diag guest-memory probes (synthetic only, no game data):
//   probe_guest_window: BENCH-1 / ADR 0009 B2. Reserve a 4 GB virtual window, back its first 64 MB (the Xbox RAM
//                       size) with memory, check the rest stays unmapped and that the B2 access form works.
//   probe_mmio_fault:   MEM-1 / ADR 0018. Fault on purpose inside the unmapped part of the window, at the NV2A base
//                       0xFD000000, serve the access from a synthetic MmioBus device through the libnx exception
//                       handler and the platform-neutral fault core (src/platform/mem), resume, and time it.
// Both only touch memory this process maps for itself; nothing changes console state.
#pragma once
#include <stdint.h>

#include "diag_report.hpp"

namespace ngb::diag {

struct GuestWindowState {
    void* base = nullptr;          // reserved range (requested bytes)
    void* reservation = nullptr;   // VirtmemReservation*
    void* backing = nullptr;       // heap block given to the code memory object
    uint32_t code_mem = 0;         // Handle
    uint64_t backed = 0;
};

// Fills r.window. Returns true when a window was reserved (it may still be unbacked); then close_guest_window()
// must be called.
bool probe_guest_window(platform::DiagReport& r, GuestWindowState& s);
// Needs a reserved window. `before_fault(ctx)` runs right before the first deliberate fault so the caller can persist
// the report (a fault the handler cannot resume ends the process).
void probe_mmio_fault(platform::DiagReport& r, GuestWindowState& s, void (*before_fault)(void*), void* ctx);
void close_guest_window(platform::DiagReport& r, GuestWindowState& s);

}  // namespace ngb::diag
