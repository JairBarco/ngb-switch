// SPDX-License-Identifier: GPL-3.0-or-later
// HAL, AV, EEPROM settings, XBE section loading, Xc crypto (published test vectors) and the data exports
// (XboxHardwareInfo, XboxKrnlVersion, LaunchDataPage, XeImageFileName, keys, KdDebuggerNotPresent...).
#include <cstring>

#include "kshim_test.hpp"

using namespace kt;

namespace {
std::string hex(GuestMemory& m, uint32_t va, uint32_t n) {
    std::string s;
    char b[3];
    for (uint32_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, "%02x", m.rd8(va + i));
        s += b;
    }
    return s;
}
}  // namespace

TEST(HalReadSMCTrayState_reports_media) {
    Env e;
    const uint32_t s = e.buf(4), c = e.buf(4);
    CHECK(e.k.HalReadSMCTrayState(s, c) == st::SUCCESS);
    CHECK(e.k.mem.rd32(s) == 0x60);  // media detected
    CHECK(e.k.mem.rd32(c) == 0);
    CHECK(e.k.HalReadSMCTrayState(s, 0) == st::SUCCESS);
    KernelConfig cfg = small_config();
    cfg.tray_state = 0x10;
    Env open(cfg);
    const uint32_t s2 = open.buf(4);
    open.k.HalReadSMCTrayState(s2, 0);
    CHECK(open.k.mem.rd32(s2) == 0x10);  // tray open
}

TEST(HalReadSMBusValue_and_HalWriteSMBusValue) {
    Env e;
    Kernel& k = e.k;
    const uint32_t v = e.buf(4);
    CHECK(k.HalReadSMBusValue(0x21, 0x03, 0, v) == st::SUCCESS);  // SMC tray register (read address form)
    CHECK(k.mem.rd32(v) == 0x60);
    CHECK(k.HalReadSMBusValue(0x20, 0x09, 0, v) == st::SUCCESS && k.mem.rd32(v) == 40);
    CHECK(k.HalReadSMBusValue(0x98, 0x01, 0, v) == st::UNSUCCESSFUL);
    CHECK(e.saw("no emulated device at SMBus 0x00000098"));
    CHECK(k.HalWriteSMBusValue(0x20, 0x0E, 1, 0x1234) == st::SUCCESS);
    CHECK(k.HalReadSMBusValue(0x21, 0x0E, 1, v) == st::SUCCESS && k.mem.rd32(v) == 0x1234);
    CHECK(k.HalReadSMBusValue(0x21, 0x0E, 0, v) == st::SUCCESS && k.mem.rd32(v) == 0x34);
}

TEST(HalReadWritePCISpace_reads_no_device) {
    Env e;
    const uint32_t b = e.buf(4);
    e.k.HalReadWritePCISpace(0, 1, 0, b, 4, 0);
    CHECK(e.k.mem.rd32(b) == 0xFFFFFFFF);
    e.k.HalReadWritePCISpace(0, 1, 0, b, 4, 1);
    CHECK(e.saw("ignored (no PCI devices are emulated"));
}

TEST(shutdown_and_return_to_firmware) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.HalIsResetOrShutdownPending() == 0);
    k.HalRegisterShutdownNotification(0x00015000, 1);
    k.HalRegisterShutdownNotification(0x00015000, 1);  // idempotent
    k.HalReturnToFirmware(2);  // no hook installed: fatal, loud
    CHECK(e.fatals.size() == 1 && e.fatals[0].find("no backend hook") != std::string::npos);
    CHECK(e.saw("1 shutdown notification(s)"));
    CHECK(k.HalIsResetOrShutdownPending() == 1);
    uint32_t routine = 99;
    k.on_return_to_firmware = [&](uint32_t r) { routine = r; };
    k.HalReturnToFirmware(1);
    CHECK(routine == 1 && e.fatals.size() == 1);
    k.HalInitiateShutdown();
    CHECK(routine == 0);
    k.HalRegisterShutdownNotification(0x00015000, 0);
    k.HalReturnToFirmware(1);
    CHECK(e.saw("0 shutdown notification(s)"));
}

