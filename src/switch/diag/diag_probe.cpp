// SPDX-License-Identifier: GPL-3.0-or-later
#include "diag_probe.hpp"

#include <stdio.h>
#include <string.h>

#include <switch.h>

#include "spin.hpp"

namespace ngb::diag {

using platform::DiagReport;

static const char* applet_type_name(AppletType t) {
    switch (t) {
        case AppletType_Application: return "application";
        case AppletType_SystemApplet: return "system_applet";
        case AppletType_LibraryApplet: return "library_applet";
        case AppletType_OverlayApplet: return "overlay_applet";
        case AppletType_SystemApplication: return "system_application";
        default: return "other";
    }
}

void probe_system(DiagReport& r) {
    r.hos_version = hosversionGet();
    const AppletType at = appletGetAppletType();
    r.applet_type = applet_type_name(at);
    // The Album/applet launch path gives too little memory (PLATFORM_LAYER.md section 6): record which one this is.
    r.launch_mode = at == AppletType_Application ? "application" : (at == AppletType_LibraryApplet ? "applet" : "unknown");
    r.operation_mode = appletGetOperationMode() == AppletOperationMode_Console ? "docked" : "handheld";
    const ApmPerformanceMode pm = appletGetPerformanceMode();
    r.performance_mode = pm == ApmPerformanceMode_Boost ? "boost" : (pm == ApmPerformanceMode_Normal ? "normal" : "invalid");

    const Result rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            r.fw_major = fw.major; r.fw_minor = fw.minor; r.fw_micro = fw.micro;
            r.firmware_display = fw.display_version;
            r.fw_platform = fw.platform;
        } else {
            r.notes.push_back("setsysGetFirmwareVersion failed");
        }
        setsysExit();
    } else {
        char b[64];
        snprintf(b, sizeof b, "setsysInitialize failed rc=0x%x", rc);
        r.notes.push_back(b);
    }
    if (r.firmware_display.empty()) {
        char b[24];
        snprintf(b, sizeof b, "%u.%u.%u", (hosversionGet() >> 16) & 0xFF, (hosversionGet() >> 8) & 0xFF, hosversionGet() & 0xFF);
        r.firmware_display = b;
    }
}

void probe_clocks(DiagReport& r) {
    struct M { const char* name; PcvModule pcv; PcvModuleId id; };
    const M mods[] = {{"cpu", PcvModule_CpuBus, PcvModuleId_CpuBus},
                      {"gpu", PcvModule_GPU, PcvModuleId_GPU},
                      {"emc", PcvModule_EMC, PcvModuleId_EMC}};
    if (hosversionAtLeast(8, 0, 0)) {
        Result rc = clkrstInitialize();
        for (const M& m : mods) {
            platform::DiagClock c;
            c.module = m.name; c.method = "clkrst"; c.rc.attempted = true;
            if (R_FAILED(rc)) { c.rc.rc = rc; r.clocks.push_back(c); continue; }
            ClkrstSession s;
            Result orc = clkrstOpenSession(&s, m.id, 3);  // 3 as used by official sysmodules (libnx doc)
            if (R_SUCCEEDED(orc)) {
                u32 hz = 0;
                c.rc.rc = clkrstGetClockRate(&s, &hz);   // read only
                if (R_SUCCEEDED(c.rc.rc)) c.hz = hz;
                clkrstCloseSession(&s);
            } else {
                c.rc.rc = orc;
            }
            r.clocks.push_back(c);
        }
        if (R_SUCCEEDED(rc)) clkrstExit();
    } else {
        Result rc = pcvInitialize();
        for (const M& m : mods) {
            platform::DiagClock c;
            c.module = m.name; c.method = "pcv"; c.rc.attempted = true;
            if (R_FAILED(rc)) { c.rc.rc = rc; r.clocks.push_back(c); continue; }
            u32 hz = 0;
            c.rc.rc = pcvGetClockRate(m.pcv, &hz);
            if (R_SUCCEEDED(c.rc.rc)) c.hz = hz;
            r.clocks.push_back(c);
        }
        if (R_SUCCEEDED(rc)) pcvExit();
    }
}

static bool info(uint64_t* out, u32 id0, u64 id1 = 0) {
    return R_SUCCEEDED(svcGetInfo(out, id0, CUR_PROCESS_HANDLE, id1));
}

