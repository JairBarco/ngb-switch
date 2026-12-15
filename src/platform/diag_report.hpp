// SPDX-License-Identifier: GPL-3.0-or-later
// Data model and JSON serialisation of ngb-diag's diag.json (what the founder sends back after running the
// diagnostics on a real console). Contains no personal data on purpose: no serial number, no console nickname, no
// account, no MAC; see docs/architecture/PLATFORM_CODE.md "diag.json".
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ngb::platform {

struct DiagRc {
    uint32_t rc = 0;      // libnx Result; 0 = success
    bool attempted = false;
};

struct DiagClock {
    std::string module;   // "cpu" | "gpu" | "emc"
    uint32_t hz = 0;
    DiagRc rc;
    std::string method;   // "clkrst" (8.0.0+) or "pcv" (older)
};

struct DiagSyscallHint { uint32_t svc = 0; std::string name; bool hinted = false; };

struct DiagJit {
    bool probed = false;
    std::vector<DiagSyscallHint> hints;
    bool own_process_handle_valid = false;
    DiagRc create;          // jitCreate
    std::string type;       // "code_memory" | "set_process_memory_permission" | "unavailable"
    DiagRc to_writable;
    DiagRc to_executable;
    bool executed = false;  // called a 1-instruction function (ret) from the executable mapping
    uint64_t exec_result = 0;
    bool rw_rx_alias_distinct = false;
};

struct DiagSpin {
    bool ran = false;
    uint64_t iterations = 0;
    std::vector<uint64_t> run_ns;   // each repetition
    uint64_t checksum = 0;
    double best_miter_per_s = 0;    // millions of iterations per second, best run
    double median_miter_per_s = 0;
};

// BENCH-1 / ADR 0009 B2: can this process reserve a 4 GB virtual window for guest RAM, back its first bytes with
// memory, and leave the rest unmapped (so out-of-range and MMIO accesses fault)?
struct DiagGuestWindow {
    bool probed = false;
    uint64_t requested = 0;        // bytes of virtual address space asked for (4 GB)
    bool reserved = false;         // a free range was found and reserved (libnx virtmem bookkeeping)
    uint64_t base = 0;             // address of the reserved range (ASLR: differs per run)
    bool range_free = false;       // svcQueryMemory: the whole range was unmapped before backing it
    std::string backing;           // "code_memory_owner" | "none"
    uint64_t backed_bytes = 0;     // bytes mapped at the window base (guest RAM)
    DiagRc create;                 // svcCreateCodeMemory
    DiagRc map;                    // svcControlCodeMemory(MapOwner, RW) at the window base
    bool tail_unmapped = false;    // svcQueryMemory: [base + backed, base + requested) still unmapped after backing
    bool rw_ok = false;            // wrote and read back the first and last word of the backed part
    bool b2_load_ok = false;       // `ldr w, [xbase, wN, uxtw]` (the B2 access form) read the expected value
    DiagRc unmap;                  // UnmapOwner at the end
};

// MEM-1 / ADR 0018: does the libnx exception handler see a fault in the guest window, can the MMIO fault core
// serve it from a device and resume the thread with a modified register context, and what does a fault cost?
struct DiagMmioFault {
    bool probed = false;
    bool handler_entered = false;  // __libnx_exception_handler ran at least once
    uint32_t error_desc = 0;       // ThreadExceptionDump.error_desc of the first fault
    uint64_t fault_addr = 0;       // FAR of the first fault, relative to the window base (0 = not reported)
    std::string first_result;      // mem::to_string(FaultResult) of the first fault
    bool resumed = false;          // execution continued after the faulting load
    bool load_ok = false;          // the faulting load returned the device value
    bool store_ok = false;         // the faulting store reached the device
    uint64_t faults_handled = 0;
    uint32_t timed_iterations = 0;
    double ns_per_fault = 0;       // faulting load, mean over timed_iterations (emulator: relative only)
    double ns_per_direct_call = 0; // the same device read through MmioBus::read (the lift-time slow path)
};

struct DiagInput {
    uint32_t style_set = 0;
    bool connected = false, handheld = false;
    std::string mapped_summary;
};

struct DiagReport {
    std::string tool = "ngb-diag";
    std::string tool_version;
    int schema_version = 2;  // 2: guest_window and mmio_fault sections
    // system
    std::string firmware_display;       // "18.1.0"
    uint32_t fw_major = 0, fw_minor = 0, fw_micro = 0;
    std::string fw_platform;
    uint32_t hos_version = 0;           // hosversionGet()
    std::string applet_type;
    std::string operation_mode;         // handheld | docked
    std::string performance_mode;       // from appletGetPerformanceMode
    std::string launch_mode;            // application | applet | unknown  (appletGetAppletType)
    std::vector<DiagClock> clocks;
    // cpu
    uint64_t core_mask = 0;
    int core_count = 0;
    uint64_t priority_mask = 0;
    int priority_min = -1, priority_max = -1;
    int main_thread_priority = -1;
    uint64_t tick_freq = 0;
    // memory (bytes)
    uint64_t mem_total = 0, mem_used = 0, mem_total_non_system = 0, mem_used_non_system = 0;
    uint64_t mem_system_resource_total = 0, mem_heap_region_size = 0, mem_alias_region_size = 0, mem_aslr_region_size = 0,
             mem_stack_region_size = 0;
    DiagJit jit;
    DiagSpin spin;
    DiagGuestWindow window;
    DiagMmioFault fault;
    DiagInput input;
    std::vector<std::string> notes;   // human-readable warnings from the run (e.g. "pcv unavailable")
};

std::string to_json(const DiagReport& r);

// Median of a non-empty list of rates (helper shared with the app and tests).
double median_of(std::vector<double> v);

}  // namespace ngb::platform