TEST(hal_and_av_stubs) {
    Env e;
    Kernel& k = e.k;
    CHECK(k.AvGetSavedDataAddress() == 0);
    k.AvSetSavedDataAddress(0x80001000);
    CHECK(k.AvGetSavedDataAddress() == 0x80001000);
    const uint32_t r = e.buf(4);
    k.mem.wr32(r, 0xFFFF);
    k.AvSendTVEncoderOption(0xFD000000, 6, 0, r);
    CHECK(k.mem.rd32(r) == 0);
    CHECK(k.AvSetDisplayMode(0xFD000000, 0, 0x88070701, 0x18, 640 * 4, 0x80100000) == st::SUCCESS);
    CHECK(e.saw("the renderer owns the display"));
    k.HalEnableSecureTrayEject();
    k.HalWriteSMCScratchRegister(4);
    CHECK(k.FscSetCacheSize(32) == st::SUCCESS && k.FscGetCacheSize() == 32);
    CHECK(k.PhyGetLinkState(0) == 0);        // offline: no link
    CHECK(k.PhyInitialize(0, 0) == st::SUCCESS);
}

TEST(ExQueryNonVolatileSetting_and_ExSaveNonVolatileSetting) {
    KernelConfig c = small_config();
    c.language = 4;            // French
    c.video_flags = 0x10000;   // widescreen
    Env e(c);
    Kernel& k = e.k;
    const uint32_t type = e.buf(4), val = e.buf(4), len = e.buf(4);
    CHECK(k.ExQueryNonVolatileSetting(xc::LANGUAGE, type, val, 4, len) == st::SUCCESS);
    CHECK(k.mem.rd32(type) == 4 && k.mem.rd32(val) == 4 && k.mem.rd32(len) == 4);
    CHECK(k.ExQueryNonVolatileSetting(xc::VIDEO, type, val, 4, len) == st::SUCCESS && k.mem.rd32(val) == 0x10000);
    CHECK(k.ExQueryNonVolatileSetting(xc::FACTORY_AV_REGION, type, val, 4, len) == st::SUCCESS && k.mem.rd32(val) == 0x00400100);
    CHECK(k.ExQueryNonVolatileSetting(xc::FACTORY_GAME_REGION, type, val, 4, len) == st::SUCCESS && k.mem.rd32(val) == 1);
    CHECK(k.ExQueryNonVolatileSetting(xc::AUDIO, type, val, 4, 0) == st::SUCCESS);
    CHECK(k.ExQueryNonVolatileSetting(xc::LANGUAGE, type, val, 2, len) == st::BUFFER_TOO_SMALL);
    CHECK(k.ExQueryNonVolatileSetting(0x101, type, val, 4, len) == st::INVALID_PARAMETER);  // MAC address
    CHECK(e.saw("EEPROM value 0x00000101 is not emulated"));
    k.mem.wr32(val, 2);
    CHECK(k.ExSaveNonVolatileSetting(xc::LANGUAGE, 4, val, 4) == st::SUCCESS);
    CHECK(k.ExQueryNonVolatileSetting(xc::LANGUAGE, type, val, 4, len) == st::SUCCESS && k.mem.rd32(val) == 2);
    CHECK(k.ExSaveNonVolatileSetting(xc::FACTORY_GAME_REGION, 4, val, 4) == st::INVALID_PARAMETER);
    CHECK(k.ExSaveNonVolatileSetting(xc::LANGUAGE, 4, val, 2) == st::INVALID_PARAMETER);
}

TEST(ExQueryNonVolatileSetting_returns_every_configured_xbox_language) {
    // KernelConfig::language is filled from [general] game_language (settings::xbox_language_id): 1 English .. 9 Portuguese.
    for (uint32_t lang = 1; lang <= 9; ++lang) {
        KernelConfig c = small_config();
        c.language = lang;
        Env e(c);
        const uint32_t type = e.buf(4), val = e.buf(4), len = e.buf(4);
        CHECK(e.k.ExQueryNonVolatileSetting(xc::LANGUAGE, type, val, 4, len) == st::SUCCESS && e.k.mem.rd32(val) == lang);
    }
    KernelConfig d = small_config();  // default stays English
    CHECK(d.language == 1);
}

