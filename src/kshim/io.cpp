// SPDX-License-Identifier: GPL-3.0-or-later
// Io manager: device objects, IRPs and the driver dispatch the title's own drivers use (ADR 0023 follow-up: the
// title links XAPI's USB and memory-unit drivers, which create devices and pass IRPs through the kernel).
//
// Layouts (Xbox kernel, 32-bit). Names follow nxdk's xboxkrnl.h (CC0, layouts only); the offsets the title's code
// reads were checked against its lifted code on the host boot harness (DeviceExtension @0x18, StackSize @0x1E,
// IoStatus.Status @0x10, Tail.Overlay.CurrentStackLocation @0x5C, IO_STACK_LOCATION.Control @3, DRIVER_OBJECT
// MajorFunction @0xC). Fields marked (u) are unverified.
//   DRIVER_OBJECT  DriverStartIo @0, DriverDeleteDevice @4, DriverDismountVolume @8, MajorFunction[14] @0xC
//   DEVICE_OBJECT  Type @0 (u16), Size @2, ReferenceCount @4, DriverObject @8, MountedOrSelfDevice @0xC,
//                  CurrentIrp @0x10, Flags @0x14, DeviceExtension @0x18, DeviceType @0x1C (u8), StartIoFlags @0x1D,
//                  StackSize @0x1E (s8), DeletePending @0x1F, SectorSize @0x20, AlignmentRequirement @0x24,
//                  DeviceQueue @0x28 (KDEVICE_QUEUE: Type u16, Size u8, Busy u8 @0x2B, ListHead), DeviceLock (KEVENT)
//                  @0x34, StartIoKey @0x44; 0x48 bytes, the extension follows.
//   IRP            Type @0 (u16), Size @2, Flags @4, ThreadListEntry @8, IoStatus {Status @0x10, Information @0x14},
//                  StackCount @0x18, CurrentLocation @0x19, PendingReturned @0x1A, Cancel @0x1B, UserIosb @0x1C,
//                  UserEvent @0x20, Overlay @0x28 (a LARGE_INTEGER union, 8-aligned: 4 bytes of padding @0x24),
//                  UserBuffer @0x30, SegmentArray @0x34, LockedBufferLength @0x38, Tail.Overlay {DriverContext[5]
//                  @0x3C (u), Thread @0x50 (u), ListEntry @0x54 (u), CurrentStackLocation @0x5C, OriginalFileObject
//                  @0x60 (u)}, 0x64 bytes; the stack locations follow. (CurrentStackLocation @0x5C and the size only
//                  hold with that padding, which is how they agree with nxdk's struct.)
//   IO_STACK_LOCATION  (not in nxdk's header; Cxbx-Reloaded types.h has the first 0x14 bytes, the rest is the NT x86
//                  layout, (u) for Xbox) MajorFunction @0, MinorFunction @1, Flags @2, Control @3, Parameters @4 (16 bytes),
//                  DeviceObject @0x14, FileObject @0x18, CompletionRoutine @0x1C, Context @0x20; 0x24 bytes.
// Semantics follow the documented NT I/O manager (IoCallDriver, IoCompleteRequest, IoStartPacket in the Windows
// driver documentation); Xbox differences are not documented publicly, so this is the NT behaviour (unverified).
#include <algorithm>
#include <cctype>

#include "kernel.hpp"

