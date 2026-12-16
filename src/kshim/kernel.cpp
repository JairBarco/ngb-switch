// SPDX-License-Identifier: GPL-3.0-or-later
// Kernel construction, kernel data area (data exports), and the Ex/Interlocked/Mm/Ob exports.
#include "kernel.hpp"

#include <algorithm>

namespace ngb::kshim {

namespace {
constexpr uint64_t kDefaultBoot = 127490112000000000ull;  // 2005-01-01 00:00:00 UTC in NT time (147558 days)
constexpr uint32_t kKdataSize = 0x2000;
}  // namespace

Kernel::Kernel(const KernelConfig& c, IVfs& v, ISched& s)
    : cfg(c), mem(c.window, c.ram, diag, c.host_window), mm(mem, diag), pool(mem, mm, diag), ob(pool, diag), vfs(io_setup(v, s)), sched(s) {
    if (!cfg.boot_time) cfg.boot_time = kDefaultBoot;
    ob.max_handles = cfg.max_handles;
    setup_kernel_data();
    setup_namespace();
    tick();
}

Kernel::~Kernel() { io_shutdown(); }

// ---------------------------------------------------------------------------------------------------------------
// Kernel data area. Every data export is laid out here; the thunk slot of a data import receives its address.
// Key material (XboxHDKey, XboxSignatureKey, XboxLANKey, XboxEEPROMKey, XboxAlternateSignatureKeys, XePublicKeyData)
// is ZERO-FILLED on purpose: the project never ships or derives console keys (AGENTS.md, ADR 0015).

uint32_t Kernel::kd_alloc(uint32_t ordinal, uint32_t size, uint32_t align) {
    kdata_used_ = (kdata_used_ + align - 1) / align * align;
    const uint32_t va = kdata_ + kdata_used_;
    kdata_used_ += size;
    if (kdata_used_ > kKdataSize) diag.fatal("kernel data area overflow");
    if (ordinal) data_va_[ordinal] = va;
    return va;
}

void Kernel::write_ansi_string(uint32_t va, const std::string& s, uint32_t buffer_va) {
    mem.write(buffer_va, s.data(), static_cast<uint32_t>(s.size()));
    mem.wr8(buffer_va + static_cast<uint32_t>(s.size()), 0);
    mem.wr16(va, static_cast<uint16_t>(s.size()));
    mem.wr16(va + 2, static_cast<uint16_t>(s.size() + 1));
    mem.wr32(va + 4, buffer_va);
}

void Kernel::setup_kernel_data() {
    kdata_ = mm.alloc_pages(kKdataSize, MemKind::KernelData, prot::READWRITE, "kernel data");
    if (!kdata_) diag.fatal("cannot allocate the kernel data area (guest window too small)");

    struct TypeExport { uint32_t ord; ObType type; uint32_t tag; };
    const TypeExport types[] = {
        {16, ObType::Event, 0x746E7645},        {22, ObType::Mutant, 0x6174754D},  {30, ObType::Semaphore, 0x616D6553},
        {31, ObType::Timer, 0x656D6954},        {64, ObType::IoCompletion, 0x706D6F43}, {70, ObType::Device, 0x69766544},
        {71, ObType::File, 0x656C6946},         {240, ObType::Directory, 0x65726944},
        {249, ObType::SymbolicLink, 0x626D7953}, {259, ObType::Thread, 0x65726854},
    };
    for (const auto& t : types) {
        const uint32_t va = kd_alloc(t.ord, 0x1C);  // OBJECT_TYPE: 6 procedures/pointers + PoolTag
        mem.wr32(va + 0x18, t.tag);
        type_va_[va] = static_cast<uint32_t>(t.type);
    }
    mem.wr32(kd_alloc(40, 4), 3);  // HalDiskCachePartitionCount: X, Y, Z
    const uint32_t model = kd_alloc(41, 8), serial = kd_alloc(42, 8);
    mem.wr8(kd_alloc(88, 4), 0);   // KdDebuggerEnabled
    mem.wr8(kd_alloc(89, 4), 1);   // KdDebuggerNotPresent
    kd_alloc(102, 0x20);           // MmGlobalData (opaque, zero)
    itime_va_ = kd_alloc(120, 12); // KeInterruptTime (KSYSTEM_TIME)
    stime_va_ = kd_alloc(154, 12); // KeSystemTime
    tick_va_ = kd_alloc(156, 4);   // KeTickCount
    mem.wr32(kd_alloc(157, 4), kTimeIncrement);  // KeTimeIncrement: 1 ms in 100 ns units
    kd_alloc(162, 0x14);           // KiBugCheckData[5]
    kd_alloc(164, 4);              // LaunchDataPage pointer: NULL on a cold boot
    kd_alloc(245, 0x20);           // ObpObjectHandleTable (opaque)
    kd_alloc(321, 16);             // XboxEEPROMKey (zero)
    const uint32_t hw = kd_alloc(322, 8);
    mem.wr32(hw, cfg.hardware_flags);
    mem.wr8(hw + 4, cfg.gpu_revision);
    mem.wr8(hw + 5, cfg.mcp_revision);
    kd_alloc(323, 16);             // XboxHDKey (zero)
    const uint32_t ver = kd_alloc(324, 8);
    for (int i = 0; i < 4; ++i) mem.wr16(ver + 2 * i, cfg.version[i]);
    kd_alloc(325, 16);             // XboxSignatureKey (zero)
    const uint32_t image = kd_alloc(326, 8);
    kd_alloc(353, 16);             // XboxLANKey (zero)
    kd_alloc(354, 16 * 16);        // XboxAlternateSignatureKeys (zero)
    kd_alloc(355, 284);            // XePublicKeyData (zero)
    kd_alloc(356, 4);              // HalBootSMCVideoMode (0; unverified meaning)
    kd_alloc(357, 0x40);           // IdexChannelObject (opaque)

    const std::string model_s = "NGB-SWITCH VIRTUAL DISK", serial_s = "0000000000";
    const uint32_t ms = kd_alloc(0, static_cast<uint32_t>(model_s.size() + 1));
    write_ansi_string(model, model_s, ms);
    const uint32_t ss = kd_alloc(0, static_cast<uint32_t>(serial_s.size() + 1));
    write_ansi_string(serial, serial_s, ss);
    const uint32_t is = kd_alloc(0, static_cast<uint32_t>(cfg.image_path.size() + 1));
    write_ansi_string(image, cfg.image_path, is);
}

void Kernel::setup_namespace() {
    const char* devices[] = {"\\Device\\CdRom0", "\\Device\\Harddisk0\\Partition1", "\\Device\\Harddisk0\\Partition2",
                             "\\Device\\Harddisk0\\Partition3", "\\Device\\Harddisk0\\Partition4",
                             "\\Device\\Harddisk0\\Partition5"};
    for (const char* d : devices) {
        uint32_t body;
        ob.create(ObType::Device, d, body, true);
    }
}

uint32_t Kernel::data_address(uint32_t ordinal) const {
    auto it = data_va_.find(ordinal);
    return it == data_va_.end() ? 0 : it->second;
}

uint32_t Kernel::type_from_va(uint32_t type_va) const {
    if (type_va == 0) return ObjectManager::kAnyType;
    auto it = type_va_.find(type_va);
    return it == type_va_.end() ? 0xFE : it->second;
}

void Kernel::tick() {
    // Hot: runs on every kernel call. One virtual call and a divide unless the 1 ms tick changed (ADR 0021 F2).
    const uint64_t tk = sched.interrupt_time() / kTimeIncrement;
    if (tk == last_tick_) return;
    last_tick_ = tk;
    const uint64_t t = tk * kTimeIncrement;  // the clock interrupt's view: tick-aligned
    mem.wr32(tick_va_, static_cast<uint32_t>(tk));
    auto ksys = [&](uint32_t va, uint64_t v) {
        mem.wr32(va + 8, uint32_t(v >> 32));  // High2Time first, then LowPart, then High1Time (NT update order)
        mem.wr32(va, uint32_t(v));
        mem.wr32(va + 4, uint32_t(v >> 32));
    };
    ksys(itime_va_, t);
    ksys(stime_va_, cfg.boot_time + t + time_offset_);
}

uint32_t Kernel::set_launch_data(uint32_t title_id, const std::string& path, const std::vector<uint8_t>& data) {
    uint32_t page = mem.rd32(data_va_[164]);
    if (!page) {
        page = mm.alloc_contiguous(kPageSize, 0, 0xFFFFFFFF, 0, prot::READWRITE);
        if (!page) return 0;
        mm.persist_contiguous(page, kPageSize, true);
        mem.wr32(data_va_[164], page);
    }
    mem.fill(page, 0, kPageSize);
    mem.wr32(page + 0, data.empty() ? 0 : 1);  // dwLaunchDataType: 1 = LDT_FROM_DASHBOARD-style title data
    mem.wr32(page + 4, title_id);
    const std::string p = path.substr(0, 519);
    mem.write(page + 8, p.data(), static_cast<uint32_t>(p.size()));
    mem.write(page + 0x400, data.data(), static_cast<uint32_t>(std::min<size_t>(data.size(), 3072)));
    return page;
}

size_t Kernel::report_leaks(Sev sev) {
    return pool.report_leaks(sev) + mm.report_leaks(sev) + ob.report_leaks(sev);
}

size_t Kernel::check() { return pool.check() + mm.check(); }

// ---------------------------------------------------------------------------------------------------------------
// Strings and names shared by several modules.

std::string Kernel::read_ansi(uint32_t va) {
    if (!va) return {};
    const uint16_t len = mem.rd16(va);
    const uint32_t buf = mem.rd32(va + 4);
    std::string s(len, '\0');
    if (len && !mem.read(buf, &s[0], len)) return {};
    return s;
}

std::u16string Kernel::read_unicode(uint32_t va) {
    if (!va) return {};
    const uint16_t len = mem.rd16(va);
    const uint32_t buf = mem.rd32(va + 4);
    std::u16string s;
    for (uint32_t i = 0; i < len / 2u; ++i) s.push_back(static_cast<char16_t>(mem.rd16(buf + 2 * i)));
    return s;
}

// ---------------------------------------------------------------------------------------------------------------
// Ex: pool, non-volatile settings, interlocked large integers and lists.

uint32_t Kernel::ExAllocatePool(uint32_t size) { return ExAllocatePoolWithTag(size, Pool::kDefaultTag); }

uint32_t Kernel::ExAllocatePoolWithTag(uint32_t size, uint32_t tag) {
    const uint32_t p = pool.alloc(size, tag);
    if (!p) diag.warn("ExAllocatePoolWithTag: out of pool memory for " + std::to_string(size) + " bytes (tag '" +
                      Pool::tag_string(tag) + "')");
    return p;
}

void Kernel::ExFreePool(uint32_t p) { pool.free(p); }
uint32_t Kernel::ExQueryPoolBlockSize(uint32_t p) { return pool.size_of(p); }

NTSTATUS Kernel::ExQueryNonVolatileSetting(uint32_t index, uint32_t type_va, uint32_t value_va, uint32_t length,
                                           uint32_t result_len_va) {
    uint32_t value = 0;
    auto o = eeprom_.find(index);
    if (o != eeprom_.end()) value = o->second.second;
    else switch (index) {
        case xc::TIMEZONE_BIAS: value = cfg.timezone_bias; break;
        case xc::LANGUAGE: value = cfg.language; break;
        case xc::VIDEO: value = cfg.video_flags; break;
        case xc::AUDIO: value = cfg.audio_flags; break;
        case xc::P_CONTROL_GAMES: value = cfg.parental_games; break;
        case xc::P_CONTROL_PASSWORD: value = 0; break;
        case xc::P_CONTROL_MOVIES: value = cfg.parental_movies; break;
        case xc::MISC: value = 0; break;
        case xc::DVD_REGION: value = 0; break;
        case xc::FACTORY_AV_REGION: value = cfg.av_region; break;
        case xc::FACTORY_GAME_REGION: value = cfg.game_region; break;
        default:
            diag.warn("ExQueryNonVolatileSetting: EEPROM value " + hex32(index) + " is not emulated");
            return st::INVALID_PARAMETER;
    }
    if (length < 4) return st::BUFFER_TOO_SMALL;
    if (type_va) mem.wr32(type_va, 4);  // REG_DWORD
    mem.wr32(value_va, value);
    if (result_len_va) mem.wr32(result_len_va, 4);
    return st::SUCCESS;
}

NTSTATUS Kernel::ExSaveNonVolatileSetting(uint32_t index, uint32_t type, uint32_t value_va, uint32_t length) {
    switch (index) {
        case xc::TIMEZONE_BIAS: case xc::LANGUAGE: case xc::VIDEO: case xc::AUDIO: case xc::P_CONTROL_GAMES:
        case xc::P_CONTROL_PASSWORD: case xc::P_CONTROL_MOVIES: case xc::MISC: case xc::DVD_REGION:
            break;
        default:
            diag.warn("ExSaveNonVolatileSetting: EEPROM value " + hex32(index) + " is not writable here");
            return st::INVALID_PARAMETER;
    }
    if (length != 4) return st::INVALID_PARAMETER;
    eeprom_[index] = {type, mem.rd32(value_va)};  // session only; the user's settings file stays authoritative
    return st::SUCCESS;
}

uint64_t Kernel::ExInterlockedAddLargeInteger(uint32_t addend, uint64_t inc, uint32_t) {
    const uint64_t old = mem.rd64(addend);
    mem.wr64(addend, old + inc);
    return old;
}

void Kernel::ExInterlockedAddLargeStatistic(uint32_t addend, uint32_t inc) { mem.wr64(addend, mem.rd64(addend) + inc); }

uint64_t Kernel::ExInterlockedCompareExchange64(uint32_t dest, uint32_t exchange_va, uint32_t comparand_va) {
    const uint64_t old = mem.rd64(dest);
    if (old == mem.rd64(comparand_va)) mem.wr64(dest, mem.rd64(exchange_va));
    return old;
}

uint32_t Kernel::ExfInterlockedInsertHeadList(uint32_t head, uint32_t entry) {
    const uint32_t first = mem.rd32(head);
    mem.wr32(entry, first);
    mem.wr32(entry + 4, head);
    mem.wr32(first + 4, entry);
    mem.wr32(head, entry);
    return first == head ? 0 : first;
}

uint32_t Kernel::ExfInterlockedInsertTailList(uint32_t head, uint32_t entry) {
    const uint32_t last = mem.rd32(head + 4);
    mem.wr32(entry, head);
    mem.wr32(entry + 4, last);
    mem.wr32(last, entry);
    mem.wr32(head + 4, entry);
    return last == head ? 0 : last;
}

uint32_t Kernel::ExfInterlockedRemoveHeadList(uint32_t head) {
    const uint32_t first = mem.rd32(head);
    if (first == head) return 0;
    const uint32_t next = mem.rd32(first);
    mem.wr32(head, next);
    mem.wr32(next + 4, head);
    return first;
}

// Guest code runs on one host thread at a time with the kernel lock held (sched_iface.h), so plain read-modify-
// write is atomic with respect to other guest threads.
uint32_t Kernel::InterlockedCompareExchange(uint32_t dest, uint32_t exchange, uint32_t comparand) {
    const uint32_t old = mem.rd32(dest);
    if (old == comparand) mem.wr32(dest, exchange);
    return old;
}
uint32_t Kernel::InterlockedDecrement(uint32_t a) { const uint32_t v = mem.rd32(a) - 1; mem.wr32(a, v); return v; }
uint32_t Kernel::InterlockedIncrement(uint32_t a) { const uint32_t v = mem.rd32(a) + 1; mem.wr32(a, v); return v; }
uint32_t Kernel::InterlockedExchange(uint32_t t, uint32_t v) { const uint32_t o = mem.rd32(t); mem.wr32(t, v); return o; }
uint32_t Kernel::InterlockedExchangeAdd(uint32_t a, uint32_t v) { const uint32_t o = mem.rd32(a); mem.wr32(a, o + v); return o; }

// SLIST_HEADER: Next (4), Depth (2), Sequence (2).
uint32_t Kernel::InterlockedFlushSList(uint32_t head) {
    const uint32_t first = mem.rd32(head);
    mem.wr32(head, 0);
    mem.wr16(head + 4, 0);
    return first;
}
uint32_t Kernel::InterlockedPopEntrySList(uint32_t head) {
    const uint32_t first = mem.rd32(head);
    if (!first) return 0;
    mem.wr32(head, mem.rd32(first));
    mem.wr16(head + 4, static_cast<uint16_t>(mem.rd16(head + 4) - 1));
    return first;
}
uint32_t Kernel::InterlockedPushEntrySList(uint32_t head, uint32_t entry) {
    const uint32_t first = mem.rd32(head);
    mem.wr32(entry, first);
    mem.wr32(head, entry);
    mem.wr16(head + 4, static_cast<uint16_t>(mem.rd16(head + 4) + 1));
    mem.wr16(head + 6, static_cast<uint16_t>(mem.rd16(head + 6) + 1));
    return first;
}

// ---------------------------------------------------------------------------------------------------------------
// Mm

uint32_t Kernel::MmAllocateContiguousMemory(uint32_t size) {
    return mm.alloc_contiguous(size, 0, 0xFFFFFFFF, 0, prot::READWRITE);
}
uint32_t Kernel::MmAllocateContiguousMemoryEx(uint32_t size, uint32_t lo, uint32_t hi, uint32_t align, uint32_t protect) {
    return mm.alloc_contiguous(size, lo, hi, align, protect);
}
uint32_t Kernel::MmAllocateSystemMemory(uint32_t size, uint32_t protect) {
    if (!MemoryManager::valid_protect(protect)) {
        diag.error("MmAllocateSystemMemory: invalid protection " + hex32(protect));
        return 0;
    }
    return mm.alloc_pages(size, MemKind::System, protect, "MmAllocateSystemMemory");
}
uint32_t Kernel::MmClaimGpuInstanceMemory(uint32_t size, uint32_t padding_va) {
    uint32_t padding = 0;
    const uint32_t r = mm.claim_gpu_instance(size, padding);
    if (padding_va) mem.wr32(padding_va, padding);
    return r;
}
uint32_t Kernel::MmCreateKernelStack(uint32_t size, uint32_t) { return mm.create_stack(size); }
void Kernel::MmDeleteKernelStack(uint32_t base, uint32_t limit) { mm.delete_stack(base, limit); }
void Kernel::MmFreeContiguousMemory(uint32_t base) { mm.free_contiguous(base); }
uint32_t Kernel::MmFreeSystemMemory(uint32_t base, uint32_t) {
    const uint32_t pages = mm.query_allocation_size(base) / kPageSize;
    return mm.free_pages(base, MemKind::System, "MmFreeSystemMemory") ? pages : 0;
}
uint32_t Kernel::MmGetPhysicalAddress(uint32_t va) { return mm.physical(va); }
uint32_t Kernel::MmIsAddressValid(uint32_t va) { return mm.is_valid(va) ? 1 : 0; }
void Kernel::MmLockUnlockBufferPages(uint32_t, uint32_t, uint32_t) {}  // no paging on the host: nothing to pin
void Kernel::MmLockUnlockPhysicalPage(uint32_t, uint32_t) {}
uint32_t Kernel::MmMapIoSpace(uint32_t phys, uint32_t size, uint32_t protect) { return mm.map_io(phys, size, protect); }
void Kernel::MmPersistContiguousMemory(uint32_t base, uint32_t size, uint32_t persist) {
    mm.persist_contiguous(base, size, (persist & 0xFF) != 0);
}
uint32_t Kernel::MmQueryAddressProtect(uint32_t va) { return mm.query_protect(va); }
uint32_t Kernel::MmQueryAllocationSize(uint32_t va) { return mm.query_allocation_size(va); }
NTSTATUS Kernel::MmQueryStatistics(uint32_t va) {
    if (!va || mem.rd32(va) != 0x24) return st::INVALID_PARAMETER;
    const MemStats s = mm.stats();
    const uint32_t v[8] = {s.total_pages, s.available_pages, s.virtual_committed_bytes, s.virtual_reserved_bytes,
                           s.cache_pages, s.pool_pages, s.stack_pages, s.image_pages};
    for (int i = 0; i < 8; ++i) mem.wr32(va + 4 + 4 * i, v[i]);
    return st::SUCCESS;
}
void Kernel::MmSetAddressProtect(uint32_t base, uint32_t size, uint32_t protect) {
    if (!mm.set_protect(base, size, protect))
        diag.error("MmSetAddressProtect: " + hex32(base) + " (+" + std::to_string(size) + ") is not committed or " +
                   hex32(protect) + " is invalid");
}
void Kernel::MmUnmapIoSpace(uint32_t base, uint32_t size) { mm.unmap_io(base, size); }

NTSTATUS Kernel::NtAllocateVirtualMemory(uint32_t base_va, uint32_t zero_bits, uint32_t size_va, uint32_t type,
                                         uint32_t protect) {
    if (!mem.valid(base_va, 4) || !mem.valid(size_va, 4)) return st::ACCESS_VIOLATION;
    if (zero_bits > 21) return st::INVALID_PARAMETER;
    uint32_t base = mem.rd32(base_va), size = mem.rd32(size_va);
    const NTSTATUS s = mm.allocate_virtual(base, size, type, protect);
    if (nt_success(s)) {
        mem.wr32(base_va, base);
        mem.wr32(size_va, size);
    }
    return s;
}

NTSTATUS Kernel::NtFreeVirtualMemory(uint32_t base_va, uint32_t size_va, uint32_t free_type) {
    if (!mem.valid(base_va, 4) || !mem.valid(size_va, 4)) return st::ACCESS_VIOLATION;
    uint32_t base = mem.rd32(base_va), size = mem.rd32(size_va);
    const NTSTATUS s = mm.free_virtual(base, size, free_type);
    if (nt_success(s)) {
        mem.wr32(base_va, base);
        mem.wr32(size_va, size);
    }
    return s;
}

NTSTATUS Kernel::NtQueryVirtualMemory(uint32_t va, uint32_t info_va) {
    MemBasicInfo m;
    const NTSTATUS s = mm.query_virtual(va, m);
    if (!nt_success(s)) return s;
    const uint32_t v[7] = {m.base, m.alloc_base, m.alloc_protect, m.region_size, m.state, m.protect, m.type};
    for (int i = 0; i < 7; ++i) mem.wr32(info_va + 4 * i, v[i]);
    return st::SUCCESS;
}

NTSTATUS Kernel::NtProtectVirtualMemory(uint32_t base_va, uint32_t size_va, uint32_t new_protect, uint32_t old_va) {
    uint32_t base = mem.rd32(base_va), size = mem.rd32(size_va), old = 0;
    const NTSTATUS s = mm.protect_virtual(base, size, new_protect, old);
    if (nt_success(s)) {
        mem.wr32(base_va, base);
        mem.wr32(size_va, size);
        if (old_va) mem.wr32(old_va, old);
    }
    return s;
}

// ---------------------------------------------------------------------------------------------------------------
// Ob

NTSTATUS Kernel::NtClose(uint32_t handle) {
    const NTSTATUS s = ob.close(handle);
    if (s == st::INVALID_HANDLE) diag.warn("NtClose: invalid handle " + hex32(handle) + " (double close?)");
    return s;
}

NTSTATUS Kernel::NtDuplicateObject(uint32_t src, uint32_t dst_va, uint32_t options) {
    uint32_t dst = 0;
    const NTSTATUS s = ob.duplicate(src, dst, options);
    if (nt_success(s)) mem.wr32(dst_va, dst);
    return s;
}

NTSTATUS Kernel::ObReferenceObjectByHandle(uint32_t handle, uint32_t type_va, uint32_t object_va) {
    const uint32_t type = type_from_va(type_va);
    if (type == 0xFE) return st::OBJECT_TYPE_MISMATCH;
    uint32_t body = 0;
    NTSTATUS s;
    if (handle == 0xFFFFFFFE) {  // NtCurrentThread()
        body = sched.current_thread_object();
        Object* o = ob.get(body);
        if (!o) return st::INVALID_HANDLE;
        if (type != ObjectManager::kAnyType && type != static_cast<uint32_t>(o->type)) return st::OBJECT_TYPE_MISMATCH;
        ob.reference(body);
        s = st::SUCCESS;
    } else {
        s = ob.by_handle(handle, type, body, true);
    }
    if (nt_success(s)) mem.wr32(object_va, body);
    return s;
}

NTSTATUS Kernel::ObReferenceObjectByName(uint32_t name_va, uint32_t, uint32_t type_va, uint32_t, uint32_t object_va) {
    const uint32_t type = type_from_va(type_va);
    if (type == 0xFE) return st::OBJECT_TYPE_MISMATCH;
    const std::string name = read_ansi(name_va);
    uint32_t body = 0;
    NTSTATUS s = ob.by_name(name, type, body, true);
    if (s == st::OBJECT_NAME_NOT_FOUND) s = ob.by_name(ob.resolve_links(name), type, body, true);
    if (nt_success(s)) mem.wr32(object_va, body);
    return s;
}

NTSTATUS Kernel::ObReferenceObjectByPointer(uint32_t object, uint32_t type_va) {
    Object* o = ob.get(object);
    if (!o) {
        diag.error("ObReferenceObjectByPointer: " + hex32(object) + " is not a live object");
        return st::INVALID_PARAMETER;
    }
    const uint32_t type = type_from_va(type_va);
    if (type != ObjectManager::kAnyType && type != static_cast<uint32_t>(o->type)) return st::OBJECT_TYPE_MISMATCH;
    ob.reference(object);
    return st::SUCCESS;
}

NTSTATUS Kernel::ObOpenObjectByName(uint32_t oa_va, uint32_t type_va, uint32_t, uint32_t handle_va) {
    std::string name;
    NTSTATUS err;
    if (!object_name(oa_va, name, err)) return err;
    const uint32_t type = type_from_va(type_va);
    if (type == 0xFE) return st::OBJECT_TYPE_MISMATCH;
    uint32_t body = 0, h = 0;
    NTSTATUS s = ob.by_name(name, type, body, false);
    if (s == st::OBJECT_NAME_NOT_FOUND) s = ob.by_name(ob.resolve_links(name), type, body, false);
    if (!nt_success(s)) return s;
    s = ob.insert_handle(body, h);
    if (nt_success(s)) mem.wr32(handle_va, h);
    return s;
}

NTSTATUS Kernel::ObOpenObjectByPointer(uint32_t object, uint32_t type_va, uint32_t handle_va) {
    Object* o = ob.get(object);
    if (!o) return st::INVALID_PARAMETER;
    const uint32_t type = type_from_va(type_va);
    if (type != ObjectManager::kAnyType && type != static_cast<uint32_t>(o->type)) return st::OBJECT_TYPE_MISMATCH;
    uint32_t h = 0;
    const NTSTATUS s = ob.insert_handle(object, h);
    if (nt_success(s)) mem.wr32(handle_va, h);
    return s;
}

void Kernel::ObfDereferenceObject(uint32_t object) { ob.dereference(object); }
void Kernel::ObfReferenceObject(uint32_t object) { ob.reference(object); }

}  // namespace ngb::kshim
