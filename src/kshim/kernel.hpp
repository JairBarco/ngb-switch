// SPDX-License-Identifier: GPL-3.0-or-later
// The kernel shim: one object that owns the guest memory window, memory manager, pool, object manager and the
// kernel data area, and implements the xboxkrnl.exe exports as typed methods named after the exports.
// Every pointer argument is a 32-bit guest VA; structures are read and written through GuestMemory.
// The thunk-ABI entry point (call()) lives in dispatch.cpp; the export table in exports.def.
// Design: docs/architecture/KERNEL_SHIM.md; decision: docs/adr/0015-kernel-shim.md.
#pragma once
#include <atomic>
#include <bitset>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../platform/path_map.hpp"
#include "diag.hpp"
#include "exports.hpp"
#include "guest_mem.hpp"
#include "mm.hpp"
#include "ob.hpp"
#include "pool.hpp"
#include "sched_iface.h"
#include "status.hpp"
#include "io_worker.hpp"
#include "vfs.hpp"

namespace ngb::kshim {

// Well-known object-directory pseudo-handles (nxdk lib/xboxkrnl/xboxkrnl.h: ObDosDevicesDirectory() = (HANDLE)-3,
// ObWin32NamedObjectsDirectory() = (HANDLE)-4), accepted as OBJECT_ATTRIBUTES.RootDirectory.
constexpr uint32_t kObDosDevicesDirectory = 0xFFFFFFFDu, kObWin32NamedObjectsDirectory = 0xFFFFFFFCu;

// EEPROM value indices for ExQueryNonVolatileSetting (nxdk xboxkrnl.h; Cxbx-Reloaded agrees).
namespace xc {
constexpr uint32_t TIMEZONE_BIAS = 0, LANGUAGE = 7, VIDEO = 8, AUDIO = 9, P_CONTROL_GAMES = 0xA,
                   P_CONTROL_PASSWORD = 0xB, P_CONTROL_MOVIES = 0xC, MISC = 0x11, DVD_REGION = 0x12,
                   FACTORY_AV_REGION = 0x103, FACTORY_GAME_REGION = 0x104;
}  // namespace xc

struct KernelConfig {
    uint32_t window = 128u << 20;  // guest VA window backed on the host
    uint32_t ram = 64u << 20;      // Xbox retail RAM
    platform::PathRoots roots;     // SD layout (src/platform/path_map.hpp)
    uint64_t boot_time = 0;        // NT system time at boot; 0 = 2005-01-01 00:00 UTC (deterministic default)
    std::string image_path = "\\Device\\CdRom0\\default.xbe";  // XeImageFileName
    uint16_t version[4] = {1, 0, 5838, 1};  // XboxKrnlVersion: a common retail kernel (unverified for this title)
    uint32_t hardware_flags = 0;   // XboxHardwareInfo.Flags: 0 = retail, no devkit/arcade bits
    uint8_t gpu_revision = 0, mcp_revision = 0;  // unverified; 0 = unknown
    uint32_t perf_frequency = 3375000;  // KeQueryPerformanceFrequency (Cxbx-Reloaded value, 1 source)
    uint32_t tray_state = 0x60;    // HalReadSMCTrayState: 0x10 open, 0x40 closed/no media, 0x60 media detected
    // EEPROM user settings (ExQueryNonVolatileSetting); the settings bridge fills these from the user's TOML.
    uint32_t language = 1;           // English
    uint32_t video_flags = 0;        // XC_VIDEO: 0x10000 widescreen, 0x20000 720p, 0x40000 1080i, 0x80000 480p
    uint32_t audio_flags = 0;
    uint32_t av_region = 0x00400100; // NTSC-M, 60 Hz
    uint32_t game_region = 1;        // North America
    uint32_t timezone_bias = 0;
    uint32_t parental_games = 0, parental_movies = 0;
    uint32_t max_handles = 4096;
    // Host memory backing the guest window (GuestMemory's `external`); null = an owned buffer (tests).
    uint8_t* host_window = nullptr;

