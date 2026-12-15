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
    if (write & 0xFF) {
        diag.warn("HalReadWritePCISpace: write to bus " + std::to_string(bus) + " slot " + std::to_string(slot) +
                  " reg " + hex32(reg) + " ignored (no PCI devices are emulated)");
        return;
    }
    mem.fill(buffer, 0xFF, len);  // what an empty PCI slot reads as
    diag.warn("HalReadWritePCISpace: read of bus " + std::to_string(bus) + " slot " + std::to_string(slot) +
              " returned no device");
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
    diag.debug("AvSendTVEncoderOption(" + std::to_string(option) + ", " + hex32(param) + ") accepted; the renderer owns the display");
    if (result_va) mem.wr32(result_va, 0);
}

uint32_t Kernel::AvSetDisplayMode(uint32_t, uint32_t, uint32_t mode, uint32_t format, uint32_t pitch, uint32_t fb) {
    diag.debug("AvSetDisplayMode(mode " + hex32(mode) + ", format " + hex32(format) + ", pitch " + std::to_string(pitch) +
               ", fb " + hex32(fb) + ") accepted; the renderer owns the display");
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

}  // namespace ngb::kshim