void probe_cpu(DiagReport& r) {
    uint64_t v = 0;
    if (info(&v, InfoType_CoreMask)) {
        r.core_mask = v;
        r.core_count = __builtin_popcountll(v);
    } else {
        r.notes.push_back("svcGetInfo(CoreMask) failed");
    }
    if (info(&v, InfoType_PriorityMask)) {
        r.priority_mask = v;
        r.priority_min = v ? __builtin_ctzll(v) : -1;
        r.priority_max = v ? 63 - __builtin_clzll(v) : -1;
    } else {
        r.notes.push_back("svcGetInfo(PriorityMask) failed");
    }
    s32 prio = -1;
    if (R_SUCCEEDED(svcGetThreadPriority(&prio, CUR_THREAD_HANDLE))) r.main_thread_priority = prio;
    r.tick_freq = armGetSystemTickFreq();
}

void probe_memory(DiagReport& r) {
    uint64_t v = 0;
    if (info(&v, InfoType_TotalMemorySize)) r.mem_total = v;
    if (info(&v, InfoType_UsedMemorySize)) r.mem_used = v;
    if (hosversionAtLeast(6, 0, 0)) {
        if (info(&v, InfoType_TotalNonSystemMemorySize)) r.mem_total_non_system = v;
        if (info(&v, InfoType_UsedNonSystemMemorySize)) r.mem_used_non_system = v;
    }
    if (hosversionAtLeast(3, 0, 0) && info(&v, InfoType_SystemResourceSizeTotal)) r.mem_system_resource_total = v;
    if (info(&v, InfoType_HeapRegionSize)) r.mem_heap_region_size = v;
    if (info(&v, InfoType_AliasRegionSize)) r.mem_alias_region_size = v;
    if (hosversionAtLeast(2, 0, 0)) {
        if (info(&v, InfoType_AslrRegionSize)) r.mem_aslr_region_size = v;
        if (info(&v, InfoType_StackRegionSize)) r.mem_stack_region_size = v;
    }
}

// Generated code used for the execute test: `mov x0, #0x2a ; ret` (AArch64). Our own two instructions.
static const uint32_t kCode[2] = {0xD2800540u, 0xD65F03C0u};

void probe_jit(DiagReport& r, void (*before_exec)(void*), void* ctx) {
    platform::DiagJit& j = r.jit;
    j.probed = true;
    const struct { unsigned svc; const char* name; } hints[] = {
        {0x4B, "svcCreateCodeMemory"}, {0x4C, "svcControlCodeMemory"},
        {0x73, "svcSetProcessMemoryPermission"}, {0x77, "svcMapProcessCodeMemory"}, {0x78, "svcUnmapProcessCodeMemory"}};
    for (const auto& h : hints) j.hints.push_back({h.svc, h.name, envIsSyscallHinted(h.svc)});
    j.own_process_handle_valid = envGetOwnProcessHandle() != INVALID_HANDLE;

    Jit jit;
    memset(&jit, 0, sizeof jit);
    j.create.attempted = true;
    j.create.rc = jitCreate(&jit, 0x1000);
    if (R_FAILED(j.create.rc)) {
        j.type = "unavailable";
        return;
    }
    j.type = jit.type == JitType_CodeMemory ? "code_memory" : "set_process_memory_permission";
    j.rw_rx_alias_distinct = jitGetRwAddr(&jit) != jitGetRxAddr(&jit);

    j.to_writable.attempted = true;
    j.to_writable.rc = jitTransitionToWritable(&jit);
    if (R_SUCCEEDED(j.to_writable.rc)) {
        memcpy(jitGetRwAddr(&jit), kCode, sizeof kCode);
        j.to_executable.attempted = true;
        j.to_executable.rc = jitTransitionToExecutable(&jit);  // libnx flushes D-cache / invalidates I-cache here
        if (R_SUCCEEDED(j.to_executable.rc)) {
            if (before_exec) before_exec(ctx);  // persist "mapping ok, execution not yet confirmed" first
            typedef uint64_t (*Fn)(void);
            Fn f = reinterpret_cast<Fn>(jitGetRxAddr(&jit));
            j.exec_result = f();
            j.executed = j.exec_result == 0x2a;
        }
    }
    jitClose(&jit);
}

bool run_spin(DiagReport& r, uint64_t iterations, int repeats) {
    platform::DiagSpin& s = r.spin;
    s.iterations = iterations;
    std::vector<double> rates;
    for (int i = 0; i < repeats; ++i) {
        const u64 t0 = armGetSystemTick();
        s.checksum = platform::spin_workload(iterations);
        const u64 t1 = armGetSystemTick();
        const u64 ns = armTicksToNs(t1 - t0);
        if (ns == 0) return false;
        s.run_ns.push_back(ns);
        rates.push_back(static_cast<double>(iterations) / (static_cast<double>(ns) / 1e9) / 1e6);
    }
    s.ran = true;
    for (double v : rates) if (v > s.best_miter_per_s) s.best_miter_per_s = v;
    s.median_miter_per_s = platform::median_of(rates);
    return true;
}

}  // namespace ngb::diag