    // File I/O (file_io.cpp, ADR 0030 item (m), docs/architecture/IO_PREFETCH.md). On the host harness the NGB_IO_*
    // environment variables override these (file_io.cpp, apply_io_env).
    bool io_async = true;           // overlapped NtReadFile (event or APC, non-synchronous handle) completes from the
                                    // I/O worker; needs ISched::defer, else every read stays synchronous
    uint32_t io_async_latency_us = 0;  // guest time from an overlapped read to its completion (0 = the next timer
                                       // service point, or at once when the guest waits for it)
    // Non-blocking completion point (rc11 R10, NGB_IO_NONBLOCK=1, off by default): when an overlapped read is not
    // finished at its guest-time completion point, the completion moves on by io_nonblock_slice_us of guest time
    // (other guest threads run meanwhile) instead of the point reading it itself or waiting for the worker. Issue
    // order, IOSB, event and APC are unchanged; only the guest time of the completion can be later. After
    // io_nonblock_max_us of guest time past the first point it waits as before (bounded). The completion moment then
    // depends on host timing: the harness forces it off with --deterministic-capture.
    bool io_nonblock = false;
    uint32_t io_nonblock_slice_us = 100;
    uint32_t io_nonblock_max_us = 500000;
    // Host harness A/B only (NGB_IO_SLOW_US): host sleep added to every guest file read (synchronous path, I/O
    // worker, completion point), a slow-SD-card stand-in. 0 = off; the console never sets it.
    uint32_t io_slow_us = 0;
    // Host harness A/B only (NGB_IO_SLOW_BLOCK_US): host sleep per zpack block read from the backend, one at a time
    // (a slow card that read-ahead can hide, unlike io_slow_us). 0 = off; the console never sets it.
    uint32_t io_slow_block_us = 0;
    // Scene prefetch (rc11 P3, NGB_IO_SCENE=<window>, off by default; 64 = the measured setting): with a learned list
    // split into "#scene" segments, on top of the plain lookahead, the active scene's blocks are read ahead up to this
    // many blocks, never into the next segment, and a scene change drops the old scene's queued blocks. Off because
    // the harness A/B showed no gain over the plain list on a replayed route (IO blocked 173 ms vs 168-193 ms) for
    // twice the wasted decodes. The learner always marks a segment after io_scene_gap_ms without a first-touch read
    // (NGB_IO_SCENE_GAP_MS, 0 = no marks; older builds read the marks as comments).
    uint32_t io_scene_window = 0;
    uint32_t io_scene_gap_ms = 1000;
    // RC12 5.2 (NGB_IO_REQ=1, off by default): zpack blocks go through the request table (io_request.hpp): states,
    // coalescing, demand over speculative, bounded speculative work, scene changes drop queued speculative blocks.
    bool io_request_states = false;
    bool io_zpack = true;           // serve zpack containers under game/ (builds with NGB_HAVE_ZSTD only)
    bool io_prefetch = true;        // zpack read-ahead on the I/O worker (sequential + recorded list)
    bool io_zpack_legacy = false;   // zpack as before (m): 1 MiB cache, no hot tier, no worker (A/B baseline)
    uint32_t io_cache_mb = 16, io_hot_mb = 4;  // decoded-block cache tiers (general, small files)
    // RC13 (NGB_IO_WR_CACHE): cache the names resolution learns on the cache drives (X: Y: Z: C:) until the next
    // name-changing call through the I/O stack (file_io.cpp IoState::wr_cache). On by default since RC14 (exact identity
    // on every route, the largest load gain on the slow-storage model); NGB_IO_WR_CACHE=0 or the front end's kill switch
    // turns it off.
    bool io_wr_cache = true;
    // RC13 (NGB_IO_FAST_LIST): name resolution lists folders by name only (IVfs::list_names: no stat per entry on the
    // POSIX backend, no zpack container probe). On by default since RC14 (same evidence); NGB_IO_FAST_LIST=0 off.
    bool io_fast_list = true;
    // RC13 open-sequence prefetch (NGB_IO_OPEN_PREFETCH=1, open_prefetch.hpp): after a game-tree open, the next files of
    // the learned sequence are warmed on the I/O worker (zpack header + first block). Needs zpack read-ahead on and a
    // list: io_open_prefetch_list, "" = <root>/ngb-open-prefetch.txt (local, game-derived). Off by default.
    bool io_open_prefetch = false;
    // RC15 (NGB_IO_OPEN_HINT): create_file's open of an existing file passes its stat on (IVfs::open_known), so the
    // POSIX backend skips its own stat, while no name changed since that stat (backend mutation generation).
    bool io_open_hint = false;
    std::string io_open_prefetch_list;
    uint32_t io_open_prefetch_ahead = 4;
    // RC13 (NGB_IO_HDR_KEEP=N, 0 = off): zpack containers kept open after their last close, most recent N (parsed
    // header and block table plus one backend fd each), so a reopen reads no header and opens no second fd. 32 by default
    // since RC14 (small: each kept container holds a backend fd; an open that fails for want of fds drops them and
    // retries, ZpackVfs). NGB_IO_HDR_KEEP=0 off.
    uint32_t io_hdr_keep = 32;
    uint32_t io_readahead_blocks = 4;          // sequential read-ahead base window (doubles up to 4x)
    bool io_prefetch_learn = true;  // record the first-touch order of demand reads and write the list (NGB_IO_PREFETCH_LEARN=0 off)
    std::string io_prefetch_list;   // recorded prefetch list; "" = <root>/ngb-io-prefetch.txt when present
    std::string io_trace;           // local trace of guest file reads ("" = off). Holds game file names: absolute
                                    // path outside any git checkout only (refused otherwise)
};

class IoWorker;

// At process exit without destructors (the host harness ends with _Exit): closes the I/O trace of the live kernel
// with its summary line and returns that summary ("" when no kernel is live). file_io.cpp.
std::string io_finish();
// The live kernel's I/O counters (reads, blocked_ms, max_stall_ms, zpack hit rate) without ending anything; "" when none.
std::string io_live_summary();
// rc11 stall attribution: cumulative ns the guest spent blocked in reads (0 before the I/O stack is up).
uint64_t io_live_blocked_ns();

struct CpuRegs {  // the recompiler's register model, as far as kernel calls need it
    uint32_t eax = 0, ecx = 0, edx = 0, esp = 0;
};

class Kernel : public IWaitTarget {
public:
    Kernel(const KernelConfig& cfg, IVfs& vfs, ISched& sched);
    ~Kernel() override;
    Kernel(const Kernel&) = delete;
    Kernel& operator=(const Kernel&) = delete;

    KernelConfig cfg;
    // RC13 Cheats: while true the game's save folders (T:, U: and E:\TDATA, E:\UDATA: the host's saves/ tree) are read-only to the guest: opening for write,
    // creating, truncating, renaming and deleting there return the status a read-only drive gives (ACCESS_DENIED /
    // CANNOT_DELETE), reads and listings still work, and every other drive (Z: X: Y: C:) is unchanged. Handles opened
    // before it went true keep working. Set by the front end from the cheat engine (settings/cheats.hpp: save_blocked()).
    std::atomic<bool> saves_blocked{false};
    Diag diag;  // first: the subsystems below report through it
    GuestMemory mem;
    MemoryManager mm;
    Pool pool;
    // Backend op counter (file_io.cpp io_setup): the bottom of the I/O stack, every call into the host backend counted
    // (RC13 open-cost split). Declared before `ob` so it outlives the file objects' close callbacks.
    std::unique_ptr<IVfs> io_backend_counter;
    ObjectManager ob;

private:
    struct IoState;
    struct IoStateDelete {
        void operator()(IoState* p) const;  // file_io.cpp, where IoState is complete
    };
    std::unique_ptr<IoState, IoStateDelete> io_;  // before `vfs`: io_setup() fills it while choosing the stack

public:
    // File I/O stack (file_io.cpp): the I/O worker and, when the kernel wraps the backend (ZpackVfs, or a locking
    // decorator so overlapped reads may run on the worker), the wrapper. Declared before `vfs`, which may be it.
    std::unique_ptr<IoWorker> io_worker;
    std::unique_ptr<IVfs> io_vfs;
    IVfs& vfs;
    ISched& sched;

