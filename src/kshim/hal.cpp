// SPDX-License-Identifier: GPL-3.0-or-later
// HAL, AV and XBE section exports. Hardware is not emulated: the SMC/SMBus answers come from a small fixed table,
// PCI configuration space reads as "no device", AV calls are accepted and traced (the renderer owns the display),
// and HalReturnToFirmware hands control to the backend. Values: docs/architecture/KERNEL_SHIM.md section 7.
#include <algorithm>

#include "kernel.hpp"

namespace ngb::kshim {

namespace {
constexpr uint32_t kSmc = 0x20;  // SMC slave address (write form; the read form 0x21 is folded onto it)
}  // namespace

uint32_t Kernel::sm_value(uint32_t address, uint32_t command) const {
    auto it = smbus_writes_.find(((address & ~1u) << 8) | (command & 0xFF));
    if (it != smbus_writes_.end()) return it->second;
    if ((address & ~1u) == kSmc) {
        switch (command & 0xFF) {
            case 0x03: return cfg.tray_state;  // tray state register
            case 0x09: return 40;              // CPU temperature, degrees C (plausible constant)
            case 0x0A: return 35;              // board temperature
            default: break;
        }
    }
    return 0xFFFFFFFF;
}

NTSTATUS Kernel::HalReadSMCTrayState(uint32_t state_va, uint32_t count_va) {
    mem.wr32(state_va, cfg.tray_state);
    if (count_va) mem.wr32(count_va, tray_changes_);
    return st::SUCCESS;
}

NTSTATUS Kernel::HalReadSMBusValue(uint32_t address, uint32_t command, uint32_t read_word, uint32_t value_va) {
    const uint32_t v = sm_value(address, command);
    if (v == 0xFFFFFFFF) {
        diag.warn("HalReadSMBusValue: no emulated device at SMBus " + hex32(address) + " command " + hex32(command));
        return st::UNSUCCESSFUL;
    }
    mem.wr32(value_va, (read_word & 0xFF) ? (v & 0xFFFF) : (v & 0xFF));
    return st::SUCCESS;
}

NTSTATUS Kernel::HalWriteSMBusValue(uint32_t address, uint32_t command, uint32_t write_word, uint32_t value) {
    smbus_writes_[((address & ~1u) << 8) | (command & 0xFF)] = (write_word & 0xFF) ? (value & 0xFFFF) : (value & 0xFF);
    diag.debug("HalWriteSMBusValue " + hex32(address) + " cmd " + hex32(command) + " = " + hex32(value) + " (recorded, no hardware)");
    return st::SUCCESS;
}

void Kernel::HalReadWritePCISpace(uint32_t bus, uint32_t slot, uint32_t reg, uint32_t buffer, uint32_t len, uint32_t write) {
    // Warned once per direction (the first access names its slot), then counted by stub_calls (ADR 0021 F1).
    if (write & 0xFF) {
        if (!pci_write_warned_ && diag.wants(Sev::Warn)) {
            pci_write_warned_ = true;
            diag.warn("HalReadWritePCISpace: write to bus " + std::to_string(bus) + " slot " + std::to_string(slot) +
                      " reg " + hex32(reg) + " ignored (no PCI devices are emulated; further accesses not logged)");
        }
        return;
    }
    mem.fill(buffer, 0xFF, len);  // what an empty PCI slot reads as
    if (!pci_read_warned_ && diag.wants(Sev::Warn)) {
        pci_read_warned_ = true;
        diag.warn("HalReadWritePCISpace: read of bus " + std::to_string(bus) + " slot " + std::to_string(slot) +
                  " returned no device (further reads not logged)");
    }
}

void Kernel::HalRegisterShutdownNotification(uint32_t registration, uint32_t do_register) {
    auto it = std::find(shutdown_regs_.begin(), shutdown_regs_.end(), registration);
    if (do_register & 0xFF) {
        if (it == shutdown_regs_.end()) shutdown_regs_.push_back(registration);
    } else if (it != shutdown_regs_.end()) {
        shutdown_regs_.erase(it);
    }
}

void Kernel::HalReturnToFirmware(uint32_t routine) {
    shutdown_pending_ = true;
    diag.info("HalReturnToFirmware(" + std::to_string(routine) + "), " + std::to_string(shutdown_regs_.size()) +
              " shutdown notification(s) registered");
    if (on_return_to_firmware) on_return_to_firmware(routine);
    else diag.fatal("HalReturnToFirmware: the title asked to leave (routine " + std::to_string(routine) +
                    ") and no backend hook is installed");
}

uint32_t Kernel::HalIsResetOrShutdownPending() { return shutdown_pending_ ? 1 : 0; }

void Kernel::HalInitiateShutdown() {
    shutdown_pending_ = true;
    if (on_return_to_firmware) on_return_to_firmware(0);
    else diag.fatal("HalInitiateShutdown: no backend hook is installed");
}

void Kernel::AvSendTVEncoderOption(uint32_t, uint32_t option, uint32_t param, uint32_t result_va) {
    if (diag.wants(Sev::Debug))  // formatted only when it is emitted (ADR 0021 F1)
        diag.debug("AvSendTVEncoderOption(" + std::to_string(option) + ", " + hex32(param) + ") accepted; the renderer owns the display");
    if (result_va) mem.wr32(result_va, 0);
}

uint32_t Kernel::AvSetDisplayMode(uint32_t, uint32_t, uint32_t mode, uint32_t format, uint32_t pitch, uint32_t fb) {
    if (diag.wants(Sev::Debug))
        diag.debug("AvSetDisplayMode(mode " + hex32(mode) + ", format " + hex32(format) + ", pitch " +
                   std::to_string(pitch) + ", fb " + hex32(fb) + ") accepted; the renderer owns the display");
    return st::SUCCESS;
}

// XBE section header (in guest memory, loaded with the image): Flags @0, VirtualAddress @4, VirtualSize @8,
// RawAddress @0xC, RawSize @0x10, SectionName @0x14, SectionReferenceCount @0x18, HeadSharedPageReferenceCount* @0x1C,
// TailSharedPageReferenceCount* @0x20, SectionDigest[20] @0x24 (xboxdevwiki "XBE" section header layout).
NTSTATUS Kernel::XeLoadSection(uint32_t section) {
    if (!mem.valid(section, 0x38)) return st::ACCESS_VIOLATION;
    const uint32_t rc = mem.rd32(section + 0x18);
    if (rc) {
        mem.wr32(section + 0x18, rc + 1);
        return st::SUCCESS;
    }
    const uint32_t va = mem.rd32(section + 4), vsize = mem.rd32(section + 8);
    const uint32_t raw = mem.rd32(section + 0xC), rsize = mem.rd32(section + 0x10);
    uint8_t* dst = mem.ptr(va, vsize);
    if (!dst) return st::NO_MEMORY;
    if (!section_reader) {
        diag.error("XeLoadSection: section at " + hex32(va) + " needs loading but no section reader is installed");
        return st::UNSUCCESSFUL;
    }
    const uint32_t n = rsize < vsize ? rsize : vsize;
    if (!section_reader(raw, n, dst)) {
        diag.error("XeLoadSection: reading raw " + hex32(raw) + " (+" + std::to_string(n) + ") failed");
        return st::UNSUCCESSFUL;
    }
    mem.fill(va + n, 0, vsize - n);
    for (uint32_t off : {0x1Cu, 0x20u})
        if (const uint32_t p = mem.rd32(section + off)) mem.wr16(p, static_cast<uint16_t>(mem.rd16(p) + 1));
    mem.wr32(section + 0x18, 1);
    return st::SUCCESS;
}

NTSTATUS Kernel::XeUnloadSection(uint32_t section) {
    if (!mem.valid(section, 0x38)) return st::ACCESS_VIOLATION;
    const uint32_t rc = mem.rd32(section + 0x18);
    if (!rc) {
        diag.error("XeUnloadSection: section " + hex32(section) + " is not loaded");
        return st::INVALID_PARAMETER;
    }
    mem.wr32(section + 0x18, rc - 1);
    if (rc == 1) {
        mem.fill(mem.rd32(section + 4), 0, mem.rd32(section + 8));
        for (uint32_t off : {0x1Cu, 0x20u})
            if (const uint32_t p = mem.rd32(section + off)) mem.wr16(p, static_cast<uint16_t>(mem.rd16(p) - 1));
    }
    return st::SUCCESS;
}

// ---- interrupts (KERNEL_SHIM.md section 9a) ----
// KINTERRUPT (nxdk xboxkrnl.h at 848bc0e9b4cf, CC0, layout only): ServiceRoutine @0, ServiceContext @4,
// BusInterruptLevel @8, Irql @0xC, Connected @0x10, ShareVector @0x11, Mode @0x12 (0 LevelSensitive, 1 Latched),
// ServiceCount @0x14, DispatchCode[22] @0x18; 0x70 bytes. The Xbox kernel stores the bus level (vector - 0x30), not
// the vector (Cxbx-Reloaded EmuKrnlKe.cpp KeInitializeInterrupt, (1)). DispatchCode is x86 code on the console; the
// shim never runs it and leaves it zero.
namespace {
constexpr uint32_t kIntrSize = 0x70;
}  // namespace

void Kernel::KeInitializeInterrupt(uint32_t intr, uint32_t routine, uint32_t context, uint32_t vector, uint8_t irql,
                                   uint32_t mode, uint32_t share_vector) {
    mem.fill(intr, 0, kIntrSize);
    mem.wr32(intr + 0x00, routine);
    mem.wr32(intr + 0x04, context);
    mem.wr32(intr + 0x08, vector - kIrqBase);
    mem.wr32(intr + 0x0C, irql);
    mem.wr8(intr + 0x11, static_cast<uint8_t>(share_vector));
    mem.wr8(intr + 0x12, static_cast<uint8_t>(mode));
    if (vector < kIrqBase || vector - kIrqBase > kMaxBusLevel)
        diag.warn("KeInitializeInterrupt: vector " + hex32(vector) + " is not a bus interrupt vector (0x30..0x4B)");
}

uint32_t Kernel::KeConnectInterrupt(uint32_t intr) {
    const uint32_t level = mem.rd32(intr + 0x08);
    if (mem.rd8(intr + 0x10)) return 0;  // already connected
    if (level > kMaxBusLevel) {
        diag.error("KeConnectInterrupt: KINTERRUPT " + hex32(intr) + " has bus level " + std::to_string(level));
        return 0;
    }
    if (irq_obj_[level]) {  // one object per level (Cxbx-Reloaded does the same); shared vectors are not modelled
        diag.warn("KeConnectInterrupt: bus level " + std::to_string(level) + " already has " + hex32(irq_obj_[level]) +
                  (mem.rd8(intr + 0x11) ? " (ShareVector is not supported)" : ""));
        return 0;
    }
    mem.wr8(intr + 0x10, 1);
    irq_obj_[level] = intr;
    HalEnableSystemInterrupt(level, mem.rd8(intr + 0x12));  // tells the scheduler side (interrupt_changed)
    return 1;
}

// KeSynchronizeExecution(Interrupt, SynchronizeRoutine, SynchronizeContext): runs the routine at the interrupt
// object's IRQL, so it cannot race that interrupt's service routine, and returns its BOOLEAN (ntddk semantics; the
// Xbox kernel exports the same function, xboxdevwiki "Kernel" export list, unverified beyond the signature).
uint32_t Kernel::KeSynchronizeExecution(uint32_t intr, uint32_t routine, uint32_t context) {
    uint8_t irql = intr && mem.valid(intr + 0x0C, 4) ? static_cast<uint8_t>(mem.rd32(intr + 0x0C)) : 2;
    if (irql < KeGetCurrentIrql()) irql = KeGetCurrentIrql();
    const uint8_t old = KfRaiseIrql(irql);
    const uint32_t r = call_guest(routine, &context, 1, "KeSynchronizeExecution");
    KfLowerIrql(old);
    return r & 0xFF;
}

uint32_t Kernel::KeDisconnectInterrupt(uint32_t intr) {
    const uint32_t level = mem.rd32(intr + 0x08);
    if (!mem.rd8(intr + 0x10) || level > kMaxBusLevel || irq_obj_[level] != intr) return 0;
    irq_obj_[level] = 0;
    mem.wr8(intr + 0x10, 0);
    HalDisableSystemInterrupt(level);
    return 1;
}

uint32_t Kernel::HalGetInterruptVector(uint32_t level, uint32_t irql_va) {
    if (level > kMaxBusLevel) return 0;  // as Cxbx-Reloaded: no vector, Irql untouched
    if (irql_va) mem.wr8(irql_va, static_cast<uint8_t>(kMaxBusLevel - level));
    return level + kIrqBase;
}

void Kernel::HalEnableSystemInterrupt(uint32_t level, uint32_t /*mode: kept in the KINTERRUPT*/) {
    if (level > kMaxBusLevel) {
        diag.error("HalEnableSystemInterrupt: bus level " + std::to_string(level) + " out of range");
        return;
    }
    irq_enabled_ |= 1u << level;
    sched.interrupt_changed(level);
}

void Kernel::HalDisableSystemInterrupt(uint32_t level) {
    if (level > kMaxBusLevel) {
        diag.error("HalDisableSystemInterrupt: bus level " + std::to_string(level) + " out of range");
        return;
    }
    irq_enabled_ &= ~(1u << level);
    sched.interrupt_changed(level);
}

uint32_t Kernel::interrupt_object(uint32_t level) const {
    if (level > kMaxBusLevel || !(irq_enabled_ & (1u << level))) return 0;
    return irq_obj_[level];
}

}  // namespace ngb::kshim
