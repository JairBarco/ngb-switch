// SPDX-License-Identifier: GPL-3.0-or-later
// Thunk ABI: how recompiled x86 code reaches an export. The recompiler keeps the guest stack in guest memory and
// eax/ecx/edx/esp in its register model; a kernel call arrives here with esp pointing at the return address.
// stdcall: args at [esp+4], callee pops 4 + argbytes. fastcall: arg0 = ecx, arg1 = edx, the rest on the stack.
// cdecl (DbgPrint, RtlSprintf...): caller pops the arguments; we pop only the return address.
// One bridge per export whose status is IMPL/STUB/FWD; TRACE exports have none and fail loudly with name + ordinal.
#include <array>

#include "kernel.hpp"

namespace ngb::kshim {

namespace {

struct Args {
    Kernel& k;
    CpuRegs& r;
    ExpCc cc;
    uint32_t slot(uint32_t i) const { return k.mem.rd32(r.esp + 4 + 4 * i); }
    // Positional argument n (4-byte slot numbering; a by-value LARGE_INTEGER occupies two slots).
    uint32_t a(uint32_t n) const {
        if (cc == ExpCc::FAST) return n == 0 ? r.ecx : n == 1 ? r.edx : slot(n - 2);
        return slot(n);
    }
    uint64_t a64(uint32_t n) const { return uint64_t(a(n)) | (uint64_t(a(n + 1)) << 32); }
    void ret(uint32_t v) { r.eax = v; }
    void ret64(uint64_t v) { r.eax = uint32_t(v); r.edx = uint32_t(v >> 32); }
};

using Bridge = void (*)(Args&);

#define BR(ord, body) t[ord] = [](Args & x) { Kernel& k = x.k; (void)k; body; }

std::array<Bridge, kLastOrdinal + 1> make_table() {
    std::array<Bridge, kLastOrdinal + 1> t{};
    // ---- Av / Dbg (stubs: traced at debug level) ----
    BR(1, x.ret(k.AvGetSavedDataAddress()));
    BR(2, k.AvSendTVEncoderOption(x.a(0), x.a(1), x.a(2), x.a(3)));
    BR(3, x.ret(k.AvSetDisplayMode(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5))));
    BR(4, k.AvSetSavedDataAddress(x.a(0)));
    // DbgBreakPoint*: warned once per export by call() (STUB path), then counted (stub_calls).
    BR(5, (void)0);
    BR(6, (void)0);
    BR(7, (void)0);  // DbgLoadImageSymbols: no debugger
    BR(8, x.ret(k.DbgPrintFrom(x.slot(0), x.r.esp + 8)));
    BR(9, x.ret(k.HalReadSMCTrayState(x.a(0), x.a(1))));
    BR(10, x.ret(0));  // DbgPrompt: no debugger, empty response
    BR(11, (void)0);   // DbgUnLoadImageSymbols
    // ---- Io manager (io.cpp) ----
    BR(59, x.ret(k.IoAllocateIrp(x.a(0))));
    BR(65, x.ret(k.IoCreateDevice(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5))));
    BR(68, k.IoDeleteDevice(x.a(0)));
    BR(72, k.IoFreeIrp(x.a(0)));
    BR(73, k.IoInitializeIrp(x.a(0), x.a(1), x.a(2)));
    BR(74, x.ret(k.IoInvalidDeviceRequest(x.a(0), x.a(1))));
    BR(81, k.IoStartNextPacket(x.a(0)));
    BR(82, k.IoStartNextPacketByKey(x.a(0), x.a(1)));
    BR(83, k.IoStartPacket(x.a(0), x.a(1), x.a(2)));
    BR(86, x.ret(k.IofCallDriver(x.a(0), x.a(1))));
    BR(87, k.IofCompleteRequest(x.a(0), x.a(1)));
    BR(359, k.IoMarkIrpMustComplete(x.a(0)));
    // ---- Ex ----
    BR(14, x.ret(k.ExAllocatePool(x.a(0))));
    BR(15, x.ret(k.ExAllocatePoolWithTag(x.a(0), x.a(1))));
    BR(17, k.ExFreePool(x.a(0)));
    BR(19, x.ret64(k.ExInterlockedAddLargeInteger(x.a(0), x.a64(1), x.a(3))));
    BR(20, k.ExInterlockedAddLargeStatistic(x.a(0), x.a(1)));
    BR(21, x.ret64(k.ExInterlockedCompareExchange64(x.a(0), x.a(1), x.a(2))));
    BR(23, x.ret(k.ExQueryPoolBlockSize(x.a(0))));
    BR(24, x.ret(k.ExQueryNonVolatileSetting(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(29, x.ret(k.ExSaveNonVolatileSetting(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(32, x.ret(k.ExfInterlockedInsertHeadList(x.a(0), x.a(1))));
    BR(33, x.ret(k.ExfInterlockedInsertTailList(x.a(0), x.a(1))));
    BR(34, x.ret(k.ExfInterlockedRemoveHeadList(x.a(0))));
    BR(35, x.ret(k.FscGetCacheSize()));
    BR(36, (void)0);  // FscInvalidateIdleBlocks: no file system cache
    BR(37, x.ret(k.FscSetCacheSize(x.a(0))));
    // ---- Hal ----
    BR(38, (void)0);  // HalClearSoftwareInterrupt: no interrupt controller
    BR(39, k.HalDisableSystemInterrupt(x.a(0)));
    BR(43, k.HalEnableSystemInterrupt(x.a(0), x.a(1)));
    BR(44, x.ret(k.HalGetInterruptVector(x.a(0), x.a(1))));
    BR(45, x.ret(k.HalReadSMBusValue(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(46, k.HalReadWritePCISpace(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5)));
    BR(47, k.HalRegisterShutdownNotification(x.a(0), x.a(1)));
    BR(48, (void)0);  // HalRequestSoftwareInterrupt
    BR(49, k.HalReturnToFirmware(x.a(0)));
    BR(50, x.ret(k.HalWriteSMBusValue(x.a(0), x.a(1), x.a(2), x.a(3))));
    // ---- Interlocked (fastcall) ----
    BR(51, x.ret(k.InterlockedCompareExchange(x.a(0), x.a(1), x.a(2))));
    BR(52, x.ret(k.InterlockedDecrement(x.a(0))));
    BR(53, x.ret(k.InterlockedIncrement(x.a(0))));
    BR(54, x.ret(k.InterlockedExchange(x.a(0), x.a(1))));
    BR(55, x.ret(k.InterlockedExchangeAdd(x.a(0), x.a(1))));
    BR(56, x.ret(k.InterlockedFlushSList(x.a(0))));
    BR(57, x.ret(k.InterlockedPopEntrySList(x.a(0))));
    BR(58, x.ret(k.InterlockedPushEntrySList(x.a(0), x.a(1))));
    // ---- Io ----
    BR(66, x.ret(k.IoCreateFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8), x.a(9))));
    BR(67, x.ret(k.IoCreateSymbolicLink(x.a(0), x.a(1))));
    BR(69, x.ret(k.IoDeleteSymbolicLink(x.a(0))));
    // ---- Ke ----
    BR(95, k.KeBugCheck(x.a(0)));
    BR(96, k.KeBugCheckEx(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4)));
    BR(97, x.ret(k.KeCancelTimer(x.a(0))));
    BR(99, x.ret(k.KeDelayExecutionThread(x.a(0), x.a(1), x.a(2))));
    BR(98, x.ret(k.KeConnectInterrupt(x.a(0))));
    BR(100, x.ret(k.KeDisconnectInterrupt(x.a(0))));
    BR(101, (void)0);  // KeEnterCriticalRegion: APC disabling has no effect without APCs
    BR(103, x.ret(k.KeGetCurrentIrql()));
    BR(104, x.ret(k.KeGetCurrentThread()));
    BR(107, k.KeInitializeDpc(x.a(0), x.a(1), x.a(2)));
    BR(108, k.KeInitializeEvent(x.a(0), x.a(1), x.a(2)));
    BR(109, k.KeInitializeInterrupt(x.a(0), x.a(1), x.a(2), x.a(3), static_cast<uint8_t>(x.a(4)), x.a(5), x.a(6)));
    BR(110, k.KeInitializeMutant(x.a(0), x.a(1)));
    BR(112, k.KeInitializeSemaphore(x.a(0), static_cast<int32_t>(x.a(1)), static_cast<int32_t>(x.a(2))));
    BR(113, k.KeInitializeTimerEx(x.a(0), x.a(1)));
    BR(119, x.ret(k.KeInsertQueueDpc(x.a(0), x.a(1), x.a(2))));
    BR(121, x.ret(k.KeIsExecutingDpc()));
    BR(122, (void)0);  // KeLeaveCriticalRegion
    BR(123, x.ret(static_cast<uint32_t>(k.KePulseEvent(x.a(0), static_cast<int32_t>(x.a(1)), x.a(2)))));
    BR(124, x.ret(static_cast<uint32_t>(k.KeQueryBasePriorityThread(x.a(0)))));
    BR(125, x.ret64(k.KeQueryInterruptTime()));
    BR(126, x.ret64(k.KeQueryPerformanceCounter()));
    BR(127, x.ret64(k.KeQueryPerformanceFrequency()));
    BR(128, k.KeQuerySystemTime(x.a(0)));
    BR(129, x.ret(k.KeRaiseIrqlToDpcLevel()));
    BR(130, x.ret(k.KeRaiseIrqlToSynchLevel()));
    BR(131, x.ret(static_cast<uint32_t>(k.KeReleaseMutant(x.a(0), static_cast<int32_t>(x.a(1)), x.a(2), x.a(3)))));
    BR(132, x.ret(static_cast<uint32_t>(k.KeReleaseSemaphore(x.a(0), static_cast<int32_t>(x.a(1)), static_cast<int32_t>(x.a(2)), x.a(3)))));
    BR(137, x.ret(k.KeRemoveQueueDpc(x.a(0))));
    BR(138, x.ret(static_cast<uint32_t>(k.KeResetEvent(x.a(0)))));
    BR(139, x.ret(st::SUCCESS));  // KeRestoreFloatingPointState: each host thread keeps its own FPU/NEON state
    BR(142, x.ret(st::SUCCESS));  // KeSaveFloatingPointState
    BR(143, x.ret(static_cast<uint32_t>(k.KeSetBasePriorityThread(x.a(0), static_cast<int32_t>(x.a(1))))));
    BR(144, x.ret(k.KeSetDisableBoostThread(x.a(0), x.a(1))));
    BR(145, x.ret(static_cast<uint32_t>(k.KeSetEvent(x.a(0), static_cast<int32_t>(x.a(1)), x.a(2)))));
    BR(148, x.ret(static_cast<uint32_t>(k.KeSetPriorityThread(x.a(0), static_cast<int32_t>(x.a(1))))));
    BR(149, x.ret(k.KeSetTimer(x.a(0), static_cast<int64_t>(x.a64(1)), x.a(3))));
    BR(150, x.ret(k.KeSetTimerEx(x.a(0), static_cast<int64_t>(x.a64(1)), static_cast<int32_t>(x.a(3)), x.a(4))));
    BR(151, k.KeStallExecutionProcessor(x.a(0)));
    BR(153, x.ret(k.KeSynchronizeExecution(x.a(0), x.a(1), x.a(2))));
    BR(158, x.ret(k.KeWaitForMultipleObjects(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7))));
    BR(159, x.ret(k.KeWaitForSingleObject(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(160, x.ret(k.KfRaiseIrql(static_cast<uint8_t>(x.a(0)))));
    BR(161, k.KfLowerIrql(static_cast<uint8_t>(x.a(0))));
    // ---- Mm ----
    BR(165, x.ret(k.MmAllocateContiguousMemory(x.a(0))));
    BR(166, x.ret(k.MmAllocateContiguousMemoryEx(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(167, x.ret(k.MmAllocateSystemMemory(x.a(0), x.a(1))));
    BR(168, x.ret(k.MmClaimGpuInstanceMemory(x.a(0), x.a(1))));
    BR(169, x.ret(k.MmCreateKernelStack(x.a(0), x.a(1))));
    BR(170, k.MmDeleteKernelStack(x.a(0), x.a(1)));
    BR(171, k.MmFreeContiguousMemory(x.a(0)));
    BR(172, x.ret(k.MmFreeSystemMemory(x.a(0), x.a(1))));
    BR(173, x.ret(k.MmGetPhysicalAddress(x.a(0))));
    BR(174, x.ret(k.MmIsAddressValid(x.a(0))));
    BR(175, k.MmLockUnlockBufferPages(x.a(0), x.a(1), x.a(2)));
    BR(176, k.MmLockUnlockPhysicalPage(x.a(0), x.a(1)));
    BR(177, x.ret(k.MmMapIoSpace(x.a(0), x.a(1), x.a(2))));
    BR(178, k.MmPersistContiguousMemory(x.a(0), x.a(1), x.a(2)));
    BR(179, x.ret(k.MmQueryAddressProtect(x.a(0))));
    BR(180, x.ret(k.MmQueryAllocationSize(x.a(0))));
    BR(181, x.ret(k.MmQueryStatistics(x.a(0))));
    BR(182, k.MmSetAddressProtect(x.a(0), x.a(1), x.a(2)));
    BR(183, k.MmUnmapIoSpace(x.a(0), x.a(1)));
    // ---- Nt ----
    BR(184, x.ret(k.NtAllocateVirtualMemory(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(186, x.ret(k.NtClearEvent(x.a(0))));
    BR(187, x.ret(k.NtClose(x.a(0))));
    BR(189, x.ret(k.NtCreateEvent(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(190, x.ret(k.NtCreateFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8))));
    BR(192, x.ret(k.NtCreateMutant(x.a(0), x.a(1), x.a(2))));
    BR(193, x.ret(k.NtCreateSemaphore(x.a(0), x.a(1), static_cast<int32_t>(x.a(2)), static_cast<int32_t>(x.a(3)))));
    BR(195, x.ret(k.NtDeleteFile(x.a(0))));
    BR(196, x.ret(k.NtDeviceIoControlFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8),
                                          x.a(9))));
    BR(197, x.ret(k.NtDuplicateObject(x.a(0), x.a(1), x.a(2))));
    BR(198, x.ret(k.NtFlushBuffersFile(x.a(0), x.a(1))));
    BR(200, x.ret(k.NtFsControlFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8), x.a(9))));
    BR(199, x.ret(k.NtFreeVirtualMemory(x.a(0), x.a(1), x.a(2))));
    BR(202, x.ret(k.NtOpenFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5))));
    BR(203, x.ret(k.NtOpenSymbolicLinkObject(x.a(0), x.a(1))));
    BR(204, x.ret(k.NtProtectVirtualMemory(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(205, x.ret(k.NtPulseEvent(x.a(0), x.a(1))));
    BR(207, x.ret(k.NtQueryDirectoryFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8), x.a(9))));
    BR(209, x.ret(k.NtQueryEvent(x.a(0), x.a(1))));
    BR(210, x.ret(k.NtQueryFullAttributesFile(x.a(0), x.a(1))));
    BR(211, x.ret(k.NtQueryInformationFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(213, x.ret(k.NtQueryMutant(x.a(0), x.a(1))));
    BR(214, x.ret(k.NtQuerySemaphore(x.a(0), x.a(1))));
    BR(215, x.ret(k.NtQuerySymbolicLinkObject(x.a(0), x.a(1), x.a(2))));
    BR(217, x.ret(k.NtQueryVirtualMemory(x.a(0), x.a(1))));
    BR(218, x.ret(k.NtQueryVolumeInformationFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(219, x.ret(k.NtReadFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7))));
    BR(221, x.ret(k.NtReleaseMutant(x.a(0), x.a(1))));
    BR(222, x.ret(k.NtReleaseSemaphore(x.a(0), static_cast<int32_t>(x.a(1)), x.a(2))));
    BR(224, x.ret(k.NtResumeThread(x.a(0), x.a(1))));
    BR(225, x.ret(k.NtSetEvent(x.a(0), x.a(1))));
    BR(226, x.ret(k.NtSetInformationFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(228, x.ret(k.NtSetSystemTime(x.a(0), x.a(1))));
    BR(231, x.ret(k.NtSuspendThread(x.a(0), x.a(1))));
    BR(233, x.ret(k.NtWaitForSingleObject(x.a(0), x.a(1), x.a(2))));
    BR(234, x.ret(k.NtWaitForSingleObjectEx(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(235, x.ret(k.NtWaitForMultipleObjectsEx(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5))));
    BR(236, x.ret(k.NtWriteFile(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7))));
    BR(238, x.ret(k.NtYieldExecution()));
    // ---- Ob ----
    BR(243, x.ret(k.ObOpenObjectByName(x.a(0), x.a(1), x.a(2), x.a(3))));
    BR(244, x.ret(k.ObOpenObjectByPointer(x.a(0), x.a(1), x.a(2))));
    BR(246, x.ret(k.ObReferenceObjectByHandle(x.a(0), x.a(1), x.a(2))));
    BR(247, x.ret(k.ObReferenceObjectByName(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(248, x.ret(k.ObReferenceObjectByPointer(x.a(0), x.a(1))));
    BR(250, k.ObfDereferenceObject(x.a(0)));
    BR(251, k.ObfReferenceObject(x.a(0)));
    // ---- Phy / Ps ----
    BR(252, x.ret(k.PhyGetLinkState(x.a(0))));
    BR(253, x.ret(k.PhyInitialize(x.a(0), x.a(1))));
    BR(254, x.ret(k.PsCreateSystemThread(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(255, x.ret(k.PsCreateSystemThreadEx(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6), x.a(7), x.a(8), x.a(9))));
    BR(256, x.ret(k.PsQueryStatistics(x.a(0))));
    BR(258, k.PsTerminateSystemThread(x.a(0)));
    // ---- Rtl ----
    BR(260, x.ret(k.RtlAnsiStringToUnicodeString(x.a(0), x.a(1), x.a(2))));
    BR(261, x.ret(k.RtlAppendStringToString(x.a(0), x.a(1))));
    BR(262, x.ret(k.RtlAppendUnicodeStringToString(x.a(0), x.a(1))));
    BR(263, x.ret(k.RtlAppendUnicodeToString(x.a(0), x.a(1))));
    BR(264, k.RtlAssert(x.a(0), x.a(1), x.a(2), x.a(3)));
    BR(267, x.ret(k.RtlCharToInteger(x.a(0), x.a(1), x.a(2))));
    BR(268, x.ret(k.RtlCompareMemory(x.a(0), x.a(1), x.a(2))));
    BR(269, x.ret(k.RtlCompareMemoryUlong(x.a(0), x.a(1), x.a(2))));
    BR(270, x.ret(static_cast<uint32_t>(k.RtlCompareString(x.a(0), x.a(1), x.a(2)))));
    BR(271, x.ret(static_cast<uint32_t>(k.RtlCompareUnicodeString(x.a(0), x.a(1), x.a(2)))));
    BR(272, k.RtlCopyString(x.a(0), x.a(1)));
    BR(273, k.RtlCopyUnicodeString(x.a(0), x.a(1)));
    BR(274, x.ret(k.RtlCreateUnicodeString(x.a(0), x.a(1))));
    BR(275, x.ret(k.RtlDowncaseUnicodeChar(static_cast<uint16_t>(x.a(0)))));
    BR(276, x.ret(k.RtlDowncaseUnicodeString(x.a(0), x.a(1), x.a(2))));
    BR(277, k.RtlEnterCriticalSection(x.a(0)));
    BR(278, k.RtlEnterCriticalSectionAndRegion(x.a(0)));
    BR(279, x.ret(k.RtlEqualString(x.a(0), x.a(1), x.a(2))));
    BR(280, x.ret(k.RtlEqualUnicodeString(x.a(0), x.a(1), x.a(2))));
    BR(281, x.ret64(k.RtlExtendedIntegerMultiply(static_cast<int64_t>(x.a64(0)), static_cast<int32_t>(x.a(2)))));
    BR(282, x.ret64(k.RtlExtendedLargeIntegerDivide(x.a64(0), x.a(2), x.a(3))));
    BR(283, x.ret64(k.RtlExtendedMagicDivide(static_cast<int64_t>(x.a64(0)), x.a64(2), static_cast<uint8_t>(x.a(4)))));
    BR(284, k.RtlFillMemory(x.a(0), x.a(1), static_cast<uint8_t>(x.a(2))));
    BR(285, k.RtlFillMemoryUlong(x.a(0), x.a(1), x.a(2)));
    BR(286, k.RtlFreeAnsiString(x.a(0)));
    BR(287, k.RtlFreeUnicodeString(x.a(0)));
    BR(288, { if (x.a(0)) k.mem.wr32(x.a(0), 0); if (x.a(1)) k.mem.wr32(x.a(1), 0); });  // RtlGetCallersAddress
    BR(289, k.RtlInitAnsiString(x.a(0), x.a(1)));
    BR(290, k.RtlInitUnicodeString(x.a(0), x.a(1)));
    BR(291, k.RtlInitializeCriticalSection(x.a(0)));
    BR(292, x.ret(k.RtlIntegerToChar(x.a(0), x.a(1), static_cast<int32_t>(x.a(2)), x.a(3))));
    BR(293, x.ret(k.RtlIntegerToUnicodeString(x.a(0), x.a(1), x.a(2))));
    BR(294, k.RtlLeaveCriticalSection(x.a(0)));
    BR(295, k.RtlLeaveCriticalSectionAndRegion(x.a(0)));
    BR(296, x.ret(k.RtlLowerChar(static_cast<uint8_t>(x.a(0)))));
    BR(297, k.RtlMapGenericMask(x.a(0), x.a(1)));
    BR(298, k.RtlMoveMemory(x.a(0), x.a(1), x.a(2)));
    BR(299, x.ret(k.RtlMultiByteToUnicodeN(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(300, x.ret(k.RtlMultiByteToUnicodeSize(x.a(0), x.a(1), x.a(2))));
    BR(301, x.ret(k.RtlNtStatusToDosError(x.a(0))));
    BR(304, x.ret(k.RtlTimeFieldsToTime(x.a(0), x.a(1))));
    BR(305, k.RtlTimeToTimeFields(x.a(0), x.a(1)));
    BR(306, x.ret(k.RtlTryEnterCriticalSection(x.a(0))));
    BR(307, x.ret(k.RtlUlongByteSwap(x.a(0))));
    BR(308, x.ret(k.RtlUnicodeStringToAnsiString(x.a(0), x.a(1), x.a(2))));
    BR(309, x.ret(k.RtlUnicodeStringToInteger(x.a(0), x.a(1), x.a(2))));
    BR(310, x.ret(k.RtlUnicodeToMultiByteN(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(311, x.ret(k.RtlUnicodeToMultiByteSize(x.a(0), x.a(1), x.a(2))));
    BR(313, x.ret(k.RtlUpcaseUnicodeChar(static_cast<uint16_t>(x.a(0)))));
    BR(314, x.ret(k.RtlUpcaseUnicodeString(x.a(0), x.a(1), x.a(2))));
    BR(315, x.ret(k.RtlUpcaseUnicodeToMultiByteN(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4))));
    BR(316, x.ret(k.RtlUpperChar(static_cast<uint8_t>(x.a(0)))));
    BR(317, k.RtlUpperString(x.a(0), x.a(1)));
    BR(318, x.ret(k.RtlUshortByteSwap(static_cast<uint16_t>(x.a(0)))));
    BR(319, x.ret(0));  // RtlWalkFrameChain: no frames (no guest unwinder)
    BR(320, k.RtlZeroMemory(x.a(0), x.a(1)));
    // ---- Xe / Xc ----
    BR(327, x.ret(k.XeLoadSection(x.a(0))));
    BR(328, x.ret(k.XeUnloadSection(x.a(0))));
    BR(335, k.XcSHAInit(x.a(0)));
    BR(336, k.XcSHAUpdate(x.a(0), x.a(1), x.a(2)));
    BR(337, k.XcSHAFinal(x.a(0), x.a(1)));
    BR(338, k.XcRC4Key(x.a(0), x.a(1), x.a(2)));
    BR(339, k.XcRC4Crypt(x.a(0), x.a(1), x.a(2)));
    BR(340, k.XcHMAC(x.a(0), x.a(1), x.a(2), x.a(3), x.a(4), x.a(5), x.a(6)));
    BR(352, k.RtlRip(x.a(0), x.a(1), x.a(2)));
    BR(358, x.ret(k.HalIsResetOrShutdownPending()));
    BR(360, k.HalInitiateShutdown());
    // printf family (cdecl): [esp+4] = first fixed argument
    BR(361, x.ret(static_cast<uint32_t>(k.RtlSnprintfFrom(x.slot(0), x.slot(1), x.slot(2), x.r.esp + 16))));
    BR(362, x.ret(static_cast<uint32_t>(k.RtlSprintfFrom(x.slot(0), x.slot(1), x.r.esp + 12))));
    BR(363, x.ret(static_cast<uint32_t>(k.RtlSnprintfFrom(x.slot(0), x.slot(1), x.slot(2), x.slot(3)))));  // va_list
    BR(364, x.ret(static_cast<uint32_t>(k.RtlSprintfFrom(x.slot(0), x.slot(1), x.slot(2)))));
    BR(365, k.HalEnableSecureTrayEject());
    BR(366, k.HalWriteSMCScratchRegister(x.a(0)));
    return t;
}
#undef BR

const std::array<Bridge, kLastOrdinal + 1>& table() {
    static const auto t = make_table();
    return t;
}

}  // namespace

bool Kernel::has_bridge(uint32_t ordinal) const { return ordinal <= kLastOrdinal && table()[ordinal] != nullptr; }

void Kernel::call(uint32_t ordinal, CpuRegs& r) {
    const ExportInfo* e = find_export(ordinal);
    const uint32_t ret_addr = mem.rd32(r.esp);
    if (!e) {
        diag.fatal("call to unknown xboxkrnl ordinal " + std::to_string(ordinal) + " from " + hex32(ret_addr));
        r.eax = st::NOT_IMPLEMENTED;
        r.esp += 4;
        return;
    }
    const uint32_t pop = 4 + (e->cc == ExpCc::CDECL ? 0 : e->argbytes);
    if (e->kind == ExpKind::DATA) {
        diag.fatal(std::string("xboxkrnl!") + e->name + " (ordinal " + std::to_string(ordinal) +
                   ") is a data export but was called as a function from " + hex32(ret_addr));
        r.eax = st::NOT_IMPLEMENTED;
        r.esp += 4;
        return;
    }
    Bridge b = has_bridge(ordinal) ? table()[ordinal] : nullptr;
    if (!b) {
        diag.fatal(std::string("xboxkrnl!") + e->name + " (ordinal " + std::to_string(ordinal) + ", " +
                   to_string(e->cat) + ", " + to_string(e->tier) + ") is not implemented; called from " + hex32(ret_addr));
        r.eax = st::NOT_IMPLEMENTED;
        r.esp += pop;
        return;
    }
    if (e->status == ExpStatus::STUB) {
        // Logged once per export, then only counted: a STUB in a frame loop must cost what an implemented export
        // costs, with no formatting or allocation (ADR 0021 F1). DbgBreakPoint* are warnings, the rest debug.
        ++stub_calls_[ordinal];
        if (!stub_logged_[ordinal]) {
            const Sev sev = (ordinal == 5 || ordinal == 6) ? Sev::Warn : Sev::Debug;
            if (diag.wants(sev)) {
                stub_logged_.set(ordinal);
                diag.report(sev, std::string("stub: xboxkrnl!") + e->name +
                                     (sev == Sev::Warn ? ": guest breakpoint ignored" : "") +
                                     " (logged once; further calls are counted)");
            }
        }
    }
    tick();
    Args a{*this, r, e->cc};
    b(a);
    r.esp += pop;
}

}  // namespace ngb::kshim