    // ---- thunk ABI (dispatch.cpp) ----
    // Calls export `ordinal` the way recompiled code reaches it through the thunk table: esp points at the return
    // address, stack arguments follow; fastcall arguments in ecx/edx; result in eax (edx:eax for 64-bit); the callee
    // pops 4 + argbytes (stdcall/fastcall) or 4 (cdecl). Unimplemented exports fail loudly (diag.fatal).
    void call(uint32_t ordinal, CpuRegs& r);
    // Fast path for the hottest exports (rtl.cpp): RtlEnterCriticalSection and RtlLeaveCriticalSection when no other
    // thread is involved (the section is free or already ours on enter; no waiter to wake on leave). Does exactly
    // what call() does for those cases (clock tick, the same guest writes, the same esp pop) and returns true; any
    // other case returns false before changing anything, and the caller takes call(). Off with NGB_KSHIM_FAST=0.
    bool fast_call(uint32_t ordinal, CpuRegs& r);
    bool has_bridge(uint32_t ordinal) const;
    uint32_t data_address(uint32_t ordinal) const;  // guest VA of a data export, 0 if not a data export

    // ---- simulated clock ----
    // Refreshes the clock data exports (KeTickCount, KeInterruptTime, KeSystemTime) from sched.interrupt_time().
    // Dispatch calls it on every kernel call, but it writes only when the 1 ms tick (KeTimeIncrement) changed, and
    // it writes the tick-aligned time, as the clock interrupt of NT does: the data exports advance in 1 ms steps and
    // their values do not depend on how often the guest calls the kernel (ADR 0021 F2, KERNEL_SHIM.md section 5).
    // KeQueryInterruptTime and KeQuerySystemTime return the same tick-aligned values (never behind the data exports);
    // only KeQueryPerformanceCounter stays exact to 100 ns.
    void tick();
    uint64_t tick_time() const { return sched.interrupt_time() / kTimeIncrement * kTimeIncrement; }
    static constexpr uint32_t kTimeIncrement = 10000;  // KeTimeIncrement: 1 ms in 100 ns units

    // ---- interrupts (hal.cpp, KERNEL_SHIM.md section 9a) ----
    // Bus interrupt levels (IRQ lines) 0..kMaxBusLevel; x86 vector = level + kIrqBase, IRQL = kMaxBusLevel - level
    // (Cxbx-Reloaded CxbxKrnl.h IRQ2VECTOR/VECTOR2IRQL, (1)). One KINTERRUPT per level (no sharing).
    static constexpr uint32_t kIrqBase = 0x30, kMaxBusLevel = 27;
    // The KINTERRUPT connected to `level` if it is also enabled (HalEnableSystemInterrupt), else 0. The scheduler
    // side calls its ServiceRoutine at a service point (src/glue).
    uint32_t interrupt_object(uint32_t level) const;
    // Calls made so far to a STUB export through call() (each STUB is logged once, then only counted).
    uint32_t stub_calls(uint32_t ordinal) const { return ordinal <= kLastOrdinal ? stub_calls_[ordinal] : 0; }

    // ---- loader hooks ----
    // XeLoadSection reads raw XBE bytes through this (raw offset, size, destination). Set by the loader.
    std::function<bool(uint32_t raw_addr, uint32_t raw_size, uint8_t* dst)> section_reader;
    // HalReturnToFirmware / HalInitiateShutdown: the backend exits or relaunches.
    std::function<void(uint32_t routine)> on_return_to_firmware;
    // Writes LaunchDataPage for a warm launch (title id, launch path, up to 3072 bytes of data).
    uint32_t set_launch_data(uint32_t title_id, const std::string& path, const std::vector<uint8_t>& data);

    // ---- file I/O statistics (file_io.cpp): host time the calling guest thread spent blocked in reads ----
    struct IoStats {
        uint64_t reads = 0, async_reads = 0, bytes = 0;
        uint64_t blocked_ns = 0;      // sync reads: inside the read; overlapped: completion waiting on the worker
        uint64_t max_blocked_ns = 0;  // worst single stall
        uint64_t cpu_ns = 0, max_cpu_ns = 0;  // the calling thread's CPU time in those reads (load-independent)
        uint64_t worker_waits = 0, worker_wait_ns = 0;  // completions that waited for a read the worker was doing
        uint64_t async_completed = 0, async_cancelled = 0;
        uint64_t async_stolen = 0;    // overlapped reads the completion point ran itself (the worker had not started)
        uint64_t nonblock_defers = 0;     // io_nonblock: completion points moved on because the read was not done
        uint64_t nonblock_fallbacks = 0;  // io_nonblock: completions that hit io_nonblock_max_us and waited as before
        // io_nonblock: points that arrived (almost) no host time after the previous one (no guest thread was runnable:
        // the clock jumped) and waited for the worker for up to a slice of host time first; the host time so spent.
        uint64_t nonblock_paced = 0, nonblock_paced_ns = 0;
        // blocked_ns by cause (the rest is worker_wait_ns): synchronous reads on the guest thread, and overlapped
        // reads the completion point read itself (the worker had not started them).
        uint64_t sync_blocked_ns = 0, stolen_blocked_ns = 0;
        // File opens (NtCreateFile/IoCreateFile/NtOpenFile: path resolve, stat, open, the zpack container open), host
        // time on the guest thread while guest time stands still; not part of blocked_ns (rc12: rule IO in or out).
        uint64_t opens = 0, open_ns = 0, max_open_ns = 0;
        // RC13 open-cost split (diagnostic only): open_ns by phase (name + path resolve with its folder listings, the
        // stat, the backend/zpack open), the folder listings resolve had to read (cache misses on the game tree, every
        // listing on a writable drive) and their time, and opens that failed or were on a writable drive.
        uint64_t open_resolve_ns = 0, open_stat_ns = 0, open_vfs_ns = 0;
        uint64_t open_lists = 0, open_list_ns = 0;
        uint64_t open_fails = 0, open_fail_ns = 0, open_writable = 0, open_writable_ns = 0;
        // Host time of the other per-file calls the guest makes around opens (same guest-thread, clock-stands-still
        // cost): NtQueryDirectoryFile, NtQueryInformationFile, NtQueryFullAttributesFile (a path stat, no handle).
        uint64_t query_dirs = 0, query_dir_ns = 0, query_infos = 0, query_info_ns = 0, query_attrs = 0, query_attr_ns = 0;
        uint64_t writes = 0, write_bytes = 0, write_ns = 0;  // NtWriteFile (the game's Z: cache copies, saves)
        // Calls into the host backend (below zpack; on the console each is one or more FS IPCs: romfs for the game tree,
        // sdmc for saves/ and cache/). list_entries = entries the backend's listings returned (the POSIX backend stats each).
        uint64_t be_stats = 0, be_opens = 0, be_reads = 0, be_writes = 0, be_lists = 0, be_list_entries = 0, be_other = 0;
        uint64_t be_name_lists = 0;  // of be_lists: name-only listings (IVfs::list_names)
        uint64_t be_hinted_opens = 0;  // of be_opens: opens with a known stat (IVfs::open_known)
        uint64_t opf_warms = 0;      // open-sequence prefetch: paths handed to the zpack layer to warm
        // NGB_IO_WR_CACHE lookups: listings, drive roots and shadow checks; NtQueryDirectoryFile listings; create_file stats
        uint64_t wr_cache_hits = 0, wr_cache_misses = 0, wr_dir_hits = 0, wr_dir_misses = 0;
        uint64_t wr_stat_hits = 0, wr_stat_misses = 0;
        uint64_t closes = 0, close_ns = 0, max_close_ns = 0;  // host closes of file objects (RC12 5.1)
        bool nonblock_enabled = false;
        bool async_enabled = false, zpack_enabled = false, prefetch_enabled = false;
    };
    IoStats io_stats() const;
    // One line with the I/O and zpack counters (the harness prints it at exit; also written to the trace).
    std::string io_summary() const;
    // Memory-budget knob: resizes the zpack decoded-block cache tiers (MiB) at run time; a smaller budget evicts at
    // once. False when no zpack layer is active (builds without NGB_HAVE_ZSTD, io_zpack off) or in legacy mode.
    bool io_set_cache_mb(uint32_t general_mb, uint32_t hot_mb);