namespace ngb::kshim {

namespace io {
constexpr uint32_t kDeviceSize = 0x48, kIrpSize = 0x64, kStackSize = 0x24, kMajorCount = 14;
constexpr uint16_t kTypeDevice = 3, kTypeIrp = 6, kTypeDeviceQueue = 0x14;
constexpr uint8_t kSlPendingReturned = 0x01, kSlInvokeOnCancel = 0x20, kSlInvokeOnSuccess = 0x40,
                  kSlInvokeOnError = 0x80;
constexpr NTSTATUS kMoreProcessingRequired = 0xC0000016, kInvalidDeviceRequest = 0xC0000010;
constexpr uint32_t kTag = 0x206F4920;  // "Io  "
}  // namespace io

uint32_t Kernel::call_guest(uint32_t routine, const uint32_t* args, uint32_t n, const char* who) {
    if (!routine) {
        diag.error(std::string(who) + ": NULL routine");
        return st::INVALID_PARAMETER;
    }
    if (!guest_call) {
        diag.fatal(std::string(who) + ": guest routine " + hex32(routine) + " needs the runtime's guest_call hook");
        return st::NOT_IMPLEMENTED;
    }
    return guest_call(routine, args, n);
}

NTSTATUS Kernel::IoCreateDevice(uint32_t driver, uint32_t ext_size, uint32_t name_va, uint32_t type, uint32_t,
                                uint32_t device_va) {
    if (!mem.valid(device_va, 4)) return st::ACCESS_VIOLATION;
    std::string name;
    if (name_va) {
        name = read_ansi(name_va);
        std::string key = name;
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (devices_by_name_.count(key)) return st::OBJECT_NAME_COLLISION;
        name = key;
    }
    const uint32_t ext = (ext_size + 3) & ~3u;
    const uint32_t dev = pool.alloc(io::kDeviceSize + ext, io::kTag);
    if (!dev) return st::INSUFFICIENT_RESOURCES;
    mem.fill(dev, 0, io::kDeviceSize + ext);
    mem.wr16(dev + 0x00, io::kTypeDevice);
    mem.wr16(dev + 0x02, static_cast<uint16_t>(io::kDeviceSize + ext));
    mem.wr32(dev + 0x08, driver);
    mem.wr32(dev + 0x0C, dev);  // MountedOrSelfDevice: itself until a file system mounts on it (u)
    mem.wr32(dev + 0x18, ext ? dev + io::kDeviceSize : 0);
    mem.wr8(dev + 0x1C, static_cast<uint8_t>(type));
    mem.wr8(dev + 0x1E, 1);  // StackSize
    mem.wr16(dev + 0x28, io::kTypeDeviceQueue);
    mem.wr8(dev + 0x2A, 0x0C);
    mem.wr32(dev + 0x2C, dev + 0x2C);  // empty DeviceListHead (the queue itself is kept host-side)
    mem.wr32(dev + 0x30, dev + 0x2C);
    KeInitializeEvent(dev + 0x34, 1, 1);  // DeviceLock: synchronization event, signalled
    if (!name.empty()) devices_by_name_[name] = dev;
    dev_queue_[dev];
    mem.wr32(device_va, dev);
    diag.debug("IoCreateDevice: " + hex32(dev) + (name.empty() ? "" : " '" + name + "'") + " type " + hex32(type));
    return st::SUCCESS;
}

void Kernel::IoDeleteDevice(uint32_t dev) {
    if (!dev_queue_.count(dev)) {
        diag.error("IoDeleteDevice: " + hex32(dev) + " is not a device this kernel created");
        return;
    }
    if (!dev_queue_[dev].empty()) diag.warn("IoDeleteDevice: " + hex32(dev) + " still has queued packets");
    dev_queue_.erase(dev);
    for (auto it = devices_by_name_.begin(); it != devices_by_name_.end();)
        it = it->second == dev ? devices_by_name_.erase(it) : std::next(it);
    pool.free(dev);
}

uint32_t Kernel::device_by_name(const std::string& name) const {
    std::string key = name;
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    auto it = devices_by_name_.find(key);
    return it == devices_by_name_.end() ? 0 : it->second;
}

size_t Kernel::queued_packets(uint32_t dev) const {
    auto it = dev_queue_.find(dev);
    return it == dev_queue_.end() ? 0 : it->second.size();
}

uint32_t Kernel::IoAllocateIrp(uint32_t stack_size) {
    const uint32_t n = stack_size & 0xFF;
    const uint32_t size = io::kIrpSize + n * io::kStackSize;
    const uint32_t irp = pool.alloc(size, io::kTag);
    if (!irp) return 0;
    IoInitializeIrp(irp, size, n);
    irps_[irp] = size;
    return irp;
}

void Kernel::IoInitializeIrp(uint32_t irp, uint32_t packet_size, uint32_t stack_size) {
    const uint32_t n = stack_size & 0xFF;
    if (!mem.fill(irp, 0, packet_size & 0xFFFF)) return;
    mem.wr16(irp + 0x00, io::kTypeIrp);
    mem.wr16(irp + 0x02, static_cast<uint16_t>(packet_size));
    mem.wr8(irp + 0x18, static_cast<uint8_t>(n));
    mem.wr8(irp + 0x19, static_cast<uint8_t>(n + 1));
    mem.wr32(irp + 0x08, irp + 0x08);  // empty ThreadListEntry
    mem.wr32(irp + 0x0C, irp + 0x08);
    mem.wr32(irp + 0x5C, irp + io::kIrpSize + n * io::kStackSize);  // one past the last location
}

void Kernel::IoFreeIrp(uint32_t irp) {
    if (!irps_.erase(irp)) {
        diag.error("IoFreeIrp: " + hex32(irp) + " was not allocated by IoAllocateIrp");
        return;
    }
    pool.free(irp);
}

NTSTATUS Kernel::IofCallDriver(uint32_t dev, uint32_t irp) {
    const int8_t loc = static_cast<int8_t>(mem.rd8(irp + 0x19)) - 1;
    if (loc <= 0) {
        diag.fatal("IofCallDriver: IRP " + hex32(irp) + " has no stack location left (NO_MORE_IRP_STACK_LOCATIONS)");
        return st::INVALID_PARAMETER;
    }
    mem.wr8(irp + 0x19, static_cast<uint8_t>(loc));
    const uint32_t sl = mem.rd32(irp + 0x5C) - io::kStackSize;
    mem.wr32(irp + 0x5C, sl);
    mem.wr32(sl + 0x14, dev);
    const uint32_t driver = mem.rd32(dev + 0x08);
    const uint8_t major = mem.rd8(sl + 0);
    if (major >= io::kMajorCount) {
        diag.error("IofCallDriver: major function " + std::to_string(major) + " out of range");
        return st::INVALID_PARAMETER;
    }
    const uint32_t routine = driver ? mem.rd32(driver + 0x0C + 4 * major) : 0;
    if (!routine) return IoInvalidDeviceRequest(dev, irp);
    const uint32_t args[2] = {dev, irp};
    return call_guest(routine, args, 2, "IofCallDriver");
}

void Kernel::IofCompleteRequest(uint32_t irp, uint32_t) {
    const uint8_t count = mem.rd8(irp + 0x18);
    // Walk from the current location up to the originator, calling each completion routine that asks for it.
    while (static_cast<int8_t>(mem.rd8(irp + 0x19)) <= static_cast<int8_t>(count)) {
        const uint32_t sl = mem.rd32(irp + 0x5C);
        const uint8_t control = mem.rd8(sl + 3);
        mem.wr8(irp + 0x1A, control & io::kSlPendingReturned);
        // Advance to the caller's location first (it is that driver's routine being told about completion).
        mem.wr8(irp + 0x19, static_cast<uint8_t>(mem.rd8(irp + 0x19) + 1));
        mem.wr32(irp + 0x5C, sl + io::kStackSize);
        const NTSTATUS status = mem.rd32(irp + 0x10);
        const bool cancelled = mem.rd8(irp + 0x1B) != 0;
        const bool want = (nt_success(status) && (control & io::kSlInvokeOnSuccess)) ||
                          (!nt_success(status) && (control & io::kSlInvokeOnError)) ||
                          (cancelled && (control & io::kSlInvokeOnCancel));
        const uint32_t routine = mem.rd32(sl + 0x1C);
        if (want && routine) {
            const bool top = static_cast<int8_t>(mem.rd8(irp + 0x19)) > static_cast<int8_t>(count);
            const uint32_t upper_dev = top ? 0 : mem.rd32(mem.rd32(irp + 0x5C) + 0x14);
            const uint32_t args[3] = {upper_dev, irp, mem.rd32(sl + 0x20)};
            if (call_guest(routine, args, 3, "IofCompleteRequest") == io::kMoreProcessingRequired) return;
        } else if ((control & io::kSlPendingReturned) &&
                   static_cast<int8_t>(mem.rd8(irp + 0x19)) <= static_cast<int8_t>(count)) {
            const uint32_t up = mem.rd32(irp + 0x5C);
            mem.wr8(up + 3, mem.rd8(up + 3) | io::kSlPendingReturned);  // IoMarkIrpPending on the caller's location
        }
        if (sl) mem.fill(sl + 0x1C, 0, 8);  // CompletionRoutine, Context consumed
    }
    // Final completion for the originator: status block and event.
    if (const uint32_t iosb = mem.rd32(irp + 0x1C)) {
        mem.wr32(iosb, mem.rd32(irp + 0x10));
        mem.wr32(iosb + 4, mem.rd32(irp + 0x14));
    }
    if (const uint32_t ev = mem.rd32(irp + 0x20)) KeSetEvent(ev, 0, 0);
}

void Kernel::start_io(uint32_t dev, uint32_t irp) {
    mem.wr32(dev + 0x10, irp);  // CurrentIrp
    mem.wr8(dev + 0x2B, 1);     // DeviceQueue.Busy
    const uint32_t driver = mem.rd32(dev + 0x08);
    const uint32_t routine = driver ? mem.rd32(driver + 0x00) : 0;  // DriverStartIo
    const uint8_t old = KfRaiseIrql(2);  // StartIo runs at DISPATCH_LEVEL
    const uint32_t args[2] = {dev, irp};
    call_guest(routine, args, 2, "IoStartPacket");
    KfLowerIrql(old);
}

void Kernel::IoStartPacket(uint32_t dev, uint32_t irp, uint32_t) {
    auto it = dev_queue_.find(dev);
    if (it == dev_queue_.end()) {
        diag.error("IoStartPacket: " + hex32(dev) + " is not a device this kernel created");
        return;
    }
    if (mem.rd8(dev + 0x2B)) {  // busy: queue it for IoStartNextPacket
        it->second.push_back(irp);
        return;
    }
    start_io(dev, irp);
}

void Kernel::IoStartNextPacket(uint32_t dev) {
    auto it = dev_queue_.find(dev);
    mem.wr32(dev + 0x10, 0);
    if (it == dev_queue_.end() || it->second.empty()) {
        mem.wr8(dev + 0x2B, 0);
        return;
    }
    const uint32_t irp = it->second.front();
    it->second.pop_front();
    start_io(dev, irp);
}

void Kernel::IoStartNextPacketByKey(uint32_t dev, uint32_t) { IoStartNextPacket(dev); }  // keys not modelled (u)

void Kernel::IoMarkIrpMustComplete(uint32_t irp) {
    // Xbox-only export with no public description; treated as "this IRP will be completed" (no cancel path in this
    // kernel), so only validated and traced.
    if (mem.rd16(irp) != io::kTypeIrp) diag.warn("IoMarkIrpMustComplete: " + hex32(irp) + " is not an IRP");
}

NTSTATUS Kernel::IoInvalidDeviceRequest(uint32_t, uint32_t irp) {
    mem.wr32(irp + 0x10, io::kInvalidDeviceRequest);
    mem.wr32(irp + 0x14, 0);
    IofCompleteRequest(irp, 0);
    return io::kInvalidDeviceRequest;
}

}  // namespace ngb::kshim