TEST(XeLoadSection_and_XeUnloadSection) {
    Env e;
    Kernel& k = e.k;
    // A synthetic section: 0x1800 bytes of virtual size, 0x10 raw bytes from "the XBE".
    const uint32_t sec_va = e.buf(0x2000);
    k.mem.fill(sec_va, 0xCC, 0x1800);
    const uint32_t hdr = e.buf(0x38), head = e.buf(2), tail = e.buf(2);
    k.mem.wr32(hdr + 4, sec_va);
    k.mem.wr32(hdr + 8, 0x1800);
    k.mem.wr32(hdr + 0xC, 0x4000);
    k.mem.wr32(hdr + 0x10, 0x10);
    k.mem.wr32(hdr + 0x1C, head);
    k.mem.wr32(hdr + 0x20, tail);
    CHECK(k.XeLoadSection(hdr) == st::UNSUCCESSFUL);  // no reader yet: loud
    CHECK(e.saw("no section reader is installed"));
    uint32_t asked = 0;
    k.section_reader = [&](uint32_t raw, uint32_t size, uint8_t* dst) {
        asked = raw;
        for (uint32_t i = 0; i < size; ++i) dst[i] = static_cast<uint8_t>(i + 1);
        return true;
    };
    CHECK(k.XeLoadSection(hdr) == st::SUCCESS);
    CHECK(asked == 0x4000);
    CHECK(k.mem.rd8(sec_va) == 1 && k.mem.rd8(sec_va + 15) == 16 && k.mem.rd8(sec_va + 16) == 0);  // tail zeroed
    CHECK(k.mem.rd32(hdr + 0x18) == 1 && k.mem.rd16(head) == 1 && k.mem.rd16(tail) == 1);
    CHECK(k.XeLoadSection(hdr) == st::SUCCESS);
    CHECK(k.mem.rd32(hdr + 0x18) == 2);
    CHECK(k.XeUnloadSection(hdr) == st::SUCCESS);
    CHECK(k.mem.rd8(sec_va) == 1);  // still referenced
    CHECK(k.XeUnloadSection(hdr) == st::SUCCESS);
    CHECK(k.mem.rd8(sec_va) == 0 && k.mem.rd16(head) == 0);
    CHECK(k.XeUnloadSection(hdr) == st::INVALID_PARAMETER);
    k.section_reader = [](uint32_t, uint32_t, uint8_t*) { return false; };
    CHECK(k.XeLoadSection(hdr) == st::UNSUCCESSFUL);
    CHECK(k.XeLoadSection(0x7FFF0000) == st::ACCESS_VIOLATION);
}