    // ---- leak / health report at shutdown ----
    size_t report_leaks(Sev sev = Sev::Warn);  // pool + memory + handles; returns total
    size_t check();                            // overflow canaries and bookkeeping

    // IWaitTarget (dispatcher state lives in guest memory)
    bool try_satisfy(uint32_t key, uint32_t tid) override;
    bool is_signalled(uint32_t key, uint32_t tid) override;
    bool take_abandoned(uint32_t key) override;

    // ================= exports (typed; names match xboxkrnl.exe) =================
    // Ex / pool
    uint32_t ExAllocatePool(uint32_t size);
    uint32_t ExAllocatePoolWithTag(uint32_t size, uint32_t tag);
    void ExFreePool(uint32_t p);
    uint32_t ExQueryPoolBlockSize(uint32_t p);
    NTSTATUS ExQueryNonVolatileSetting(uint32_t index, uint32_t type_va, uint32_t value_va, uint32_t length, uint32_t result_len_va);
    NTSTATUS ExSaveNonVolatileSetting(uint32_t index, uint32_t type, uint32_t value_va, uint32_t length);
    uint64_t ExInterlockedAddLargeInteger(uint32_t addend_va, uint64_t increment, uint32_t lock_va);
    void ExInterlockedAddLargeStatistic(uint32_t addend_va, uint32_t increment);
    uint64_t ExInterlockedCompareExchange64(uint32_t dest_va, uint32_t exchange_va, uint32_t comparand_va);
    uint32_t ExfInterlockedInsertHeadList(uint32_t head, uint32_t entry);
    uint32_t ExfInterlockedInsertTailList(uint32_t head, uint32_t entry);
    uint32_t ExfInterlockedRemoveHeadList(uint32_t head);

    // Interlocked (fastcall in the kernel)
    uint32_t InterlockedCompareExchange(uint32_t dest, uint32_t exchange, uint32_t comparand);
    uint32_t InterlockedDecrement(uint32_t addend);
    uint32_t InterlockedIncrement(uint32_t addend);
    uint32_t InterlockedExchange(uint32_t target, uint32_t value);
    uint32_t InterlockedExchangeAdd(uint32_t addend, uint32_t value);
    uint32_t InterlockedFlushSList(uint32_t head);       // returns the old first entry
    uint32_t InterlockedPopEntrySList(uint32_t head);
    uint32_t InterlockedPushEntrySList(uint32_t head, uint32_t entry);

    // Mm
    uint32_t MmAllocateContiguousMemory(uint32_t size);
    uint32_t MmAllocateContiguousMemoryEx(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t alignment, uint32_t protect);
    uint32_t MmAllocateSystemMemory(uint32_t size, uint32_t protect);
    uint32_t MmClaimGpuInstanceMemory(uint32_t size, uint32_t padding_va);
    uint32_t MmCreateKernelStack(uint32_t size, uint32_t debugger_thread);
    void MmDeleteKernelStack(uint32_t base, uint32_t limit);
    void MmFreeContiguousMemory(uint32_t base);
    uint32_t MmFreeSystemMemory(uint32_t base, uint32_t size);
    uint32_t MmGetPhysicalAddress(uint32_t va);
    uint32_t MmIsAddressValid(uint32_t va);
    void MmLockUnlockBufferPages(uint32_t base, uint32_t size, uint32_t unlock);
    void MmLockUnlockPhysicalPage(uint32_t phys, uint32_t unlock);
    uint32_t MmMapIoSpace(uint32_t phys, uint32_t size, uint32_t protect);
    void MmPersistContiguousMemory(uint32_t base, uint32_t size, uint32_t persist);
    uint32_t MmQueryAddressProtect(uint32_t va);
    uint32_t MmQueryAllocationSize(uint32_t va);
    NTSTATUS MmQueryStatistics(uint32_t stats_va);
    void MmSetAddressProtect(uint32_t base, uint32_t size, uint32_t protect);
    void MmUnmapIoSpace(uint32_t base, uint32_t size);
    NTSTATUS NtAllocateVirtualMemory(uint32_t base_va, uint32_t zero_bits, uint32_t size_va, uint32_t type, uint32_t protect);
    NTSTATUS NtFreeVirtualMemory(uint32_t base_va, uint32_t size_va, uint32_t free_type);
    NTSTATUS NtQueryVirtualMemory(uint32_t va, uint32_t info_va);
    NTSTATUS NtProtectVirtualMemory(uint32_t base_va, uint32_t size_va, uint32_t new_protect, uint32_t old_va);

    // Ob / handles
    NTSTATUS NtClose(uint32_t handle);
    NTSTATUS NtDuplicateObject(uint32_t src, uint32_t dst_va, uint32_t options);
    NTSTATUS ObReferenceObjectByHandle(uint32_t handle, uint32_t type_va, uint32_t object_va);
    NTSTATUS ObReferenceObjectByName(uint32_t name_va, uint32_t attributes, uint32_t type_va, uint32_t parse_ctx, uint32_t object_va);
    NTSTATUS ObReferenceObjectByPointer(uint32_t object, uint32_t type_va);
    NTSTATUS ObOpenObjectByName(uint32_t oa_va, uint32_t type_va, uint32_t parse_ctx, uint32_t handle_va);
    NTSTATUS ObOpenObjectByPointer(uint32_t object, uint32_t type_va, uint32_t handle_va);
    void ObfDereferenceObject(uint32_t object);
    void ObfReferenceObject(uint32_t object);

    // Io / Nt file I/O (file_io.cpp)
    NTSTATUS NtCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t alloc_size_va,
                          uint32_t attributes, uint32_t share, uint32_t disposition, uint32_t options);
    NTSTATUS IoCreateFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t alloc_size_va,
                          uint32_t attributes, uint32_t share, uint32_t disposition, uint32_t create_options, uint32_t options);
    NTSTATUS NtOpenFile(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t share, uint32_t options);
    NTSTATUS NtReadFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va, uint32_t buf,
                        uint32_t len, uint32_t offset_va);
    NTSTATUS NtWriteFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va, uint32_t buf,
                         uint32_t len, uint32_t offset_va);
    NTSTATUS NtQueryInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info_va, uint32_t len, uint32_t cls);
    NTSTATUS NtSetInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info_va, uint32_t len, uint32_t cls);
    NTSTATUS NtQueryDirectoryFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va,
                                  uint32_t info_va, uint32_t len, uint32_t cls, uint32_t mask_va, uint32_t restart);
    NTSTATUS NtQueryFullAttributesFile(uint32_t oa_va, uint32_t info_va);
    NTSTATUS NtQueryVolumeInformationFile(uint32_t h, uint32_t iosb_va, uint32_t info_va, uint32_t len, uint32_t cls);
    NTSTATUS NtDeleteFile(uint32_t oa_va);
    NTSTATUS NtFlushBuffersFile(uint32_t h, uint32_t iosb_va);
    NTSTATUS NtDeviceIoControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va,
                                   uint32_t code, uint32_t in, uint32_t in_len, uint32_t out, uint32_t out_len);
    NTSTATUS NtFsControlFile(uint32_t h, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va, uint32_t code,
                             uint32_t in, uint32_t in_len, uint32_t out, uint32_t out_len);
    NTSTATUS IoCreateSymbolicLink(uint32_t link_va, uint32_t target_va);
    NTSTATUS IoDeleteSymbolicLink(uint32_t link_va);
    NTSTATUS NtOpenSymbolicLinkObject(uint32_t handle_va, uint32_t oa_va);
    NTSTATUS NtQuerySymbolicLinkObject(uint32_t h, uint32_t target_va, uint32_t returned_len_va);

    // Ke / Nt synchronisation, threads, time (ke.cpp)
    void KeInitializeEvent(uint32_t ev, uint32_t type, uint32_t state);
    int32_t KeSetEvent(uint32_t ev, int32_t increment, uint32_t wait);
    int32_t KeResetEvent(uint32_t ev);
    int32_t KePulseEvent(uint32_t ev, int32_t increment, uint32_t wait);
    void KeInitializeSemaphore(uint32_t sem, int32_t count, int32_t limit);
    int32_t KeReleaseSemaphore(uint32_t sem, int32_t increment, int32_t adjustment, uint32_t wait);
    void KeInitializeMutant(uint32_t mutant, uint32_t initial_owner);
    int32_t KeReleaseMutant(uint32_t mutant, int32_t increment, uint32_t abandoned, uint32_t wait);
    void KeInitializeTimerEx(uint32_t timer, uint32_t type);
    uint32_t KeSetTimer(uint32_t timer, int64_t due, uint32_t dpc);
    uint32_t KeSetTimerEx(uint32_t timer, int64_t due, int32_t period, uint32_t dpc);
    uint32_t KeCancelTimer(uint32_t timer);
    void KeInitializeDpc(uint32_t dpc, uint32_t routine, uint32_t context);
    uint32_t KeInsertQueueDpc(uint32_t dpc, uint32_t arg1, uint32_t arg2);
    uint32_t KeRemoveQueueDpc(uint32_t dpc);
    NTSTATUS KeWaitForSingleObject(uint32_t object, uint32_t reason, uint32_t mode, uint32_t alertable, uint32_t timeout_va);
    NTSTATUS KeWaitForMultipleObjects(uint32_t count, uint32_t objects_va, uint32_t wait_type, uint32_t reason,
                                      uint32_t mode, uint32_t alertable, uint32_t timeout_va, uint32_t wait_blocks);
    NTSTATUS KeDelayExecutionThread(uint32_t mode, uint32_t alertable, uint32_t interval_va);
    void KeStallExecutionProcessor(uint32_t us);
    uint32_t KeGetCurrentThread();
    int32_t KeSetBasePriorityThread(uint32_t thread, int32_t priority);
    int32_t KeQueryBasePriorityThread(uint32_t thread);
    int32_t KeSetPriorityThread(uint32_t thread, int32_t priority);
    uint32_t KeSetDisableBoostThread(uint32_t thread, uint32_t disable);
    NTSTATUS NtCreateEvent(uint32_t handle_va, uint32_t oa_va, uint32_t type, uint32_t initial);
    NTSTATUS NtSetEvent(uint32_t h, uint32_t prev_va);
    NTSTATUS NtClearEvent(uint32_t h);
    NTSTATUS NtPulseEvent(uint32_t h, uint32_t prev_va);
    NTSTATUS NtQueryEvent(uint32_t h, uint32_t info_va);
    NTSTATUS NtCreateSemaphore(uint32_t handle_va, uint32_t oa_va, int32_t initial, int32_t maximum);
    NTSTATUS NtReleaseSemaphore(uint32_t h, int32_t count, uint32_t prev_va);
    NTSTATUS NtQuerySemaphore(uint32_t h, uint32_t info_va);
    NTSTATUS NtCreateMutant(uint32_t handle_va, uint32_t oa_va, uint32_t initial_owner);
    NTSTATUS NtReleaseMutant(uint32_t h, uint32_t prev_va);
    NTSTATUS NtQueryMutant(uint32_t h, uint32_t info_va);
    NTSTATUS NtWaitForSingleObject(uint32_t h, uint32_t alertable, uint32_t timeout_va);
    NTSTATUS NtWaitForSingleObjectEx(uint32_t h, uint32_t mode, uint32_t alertable, uint32_t timeout_va);
    NTSTATUS NtWaitForMultipleObjectsEx(uint32_t count, uint32_t handles_va, uint32_t wait_type, uint32_t mode,
                                        uint32_t alertable, uint32_t timeout_va);
    NTSTATUS NtYieldExecution();
    NTSTATUS NtSuspendThread(uint32_t h, uint32_t prev_va);
    NTSTATUS NtResumeThread(uint32_t h, uint32_t prev_va);
    NTSTATUS PsCreateSystemThreadEx(uint32_t handle_va, uint32_t extra, uint32_t kstack, uint32_t tls, uint32_t tid_va,
                                    uint32_t ctx1, uint32_t ctx2, uint32_t suspended, uint32_t debug, uint32_t start);
    NTSTATUS PsCreateSystemThread(uint32_t handle_va, uint32_t tid_va, uint32_t start, uint32_t ctx, uint32_t debug);
    void PsTerminateSystemThread(NTSTATUS status);
    NTSTATUS PsQueryStatistics(uint32_t stats_va);
    void KeQuerySystemTime(uint32_t time_va);
    uint64_t KeQueryInterruptTime();
    uint64_t KeQueryPerformanceCounter();
    uint64_t KeQueryPerformanceFrequency();
    // Guest timeout/due time -> sched_iface time: negative (relative) unchanged, positive absolute system time ->
    // absolute interrupt time (0 when already past).
    int64_t to_interrupt_time(int64_t t) const;
    NTSTATUS NtSetSystemTime(uint32_t new_va, uint32_t prev_va);
    // Interrupt objects (KINTERRUPT layout: nxdk xboxkrnl.h, CC0, layout facts only).
    void KeInitializeInterrupt(uint32_t intr, uint32_t routine, uint32_t context, uint32_t vector, uint8_t irql,
                               uint32_t mode, uint32_t share_vector);
    uint32_t KeSynchronizeExecution(uint32_t intr, uint32_t routine, uint32_t context);  // routine's BOOLEAN
    uint32_t KeConnectInterrupt(uint32_t intr);     // TRUE if connected now; FALSE if already connected or level taken
    uint32_t KeDisconnectInterrupt(uint32_t intr);  // TRUE if it was connected
    uint32_t KeIsExecutingDpc() const { return sched.in_dpc() ? 1 : 0; }
    uint32_t HalGetInterruptVector(uint32_t level, uint32_t irql_va);
    void HalEnableSystemInterrupt(uint32_t level, uint32_t mode);
    void HalDisableSystemInterrupt(uint32_t level);
    uint8_t KeGetCurrentIrql() const { return sched.irql(); }
    uint8_t KfRaiseIrql(uint8_t irql);
    void KfLowerIrql(uint8_t irql);
    uint8_t KeRaiseIrqlToDpcLevel() { return KfRaiseIrql(2); }
    uint8_t KeRaiseIrqlToSynchLevel() { return KfRaiseIrql(28); }
    void KeBugCheck(uint32_t code);
    void KeBugCheckEx(uint32_t code, uint32_t p1, uint32_t p2, uint32_t p3, uint32_t p4);

    // Rtl (rtl.cpp)
    void RtlInitAnsiString(uint32_t dst, uint32_t src);
    void RtlInitUnicodeString(uint32_t dst, uint32_t src);
    NTSTATUS RtlAnsiStringToUnicodeString(uint32_t dst, uint32_t src, uint32_t allocate);
    NTSTATUS RtlUnicodeStringToAnsiString(uint32_t dst, uint32_t src, uint32_t allocate);
    NTSTATUS RtlAppendStringToString(uint32_t dst, uint32_t src);
    NTSTATUS RtlAppendUnicodeStringToString(uint32_t dst, uint32_t src);
    NTSTATUS RtlAppendUnicodeToString(uint32_t dst, uint32_t wsz);
    NTSTATUS RtlCharToInteger(uint32_t str, uint32_t base, uint32_t value_va);
    NTSTATUS RtlUnicodeStringToInteger(uint32_t str, uint32_t base, uint32_t value_va);
    NTSTATUS RtlIntegerToChar(uint32_t value, uint32_t base, int32_t length, uint32_t out);
    NTSTATUS RtlIntegerToUnicodeString(uint32_t value, uint32_t base, uint32_t ustr);
    uint32_t RtlCompareMemory(uint32_t a, uint32_t b, uint32_t len);
    uint32_t RtlCompareMemoryUlong(uint32_t src, uint32_t len, uint32_t pattern);
    int32_t RtlCompareString(uint32_t a, uint32_t b, uint32_t case_insensitive);
    int32_t RtlCompareUnicodeString(uint32_t a, uint32_t b, uint32_t case_insensitive);
    uint32_t RtlEqualString(uint32_t a, uint32_t b, uint32_t case_insensitive);
    uint32_t RtlEqualUnicodeString(uint32_t a, uint32_t b, uint32_t case_insensitive);
    void RtlCopyString(uint32_t dst, uint32_t src);
    void RtlCopyUnicodeString(uint32_t dst, uint32_t src);
    uint32_t RtlCreateUnicodeString(uint32_t dst, uint32_t wsz);
    uint16_t RtlDowncaseUnicodeChar(uint16_t c);
    uint16_t RtlUpcaseUnicodeChar(uint16_t c);
    NTSTATUS RtlDowncaseUnicodeString(uint32_t dst, uint32_t src, uint32_t allocate);
    NTSTATUS RtlUpcaseUnicodeString(uint32_t dst, uint32_t src, uint32_t allocate);
    uint8_t RtlLowerChar(uint8_t c);
    uint8_t RtlUpperChar(uint8_t c);
    void RtlUpperString(uint32_t dst, uint32_t src);
    void RtlFreeAnsiString(uint32_t s);
    void RtlFreeUnicodeString(uint32_t s);
    void RtlFillMemory(uint32_t dst, uint32_t len, uint8_t fill);
    void RtlFillMemoryUlong(uint32_t dst, uint32_t len, uint32_t pattern);
    void RtlMoveMemory(uint32_t dst, uint32_t src, uint32_t len);
    void RtlZeroMemory(uint32_t dst, uint32_t len);
    uint32_t RtlUlongByteSwap(uint32_t v) const;
    uint16_t RtlUshortByteSwap(uint16_t v) const;
    NTSTATUS RtlMultiByteToUnicodeN(uint32_t ustr, uint32_t max_bytes, uint32_t out_bytes_va, uint32_t mbstr, uint32_t mb_bytes);
    NTSTATUS RtlMultiByteToUnicodeSize(uint32_t out_bytes_va, uint32_t mbstr, uint32_t mb_bytes);
    NTSTATUS RtlUnicodeToMultiByteN(uint32_t mbstr, uint32_t max_bytes, uint32_t out_bytes_va, uint32_t ustr, uint32_t u_bytes);
    NTSTATUS RtlUnicodeToMultiByteSize(uint32_t out_bytes_va, uint32_t ustr, uint32_t u_bytes);
    NTSTATUS RtlUpcaseUnicodeToMultiByteN(uint32_t mbstr, uint32_t max_bytes, uint32_t out_bytes_va, uint32_t ustr, uint32_t u_bytes);
    uint64_t RtlExtendedIntegerMultiply(int64_t multiplicand, int32_t multiplier);
    uint64_t RtlExtendedLargeIntegerDivide(uint64_t dividend, uint32_t divisor, uint32_t remainder_va);
    uint64_t RtlExtendedMagicDivide(int64_t dividend, uint64_t magic, uint8_t shift);
    void RtlInitializeCriticalSection(uint32_t cs);
    void RtlEnterCriticalSection(uint32_t cs);
    void RtlEnterCriticalSectionAndRegion(uint32_t cs);
    void RtlLeaveCriticalSection(uint32_t cs);
    void RtlLeaveCriticalSectionAndRegion(uint32_t cs);
    uint32_t RtlTryEnterCriticalSection(uint32_t cs);
    uint32_t RtlNtStatusToDosError(NTSTATUS s) const;
    uint32_t RtlTimeFieldsToTime(uint32_t fields_va, uint32_t time_va);
    void RtlTimeToTimeFields(uint32_t time_va, uint32_t fields_va);
    void RtlMapGenericMask(uint32_t mask_va, uint32_t mapping_va);
    void RtlAssert(uint32_t assertion, uint32_t file, uint32_t line, uint32_t message);
    void RtlRip(uint32_t api, uint32_t expression, uint32_t message);
    // printf family: args read from guest memory starting at args_va (4-byte slots, 8 for %ll / %I64).
    uint32_t DbgPrintFrom(uint32_t fmt, uint32_t args_va);  // DbgPrint (cdecl) body
    int32_t RtlSnprintfFrom(uint32_t buf, uint32_t count, uint32_t fmt, uint32_t args_va);  // also RtlVsnprintf
    int32_t RtlSprintfFrom(uint32_t buf, uint32_t fmt, uint32_t args_va);                   // also RtlVsprintf
    std::string format(uint32_t fmt, uint32_t args_va);  // shared formatter (host string)

    // Io manager: device objects, IRPs, driver dispatch (io.cpp). Drivers are guest code (the title links its own
    // USB/memory-unit drivers); the kernel calls their routines through guest_call.
    // guest_call(routine, args, n): run a guest stdcall routine on the calling guest thread and return eax. Set by
    // the runtime (src/recomp_rt/rt_boot.cpp); tests install C++ stand-ins. Unset: the call fails loudly.
    std::function<uint32_t(uint32_t routine, const uint32_t* args, uint32_t nargs)> guest_call;
    NTSTATUS IoCreateDevice(uint32_t driver, uint32_t ext_size, uint32_t name_va, uint32_t type, uint32_t exclusive,
                            uint32_t device_va);
    void IoDeleteDevice(uint32_t device);
    uint32_t IoAllocateIrp(uint32_t stack_size);
    void IoInitializeIrp(uint32_t irp, uint32_t packet_size, uint32_t stack_size);
    void IoFreeIrp(uint32_t irp);
    NTSTATUS IofCallDriver(uint32_t device, uint32_t irp);
    void IofCompleteRequest(uint32_t irp, uint32_t boost);
    void IoStartPacket(uint32_t device, uint32_t irp, uint32_t key_va);
    void IoStartNextPacket(uint32_t device);
    void IoStartNextPacketByKey(uint32_t device, uint32_t key);
    void IoMarkIrpMustComplete(uint32_t irp);
    NTSTATUS IoInvalidDeviceRequest(uint32_t device, uint32_t irp);
    uint32_t device_by_name(const std::string& name) const;  // IoCreateDevice name -> DEVICE_OBJECT VA, 0 if none
    size_t queued_packets(uint32_t device) const;            // IoStartPacket queue depth (tests)

    // Hal / Av / misc (hal.cpp)
    NTSTATUS HalReadSMCTrayState(uint32_t state_va, uint32_t count_va);
    NTSTATUS HalReadSMBusValue(uint32_t address, uint32_t command, uint32_t read_word, uint32_t value_va);
    NTSTATUS HalWriteSMBusValue(uint32_t address, uint32_t command, uint32_t write_word, uint32_t value);
    void HalReadWritePCISpace(uint32_t bus, uint32_t slot, uint32_t reg, uint32_t buffer, uint32_t len, uint32_t write);
    void HalRegisterShutdownNotification(uint32_t registration, uint32_t do_register);
    void HalReturnToFirmware(uint32_t routine);
    uint32_t HalIsResetOrShutdownPending();
    void HalInitiateShutdown();
    void HalEnableSecureTrayEject() {}
    void HalWriteSMCScratchRegister(uint32_t value) { smc_scratch_ = value; }
    uint32_t AvGetSavedDataAddress() const { return av_saved_; }
    void AvSetSavedDataAddress(uint32_t a) { av_saved_ = a; }
    void AvSendTVEncoderOption(uint32_t base, uint32_t option, uint32_t param, uint32_t result_va);
    uint32_t AvSetDisplayMode(uint32_t base, uint32_t step, uint32_t mode, uint32_t format, uint32_t pitch, uint32_t fb);
    uint32_t FscGetCacheSize() const { return fsc_pages_; }
    NTSTATUS FscSetCacheSize(uint32_t pages) { fsc_pages_ = pages; return st::SUCCESS; }
    uint32_t PhyGetLinkState(uint32_t) const { return 0; }  // no link: offline
    NTSTATUS PhyInitialize(uint32_t, uint32_t) { return st::SUCCESS; }
    NTSTATUS XeLoadSection(uint32_t section);
    NTSTATUS XeUnloadSection(uint32_t section);

    // Xc crypto (xcrypt.cpp): SHA-1, RC4 and HMAC-SHA1 written for this project
    void XcSHAInit(uint32_t ctx);
    void XcSHAUpdate(uint32_t ctx, uint32_t input, uint32_t len);
    void XcSHAFinal(uint32_t ctx, uint32_t digest);
    void XcRC4Key(uint32_t state, uint32_t key_len, uint32_t key);
    void XcRC4Crypt(uint32_t state, uint32_t len, uint32_t data);
    void XcHMAC(uint32_t key, uint32_t key_len, uint32_t d1, uint32_t d1_len, uint32_t d2, uint32_t d2_len, uint32_t out);

    // helpers shared by the modules
    std::string read_ansi(uint32_t ansi_string_va);  // ANSI_STRING / OBJECT_STRING contents
    std::u16string read_unicode(uint32_t unicode_string_va);
    // OBJECT_ATTRIBUTES -> full object name (RootDirectory prefix applied). False if malformed.
    bool object_name(uint32_t oa_va, std::string& out, NTSTATUS& err);
    uint32_t type_from_va(uint32_t type_va) const;  // &ExEventObjectType etc. -> ObType value, kAnyType for 0
    uint32_t sm_value(uint32_t address, uint32_t command) const;