TEST(XcSHA_test_vectors) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ctx = e.buf(128), dig = e.buf(20);
    k.XcSHAInit(ctx);
    k.XcSHAUpdate(ctx, e.cstr("abc"), 3);
    k.XcSHAFinal(ctx, dig);
    CHECK(hex(k.mem, dig, 20) == "a9993e364706816aba3e25717850c26c9cd0d89d");  // FIPS 180 "abc"
    k.XcSHAInit(ctx);
    const std::string two = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    k.XcSHAUpdate(ctx, e.cstr(two.substr(0, 10)), 10);  // split across calls
    k.XcSHAUpdate(ctx, e.cstr(two.substr(10)), static_cast<uint32_t>(two.size() - 10));
    k.XcSHAFinal(ctx, dig);
    CHECK(hex(k.mem, dig, 20) == "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    k.XcSHAInit(ctx);
    k.XcSHAUpdate(ctx, 0, 0);
    k.XcSHAFinal(ctx, dig);
    CHECK(hex(k.mem, dig, 20) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");  // empty
}

TEST(XcRC4_test_vector) {
    Env e;
    Kernel& k = e.k;
    const uint32_t s = e.buf(258), data = e.cstr("Plaintext");
    k.XcRC4Key(s, 3, e.cstr("Key"));
    k.XcRC4Crypt(s, 9, data);
    CHECK(hex(k.mem, data, 9) == "bbf316e8d940af0ad3");
    k.XcRC4Key(s, 3, e.cstr("Key"));
    k.XcRC4Crypt(s, 4, data);  // in two pieces: the state carries over
    k.XcRC4Crypt(s, 5, data + 4);
    CHECK(k.mem.read_cstr(data) == "Plaintext");
    k.XcRC4Key(s, 0, data);
    CHECK(e.saw("XcRC4Key: empty key"));
}

TEST(XcHMAC_rfc2202_vectors) {
    Env e;
    Kernel& k = e.k;
    const uint32_t key = e.buf(80), out = e.buf(20);
    k.mem.fill(key, 0x0B, 20);
    k.XcHMAC(key, 20, e.cstr("Hi "), 3, e.cstr("There"), 5, out);  // data given in two parts
    CHECK(hex(k.mem, out, 20) == "b617318655057264e28bc0b6fb378c8ef146be00");
    k.XcHMAC(e.cstr("Jefe"), 4, e.cstr("what do ya want for nothing?"), 28, 0, 0, out);
    CHECK(hex(k.mem, out, 20) == "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");
    k.mem.fill(key, 0xAA, 80);  // key longer than the block: hashed first
    k.XcHMAC(key, 80, e.cstr("Test Using Larger Than Block-Size Key - Hash Key First"), 54, 0, 0, out);
    CHECK(hex(k.mem, out, 20) == "aa4ae5e15272d00e95705637ce8a3b55ed402112");
}

TEST(data_exports_contents) {
    Env e;
    Kernel& k = e.k;
    const uint32_t ver = k.data_address(324);
    CHECK(k.mem.rd16(ver) == 1 && k.mem.rd16(ver + 2) == 0 && k.mem.rd16(ver + 4) == 5838 && k.mem.rd16(ver + 6) == 1);
    CHECK(k.mem.rd32(k.data_address(322)) == 0);         // XboxHardwareInfo.Flags: retail
    CHECK(k.mem.rd8(k.data_address(89)) == 1);           // KdDebuggerNotPresent
    CHECK(k.mem.rd8(k.data_address(88)) == 0);           // KdDebuggerEnabled
    CHECK(k.mem.rd32(k.data_address(40)) == 3);          // HalDiskCachePartitionCount
    CHECK(e.ansi_text(k.data_address(326)) == "\\Device\\CdRom0\\default.xbe");  // XeImageFileName
    CHECK(e.ansi_text(k.data_address(41)).size() > 0);   // HalDiskModelNumber
    CHECK(e.ansi_text(k.data_address(42)) == "0000000000");  // HalDiskSerialNumber
    CHECK(k.mem.rd32(k.data_address(164)) == 0);         // LaunchDataPage: cold boot
    // Key material is zero by design.
    for (uint32_t ord : {321u, 323u, 325u, 353u})
        for (uint32_t i = 0; i < 16; ++i) CHECK(k.mem.rd8(k.data_address(ord) + i) == 0);
    for (uint32_t i = 0; i < 256; ++i) CHECK(k.mem.rd8(k.data_address(354) + i) == 0);
    for (uint32_t i = 0; i < 284; ++i) CHECK(k.mem.rd8(k.data_address(355) + i) == 0);
    // Opaque blocks exist and are zero: MmGlobalData, ObpObjectHandleTable, IdexChannelObject, HalBootSMCVideoMode.
    for (uint32_t ord : {102u, 245u, 357u, 356u}) CHECK(k.mem.rd32(k.data_address(ord)) == 0);
    // Object type exports carry their pool tag and map back to object types.
    CHECK(k.mem.rd32(k.data_address(16) + 0x18) == 0x746E7645);  // ExEventObjectType "Evnt"
    for (uint32_t ord : {16u, 22u, 30u, 31u, 64u, 70u, 71u, 240u, 249u, 259u})
        CHECK(k.type_from_va(k.data_address(ord)) != 0xFE);
    CHECK(k.type_from_va(k.data_address(16)) == static_cast<uint32_t>(ObType::Event));
    CHECK(k.type_from_va(k.data_address(71)) == static_cast<uint32_t>(ObType::File));
    // KeTickCount / KeInterruptTime / KeSystemTime / KeTimeIncrement / KiBugCheckData are covered in test_time_sync.
}

TEST(set_launch_data_persists_a_page) {
    Env e;
    Kernel& k = e.k;
    const uint32_t page = k.set_launch_data(0x4E470001, "\\Device\\CdRom0\\default.xbe", {1, 2, 3});
    CHECK(page >= kKernelAlias);
    CHECK(k.mem.rd32(k.data_address(164)) == page);
    CHECK(k.mem.rd32(page + 4) == 0x4E470001);
    CHECK(k.mem.read_cstr(page + 8) == "\\Device\\CdRom0\\default.xbe");
    CHECK(k.mem.rd8(page + 0x400) == 1 && k.mem.rd8(page + 0x402) == 3);
    CHECK(k.set_launch_data(1, "x", {}) == page);  // reused
    const size_t live = k.mm.live().size();
    CHECK(k.mm.report_leaks(Sev::Debug) == live);  // persisted: not a leak
    for (const auto& a : k.mm.live()) CHECK(a.base != page - kKernelAlias);
}

// Interrupt objects and the HAL interrupt controller (KERNEL_SHIM.md section 9a). Delivery to the guest ISR is the
// scheduler side's job (tests/glue/test_glue_interrupts.cpp); here: layouts, return values, the enable mask and the
// notifications the scheduler side receives.
TEST(KeInitializeInterrupt_layout_and_HalGetInterruptVector) {
    Env e;
    Kernel& k = e.k;
    const uint32_t irql_va = e.buf(4);
    CHECK(k.HalGetInterruptVector(3, irql_va) == 0x33);  // NV2A's IRQ 3 (Cxbx-Reloaded IRQNames, (1))
    CHECK(k.mem.rd8(irql_va) == 24);                     // 27 - level
    CHECK(k.HalGetInterruptVector(0, irql_va) == 0x30 && k.mem.rd8(irql_va) == 27);
    k.mem.wr8(irql_va, 0x5A);
    CHECK(k.HalGetInterruptVector(28, irql_va) == 0 && k.mem.rd8(irql_va) == 0x5A);  // out of range: untouched
    const uint32_t intr = e.buf(0x70);
    k.mem.fill(intr, 0xCC, 0x70);
    k.KeInitializeInterrupt(intr, 0x00012000, 0x00034000, 0x33, 24, 0, 0);
    CHECK(k.mem.rd32(intr + 0x00) == 0x00012000);  // ServiceRoutine
    CHECK(k.mem.rd32(intr + 0x04) == 0x00034000);  // ServiceContext
    CHECK(k.mem.rd32(intr + 0x08) == 3);           // BusInterruptLevel = vector - 0x30
    CHECK(k.mem.rd32(intr + 0x0C) == 24);          // Irql
    CHECK(k.mem.rd8(intr + 0x10) == 0);            // Connected
    CHECK(k.mem.rd8(intr + 0x12) == 0);            // Mode: LevelSensitive
    CHECK(k.mem.rd32(intr + 0x14) == 0 && k.mem.rd32(intr + 0x6C) == 0);  // ServiceCount, DispatchCode zeroed
    k.KeInitializeInterrupt(intr, 1, 2, 0x10, 5, 1, 0);  // not a bus vector: warned, connect refuses it
    CHECK(e.saw("KeInitializeInterrupt: vector 0x00000010"));
    CHECK(k.KeConnectInterrupt(intr) == 0);
}

TEST(KeConnectInterrupt_KeDisconnectInterrupt_and_the_enable_mask) {
    Env e;
    Kernel& k = e.k;
    const uint32_t a = e.buf(0x70), b = e.buf(0x70);
    k.KeInitializeInterrupt(a, 0x12000, 0, 0x33, 24, 0, 0);
    k.KeInitializeInterrupt(b, 0x13000, 0, 0x33, 24, 0, 1);
    CHECK(k.interrupt_object(3) == 0);
    CHECK(k.KeConnectInterrupt(a) == 1);
    CHECK(k.mem.rd8(a + 0x10) == 1);
    CHECK(k.interrupt_object(3) == a);
    CHECK(e.sched.interrupt_changes == std::vector<uint32_t>{3});
    CHECK(k.KeConnectInterrupt(a) == 0);  // already connected
    CHECK(k.KeConnectInterrupt(b) == 0);  // level taken (no shared vectors)
    CHECK(e.saw("ShareVector is not supported"));
    // HalDisableSystemInterrupt masks without disconnecting; HalEnableSystemInterrupt unmasks.
    k.HalDisableSystemInterrupt(3);
    CHECK(k.interrupt_object(3) == 0 && k.mem.rd8(a + 0x10) == 1);
    k.HalEnableSystemInterrupt(3, 0);
    CHECK(k.interrupt_object(3) == a);
    CHECK(k.KeDisconnectInterrupt(b) == 0);  // never connected
    CHECK(k.KeDisconnectInterrupt(a) == 1);
    CHECK(k.mem.rd8(a + 0x10) == 0 && k.interrupt_object(3) == 0);
    CHECK(k.KeDisconnectInterrupt(a) == 0);  // twice
    CHECK(k.KeConnectInterrupt(b) == 1);     // the level is free again
    CHECK(e.sched.interrupt_changes == (std::vector<uint32_t>{3, 3, 3, 3, 3}));
    k.HalEnableSystemInterrupt(40, 0);
    CHECK(e.saw("HalEnableSystemInterrupt: bus level 40 out of range"));
    CHECK(k.KeIsExecutingDpc() == 0);  // the stub has no DPC context
    // Through the thunk ABI: KeInitializeInterrupt pops 28 bytes, KeConnectInterrupt returns BOOLEAN in eax.
    const uint32_t c = e.buf(0x70);
    CpuRegs r = e.stack({c, 0x14000, 0x77, 0x35, 22, 1, 0});
    const uint32_t esp = r.esp;
    k.call(109, r);
    CHECK(r.esp == esp + 32 && k.mem.rd32(c + 8) == 5 && k.mem.rd8(c + 0x12) == 1);
    r = e.stack({c});
    k.call(98, r);
    CHECK(r.eax == 1 && k.interrupt_object(5) == c);
    const uint32_t irql_va = e.buf(4);
    r = e.stack({5, irql_va});
    k.call(44, r);
    CHECK(r.eax == 0x35 && k.mem.rd8(irql_va) == 22);
    r = e.stack({});
    k.call(121, r);  // KeIsExecutingDpc
    CHECK(r.eax == 0);
    r = e.stack({c});
    k.call(100, r);
    CHECK(r.eax == 1 && k.interrupt_object(5) == 0);
    CHECK(e.fatals.empty());
}

// KeSynchronizeExecution runs the routine through guest_call at the interrupt object's IRQL with its context, and
// returns the routine's BOOLEAN (low byte of eax). Synthetic routine VA and context.
TEST(KeSynchronizeExecution_runs_the_routine_at_the_interrupt_irql) {
    Env e;
    Kernel& k = e.k;
    const uint32_t intr = e.buf(0x70);
    k.KeInitializeInterrupt(intr, 0x12000, 0, 0x35, 22, 0, 0);
    uint32_t seen_routine = 0, seen_ctx = 0, seen_n = 0;
    uint8_t seen_irql = 0;
    k.guest_call = [&](uint32_t routine, const uint32_t* a, uint32_t n) -> uint32_t {
        seen_routine = routine;
        seen_n = n;
        seen_ctx = n ? a[0] : 0;
        seen_irql = k.KeGetCurrentIrql();
        return 0x1234501;  // only the low byte is the BOOLEAN
    };
    CHECK(k.KeSynchronizeExecution(intr, 0x13000, 0xABCD) == 1);
    CHECK(seen_routine == 0x13000 && seen_n == 1 && seen_ctx == 0xABCD && seen_irql == 22);
    CHECK(k.KeGetCurrentIrql() == 0);  // lowered again
    // Through the thunk ABI: stdcall, 12 bytes popped, BOOLEAN in eax.
    CpuRegs r = e.stack({intr, 0x14000, 0x77});
    const uint32_t esp = r.esp;
    k.call(153, r);
    CHECK(r.eax == 1 && r.esp == esp + 16 && seen_routine == 0x14000 && seen_ctx == 0x77);
    CHECK(e.fatals.empty() && !e.saw("KfRaiseIrql"));
}