private:
    struct FileState;
    friend struct FileOps;
    void setup_kernel_data();
    void setup_namespace();
    uint32_t kd_alloc(uint32_t ordinal, uint32_t size, uint32_t align = 4);
    void write_ansi_string(uint32_t va, const std::string& s, uint32_t buffer_va);
    NTSTATUS create_file(uint32_t handle_va, uint32_t access, uint32_t oa_va, uint32_t iosb_va, uint32_t disposition,
                         uint32_t options, const char* who);
    FileState* file_of(uint32_t handle, NTSTATUS& err);
    // File I/O stack and overlapped reads (file_io.cpp).
    IVfs& io_setup(IVfs& backend, ISched& s);
    void io_shutdown();

public:
    void io_shutdown_trace();  // writes the summary line and closes the trace (idempotent)

private:
    void io_record(FileState& f, uint64_t off, uint32_t len, uint32_t got, int64_t blocked_ns, int64_t cpu_ns,
                   char kind);
    static int64_t io_cpu_now();
    NTSTATUS read_async(uint32_t h, FileState* f, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb_va,
                        uint32_t buf, uint32_t len, uint64_t off, uint64_t size);
    void complete_async_one();
    static void async_done_cb(void* kernel);
    NTSTATUS do_wait(const uint32_t* keys, uint32_t count, bool wait_all, bool alertable, uint32_t timeout_va, const char* who);
    NTSTATUS handle_key(uint32_t handle, uint32_t& key, const char* who);
    uint32_t thread_tid(uint32_t thread_va, const char* who);
    NTSTATUS create_sync(ObType type, uint32_t handle_va, uint32_t oa_va, uint32_t& body);
    void signal(uint32_t key) { sched.signalled(key); }

    std::map<uint32_t, uint32_t> data_va_;  // ordinal -> VA
    std::map<uint32_t, uint32_t> type_va_;  // object-type data export VA -> ObType
    uint32_t kdata_ = 0, kdata_used_ = 0;
    uint64_t time_offset_ = 0;             // system time = boot + interrupt time + offset
    uint64_t last_tick_ = ~0ull;           // tick (interrupt time / kTimeIncrement) the clock exports show
    uint32_t tick_va_ = 0, itime_va_ = 0, stime_va_ = 0;  // KeTickCount, KeInterruptTime, KeSystemTime
    uint32_t irq_obj_[kMaxBusLevel + 1] = {};  // connected KINTERRUPT per bus level
    uint32_t irq_enabled_ = 0;                 // HalEnableSystemInterrupt mask, bit per bus level
    uint32_t stub_calls_[kLastOrdinal + 1] = {};
    std::bitset<kLastOrdinal + 1> stub_logged_;  // STUB exports already logged once
    uint32_t av_saved_ = 0, smc_scratch_ = 0, fsc_pages_ = 0, tray_changes_ = 0;
    bool shutdown_pending_ = false;
    bool pci_read_warned_ = false, pci_write_warned_ = false;  // HalReadWritePCISpace: warned once each
    std::vector<uint32_t> shutdown_regs_;
    std::map<uint32_t, uint32_t> mutant_owner_;  // mutant VA -> tid
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> eeprom_;  // index -> (type, value) overrides
    std::map<uint32_t, uint32_t> smbus_writes_;  // (address << 8 | command) -> last value written
    // Io manager (io.cpp)
    uint32_t call_guest(uint32_t routine, const uint32_t* args, uint32_t n, const char* who);
    void start_io(uint32_t device, uint32_t irp);
    std::map<uint32_t, std::deque<uint32_t>> dev_queue_;  // device VA -> IRPs waiting for StartIo (FIFO)
    std::map<std::string, uint32_t> devices_by_name_;     // lower-cased name -> device VA
    std::map<uint32_t, uint32_t> irps_;                   // IRP VA -> allocation size (IoAllocateIrp)
};

}  // namespace ngb::kshim
