# Kernel shim: the `xboxkrnl.exe` exports recompiled code links against

Status: design + host-tested implementation (ADR [0015](../adr/0015-kernel-shim.md), Proposed). Owner: `recomp-engineer`.
Code: [`src/kshim/`](../../src/kshim/), tests: [`tests/kshim/`](../../tests/kshim/), offline binder:
`tools/ngb bind-imports` ([`tools/ngbtool/bind_imports.py`](../../tools/ngbtool/bind_imports.py)).

Labels: **(V)** verified in two sources, **(1)** one source, **(U)** unverified, **(E)** our estimate or choice.
Nothing here was measured on a Switch; nothing uses game data.

## 1. What the shim is

An Xbox title calls the kernel only through its **kernel thunk table**: a zero-terminated array of
`0x80000000 | ordinal` words at an address the XBE header gives (XOR-obfuscated; `tools/ngbtool/xbe.py` decodes it).
The retail kernel exports ordinals **1..366** (V: nxdk `lib/xboxkrnl/xboxkrnl.exe.def` at
[XboxDev/nxdk@848bc0e9b4cf](https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.exe.def), and
[xboxdevwiki Kernel](https://xboxdevwiki.net/Kernel)). 367-369 are unnamed, 370-373 exist only on profiling kernels
and 374-378 (`MmDbg*`) only on devkits (xboxdevwiki); the shim does not list them, and the binder reports them as
unknown. Recompiled code is lifted x86 with the guest stack in guest memory, so a kernel call arrives with a 32-bit
guest stack pointer, `ecx`/`edx` for fastcall exports, and expects `eax` (and `edx` for 64-bit results) back.

The shim is portable C++17 with no platform includes. It owns:

| Piece | File | What it does |
|---|---|---|
| Export table | `exports.def`, `exports.cpp` | 366 rows of data (X-macro): ordinal, name, kind, calling convention, argument bytes, category, tier, status (section 2) |
| Guest memory | `guest_mem.*` | bounds-checked, little-endian access to the guest window and its `0x80000000` alias (section 4) |
| Memory manager | `mm.*` | 4 KB page allocator, 64 KB reservations, contiguous memory, protections, MMIO registrations, leak/overflow detection |
| Pool | `pool.*` | `ExAllocatePool*` blocks with headers and canaries in guest memory |
| Object manager | `ob.*` | objects with guest bodies, reference counts, handle table, names, symbolic links |
| VFS | `vfs.*` | abstract host filesystem (`IVfs`) + `MemVfs` for tests |
| Compressed game files | `zpack_vfs.*` | `ZpackVfs`, an `IVfs` decorator serving zpack containers as their original bytes (ADR 0020; needs libzstd) |
| Kernel | `kernel.*`, `file_io.cpp`, `ke.cpp`, `rtl.cpp`, `hal.cpp`, `xcrypt.cpp` | one typed C++ method per export, named after it |
| Thunk ABI | `dispatch.cpp` | `Kernel::call(ordinal, regs)`: reads arguments from the guest stack, runs the export, pops the stack |
| Binding | `binding.*` | thunk table -> binding table -> patched slots; call tokens for the recompiler's indirect-call resolver |
| Scheduler contract | `sched_iface.h`, `sched_stub.*` | the only interface to `src/sched/` (owned by the scheduler task); a deterministic stub for tests |
| Diagnostics | `diag.*` | one sink for traces, guest faults, leaks and fatal errors (section 3) |

## 2. Export table

`src/kshim/exports.def` is authored for this project as data. Names and ordinals: nxdk `xboxkrnl.exe.def` (CC0-1.0)
and xboxdevwiki. Calling convention and argument bytes: every prototype in nxdk `lib/xboxkrnl/xboxkrnl.h`
([848bc0e9b4cf](https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.h), CC0-1.0) was parsed and
compared with our rows; **all 363 function prototypes agree** (the three `noreturn` ones checked by hand). xboxrecomp's
own size table ([kernel_bridge.c](https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/src/kernel/kernel_bridge.c)
`stdcall_args_for_ordinal`, 123 entries) differs on about 30, mostly NT signatures instead of Xbox ones (for example
`NtQueryEvent` 2 vs 4 arguments, `HalClearSoftwareInterrupt` fastcall vs stdcall); we follow nxdk (1).

Columns: **tier** is our judgement of what a typical XDK/D3D8 title reaches at run time (E):
- **CORE** (92): imported and reached by a typical title: memory, file I/O, synchronisation, threads, time, the
  string helpers XAPI uses, the data exports XAPI reads at start-up.
- **COMMON** (125): imported by many titles and reached on some paths (boot, saves, errors, networking start-up).
- **RARE** (149): driver, IRP, interrupt, port I/O, public-key crypto, debug-kernel internals. A title reaching one
  is a finding to investigate, not an expected path.

xboxrecomp's documentation says a typical title imports about 147 exports
([kernel-exports.md](https://github.com/sp00nznet/xboxrecomp/blob/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2/docs/formats/kernel-exports.md),
(1), no independent count). With our HLE renderer (ngbrecomp's D3D8 replacement, [RENDERER.md](RENDERER.md)), the
title's own Direct3D code does not run, so the exports only D3D's internals use (`MmClaimGpuInstanceMemory`,
`MmMapIoSpace` for NV2A, `Av*`, `KeConnectInterrupt`) are imported but should be cold; they are COMMON/RARE here.

**Status** (counts are checked by `tests/kshim/test_exports.cpp`):

| Status | Count | Meaning |
|---|---:|---|
| IMPL | 182 | implemented here and unit-tested by name |
| FWD | 22 | argument handling and objects here; the behaviour (threads, waits, timers, DPCs) goes through `sched_iface.h` |
| STUB | 28 | documented fixed result (no-op or constant), unit-tested, logged once per export then counted (section 3) |
| DATA | 34 | variable in the kernel data area (section 5) |
| TRACE | 100 | not implemented: a call fails loudly with name and ordinal (section 3). Only one is CORE: `RtlUnwind` |

`tests/kshim/check_coverage.py` fails the build if any IMPL/FWD/STUB/DATA export is not named in a test.

Notes in the table say what the shim does when it is not obvious from the name.

| Ord | Export | Cat | Kind / cc / arg bytes | Tier | Status | Notes |
|---:|---|---|---|---|---|---|
| 1 | `AvGetSavedDataAddress` | AV | std 0 | COMMON | STUB | returns the value last set by AvSetSavedDataAddress (0 at boot) |
| 2 | `AvSendTVEncoderOption` | AV | std 16 | COMMON | STUB | accepted, *Result = 0; the renderer owns the display |
| 3 | `AvSetDisplayMode` | AV | std 24 | COMMON | STUB | accepted and traced; returns STATUS_SUCCESS |
| 4 | `AvSetSavedDataAddress` | AV | std 4 | COMMON | STUB |  |
| 5 | `DbgBreakPoint` | DBG | std 0 | RARE | STUB |  |
| 6 | `DbgBreakPointWithStatus` | DBG | std 4 | RARE | STUB |  |
| 7 | `DbgLoadImageSymbols` | DBG | std 12 | RARE | STUB |  |
| 8 | `DbgPrint` | DBG | cdecl 0 | COMMON | IMPL | cdecl; formatted from the guest stack, logged at info level |
| 9 | `HalReadSMCTrayState` | HAL | std 8 | CORE | IMPL | tray state from config (0x60 media detected), change count |
| 10 | `DbgPrompt` | DBG | std 12 | RARE | STUB |  |
| 11 | `DbgUnLoadImageSymbols` | DBG | std 12 | RARE | STUB |  |
| 12 | `ExAcquireReadWriteLockExclusive` | EX | std 4 | RARE | TRACE |  |
| 13 | `ExAcquireReadWriteLockShared` | EX | std 4 | RARE | TRACE |  |
| 14 | `ExAllocatePool` | EX | std 4 | CORE | IMPL | pool block, tag "None"; 0 + warning when exhausted |
| 15 | `ExAllocatePoolWithTag` | EX | std 8 | CORE | IMPL | 16-byte header + 8-byte canary in guest memory |
| 16 | `ExEventObjectType` | EX | data | CORE | DATA |  |
| 17 | `ExFreePool` | EX | std 4 | CORE | IMPL | overrun / double free reported with the tag |
| 18 | `ExInitializeReadWriteLock` | EX | std 4 | RARE | TRACE |  |
| 19 | `ExInterlockedAddLargeInteger` | EX | std 16 | RARE | IMPL | returns the old value |
| 20 | `ExInterlockedAddLargeStatistic` | EX | fast 0 | RARE | IMPL |  |
| 21 | `ExInterlockedCompareExchange64` | EX | fast 4 | RARE | IMPL | fastcall; comparand pointer on the stack |
| 22 | `ExMutantObjectType` | EX | data | RARE | DATA |  |
| 23 | `ExQueryPoolBlockSize` | EX | std 4 | COMMON | IMPL | requested size, 0 if not a live block |
| 24 | `ExQueryNonVolatileSetting` | EX | std 20 | CORE | IMPL | EEPROM values from KernelConfig (language, video, AV/game region...); unknown index: warning + STATUS_INVALID_PARAMETER |
| 25 | `ExReadWriteRefurbInfo` | EX | std 12 | RARE | TRACE |  |
| 26 | `ExRaiseException` | EX | std 4 | RARE | TRACE | SEH: recompiler-owned |
| 27 | `ExRaiseStatus` | EX | std 4 | RARE | TRACE | SEH: recompiler-owned |
| 28 | `ExReleaseReadWriteLock` | EX | std 4 | RARE | TRACE |  |
| 29 | `ExSaveNonVolatileSetting` | EX | std 16 | COMMON | IMPL | user settings only, kept for the session |
| 30 | `ExSemaphoreObjectType` | EX | data | RARE | DATA |  |
| 31 | `ExTimerObjectType` | EX | data | RARE | DATA |  |
| 32 | `ExfInterlockedInsertHeadList` | EX | fast 0 | COMMON | IMPL | returns the old first entry or NULL |
| 33 | `ExfInterlockedInsertTailList` | EX | fast 0 | COMMON | IMPL | returns the old last entry or NULL |
| 34 | `ExfInterlockedRemoveHeadList` | EX | fast 0 | COMMON | IMPL | NULL when empty |
| 35 | `FscGetCacheSize` | FSC | std 0 | COMMON | STUB | value last set (no file-system cache) |
| 36 | `FscInvalidateIdleBlocks` | FSC | std 0 | RARE | STUB |  |
| 37 | `FscSetCacheSize` | FSC | std 4 | COMMON | STUB | stored only |
| 38 | `HalClearSoftwareInterrupt` | HAL | fast 0 | RARE | STUB |  |
| 39 | `HalDisableSystemInterrupt` | HAL | std 4 | RARE | IMPL | masks the bus level (section 9a) |
| 40 | `HalDiskCachePartitionCount` | HAL | data | COMMON | DATA | 3 |
| 41 | `HalDiskModelNumber` | HAL | data | RARE | DATA | ANSI_STRING "NGB-SWITCH VIRTUAL DISK" |
| 42 | `HalDiskSerialNumber` | HAL | data | RARE | DATA | ANSI_STRING "0000000000" |
| 43 | `HalEnableSystemInterrupt` | HAL | std 8 | RARE | IMPL | unmasks the bus level (section 9a) |
| 44 | `HalGetInterruptVector` | HAL | std 8 | RARE | IMPL | vector = level + 0x30, IRQL = 27 - level (section 9a) |
| 45 | `HalReadSMBusValue` | HAL | std 16 | COMMON | IMPL | small SMC register table (tray, temperatures) + recorded writes; other devices: warning + STATUS_UNSUCCESSFUL |
| 46 | `HalReadWritePCISpace` | HAL | std 24 | RARE | STUB | reads return 0xFF (empty slot), writes ignored; both warn |
| 47 | `HalRegisterShutdownNotification` | HAL | std 8 | COMMON | IMPL | list kept for the backend |
| 48 | `HalRequestSoftwareInterrupt` | HAL | fast 0 | RARE | STUB |  |
| 49 | `HalReturnToFirmware` | HAL | std 4 | CORE | IMPL | backend hook (exit / relaunch); fatal if none |
| 50 | `HalWriteSMBusValue` | HAL | std 16 | COMMON | IMPL | recorded, no hardware |
| 51 | `InterlockedCompareExchange` | RTL | fast 4 | CORE | IMPL |  |
| 52 | `InterlockedDecrement` | RTL | fast 0 | CORE | IMPL |  |
| 53 | `InterlockedIncrement` | RTL | fast 0 | CORE | IMPL |  |
| 54 | `InterlockedExchange` | RTL | fast 0 | CORE | IMPL |  |
| 55 | `InterlockedExchangeAdd` | RTL | fast 0 | CORE | IMPL |  |
| 56 | `InterlockedFlushSList` | RTL | fast 0 | COMMON | IMPL |  |
| 57 | `InterlockedPopEntrySList` | RTL | fast 0 | COMMON | IMPL |  |
| 58 | `InterlockedPushEntrySList` | RTL | fast 0 | COMMON | IMPL |  |
| 59 | `IoAllocateIrp` | IO | std 4 | RARE | TRACE |  |
| 60 | `IoBuildAsynchronousFsdRequest` | IO | std 24 | RARE | TRACE |  |
| 61 | `IoBuildDeviceIoControlRequest` | IO | std 36 | RARE | TRACE |  |
| 62 | `IoBuildSynchronousFsdRequest` | IO | std 28 | RARE | TRACE |  |
| 63 | `IoCheckShareAccess` | IO | std 20 | RARE | TRACE |  |
| 64 | `IoCompletionObjectType` | IO | data | RARE | DATA |  |
| 65 | `IoCreateDevice` | IO | std 24 | RARE | TRACE |  |
| 66 | `IoCreateFile` | IO | std 40 | COMMON | IMPL | same path as NtCreateFile |
| 67 | `IoCreateSymbolicLink` | IO | std 8 | CORE | IMPL | permanent link in the object namespace |
| 68 | `IoDeleteDevice` | IO | std 4 | RARE | TRACE |  |
| 69 | `IoDeleteSymbolicLink` | IO | std 4 | CORE | IMPL | makes the link temporary and drops it |
| 70 | `IoDeviceObjectType` | IO | data | RARE | DATA |  |
| 71 | `IoFileObjectType` | IO | data | COMMON | DATA |  |
| 72 | `IoFreeIrp` | IO | std 4 | RARE | TRACE |  |
| 73 | `IoInitializeIrp` | IO | std 12 | RARE | TRACE |  |
| 74 | `IoInvalidDeviceRequest` | IO | std 8 | RARE | TRACE |  |
| 75 | `IoQueryFileInformation` | IO | std 20 | RARE | TRACE |  |
| 76 | `IoQueryVolumeInformation` | IO | std 20 | RARE | TRACE |  |
| 77 | `IoQueueThreadIrp` | IO | std 4 | RARE | TRACE |  |
| 78 | `IoRemoveShareAccess` | IO | std 8 | RARE | TRACE |  |
| 79 | `IoSetIoCompletion` | IO | std 20 | RARE | TRACE |  |
| 80 | `IoSetShareAccess` | IO | std 16 | RARE | TRACE |  |
| 81 | `IoStartNextPacket` | IO | std 4 | RARE | TRACE |  |
| 82 | `IoStartNextPacketByKey` | IO | std 8 | RARE | TRACE |  |
| 83 | `IoStartPacket` | IO | std 12 | RARE | TRACE |  |
| 84 | `IoSynchronousDeviceIoControlRequest` | IO | std 32 | COMMON | TRACE | first-boot triage candidate (XAPI device probes) |
| 85 | `IoSynchronousFsdRequest` | IO | std 20 | RARE | TRACE |  |
| 86 | `IofCallDriver` | IO | fast 0 | RARE | TRACE |  |
| 87 | `IofCompleteRequest` | IO | fast 0 | RARE | TRACE |  |
| 88 | `KdDebuggerEnabled` | DBG | data | COMMON | DATA | FALSE |
| 89 | `KdDebuggerNotPresent` | DBG | data | COMMON | DATA | TRUE |
| 90 | `IoDismountVolume` | IO | std 4 | RARE | TRACE |  |
| 91 | `IoDismountVolumeByName` | IO | std 4 | COMMON | TRACE | XAPI may call it when formatting the utility drive (triage candidate) |
| 92 | `KeAlertResumeThread` | KE | std 4 | RARE | TRACE |  |
| 93 | `KeAlertThread` | KE | std 8 | RARE | TRACE |  |
| 94 | `KeBoostPriorityThread` | KE | std 8 | RARE | TRACE |  |
| 95 | `KeBugCheck` | KE | std 4 | COMMON | IMPL | fatal with the code; KiBugCheckData filled |
| 96 | `KeBugCheckEx` | KE | std 20 | COMMON | IMPL | fatal with code + 4 parameters |
| 97 | `KeCancelTimer` | KE | std 4 | CORE | FWD | sched_iface cancel_timer |
| 98 | `KeConnectInterrupt` | KE | std 4 | RARE | IMPL | one KINTERRUPT per bus level (section 9a) |
| 99 | `KeDelayExecutionThread` | KE | std 12 | CORE | FWD | sched_iface delay (NT relative/absolute 100 ns) |
| 100 | `KeDisconnectInterrupt` | KE | std 4 | RARE | IMPL | section 9a |
| 101 | `KeEnterCriticalRegion` | KE | std 0 | COMMON | STUB |  |
| 102 | `MmGlobalData` | MM | data | RARE | DATA |  |
| 103 | `KeGetCurrentIrql` | KE | std 0 | COMMON | IMPL | tracked IRQL |
| 104 | `KeGetCurrentThread` | KE | std 0 | CORE | FWD | sched_iface current_thread_object |
| 105 | `KeInitializeApc` | KE | std 28 | RARE | TRACE |  |
| 106 | `KeInitializeDeviceQueue` | KE | std 4 | RARE | TRACE |  |
| 107 | `KeInitializeDpc` | KE | std 12 | CORE | IMPL | KDPC layout written; routine run by the scheduler |
| 108 | `KeInitializeEvent` | KE | std 12 | CORE | IMPL | DISPATCHER_HEADER in guest memory |
| 109 | `KeInitializeInterrupt` | KE | std 28 | RARE | IMPL | stores the bus level, not the vector (section 9a) |
| 110 | `KeInitializeMutant` | KE | std 8 | RARE | IMPL | owner tracked by thread id |
| 111 | `KeInitializeQueue` | KE | std 8 | RARE | TRACE |  |
| 112 | `KeInitializeSemaphore` | KE | std 12 | COMMON | IMPL | count + limit |
| 113 | `KeInitializeTimerEx` | KE | std 8 | CORE | IMPL | KTIMER layout written |
| 114 | `KeInsertByKeyDeviceQueue` | KE | std 12 | RARE | TRACE |  |
| 115 | `KeInsertDeviceQueue` | KE | std 8 | RARE | TRACE |  |
| 116 | `KeInsertHeadQueue` | KE | std 8 | RARE | TRACE |  |
| 117 | `KeInsertQueue` | KE | std 8 | RARE | TRACE |  |
| 118 | `KeInsertQueueApc` | KE | std 16 | RARE | TRACE |  |
| 119 | `KeInsertQueueDpc` | KE | std 12 | CORE | FWD | sched_iface queue_dpc |
| 120 | `KeInterruptTime` | KE | data | COMMON | DATA | KSYSTEM_TIME from the simulated clock |
| 121 | `KeIsExecutingDpc` | KE | std 0 | RARE | IMPL | true while a guest DPC routine runs |
| 122 | `KeLeaveCriticalRegion` | KE | std 0 | COMMON | STUB |  |
| 123 | `KePulseEvent` | KE | std 12 | RARE | IMPL | set, wake, reset |
| 124 | `KeQueryBasePriorityThread` | KE | std 4 | COMMON | FWD | sched_iface priority |
| 125 | `KeQueryInterruptTime` | KE | std 0 | COMMON | IMPL | simulated clock, 100 ns |
| 126 | `KeQueryPerformanceCounter` | KE | std 0 | CORE | IMPL | simulated clock scaled to KeQueryPerformanceFrequency |
| 127 | `KeQueryPerformanceFrequency` | KE | std 0 | CORE | IMPL | 3,375,000 Hz (Cxbx-Reloaded value; unverified on hardware) |
| 128 | `KeQuerySystemTime` | KE | std 4 | CORE | IMPL | boot time + simulated clock (+ NtSetSystemTime offset) |
| 129 | `KeRaiseIrqlToDpcLevel` | KE | std 0 | CORE | IMPL | IRQL 2 |
| 130 | `KeRaiseIrqlToSynchLevel` | KE | std 0 | RARE | IMPL | IRQL 28 |
| 131 | `KeReleaseMutant` | KE | std 16 | RARE | IMPL | not owner: loud error |
| 132 | `KeReleaseSemaphore` | KE | std 16 | COMMON | IMPL | over the limit: loud error, unchanged |
| 133 | `KeRemoveByKeyDeviceQueue` | KE | std 8 | RARE | TRACE |  |
| 134 | `KeRemoveDeviceQueue` | KE | std 4 | RARE | TRACE |  |
| 135 | `KeRemoveEntryDeviceQueue` | KE | std 8 | RARE | TRACE |  |
| 136 | `KeRemoveQueue` | KE | std 12 | RARE | TRACE |  |
| 137 | `KeRemoveQueueDpc` | KE | std 4 | COMMON | FWD | sched_iface remove_dpc |
| 138 | `KeResetEvent` | KE | std 4 | COMMON | IMPL | returns the previous state |
| 139 | `KeRestoreFloatingPointState` | KE | std 4 | COMMON | STUB | no-op: host threads keep their own FPU/NEON state |
| 140 | `KeResumeThread` | KE | std 4 | RARE | TRACE |  |
| 141 | `KeRundownQueue` | KE | std 4 | RARE | TRACE |  |
| 142 | `KeSaveFloatingPointState` | KE | std 4 | COMMON | STUB | no-op, STATUS_SUCCESS |
| 143 | `KeSetBasePriorityThread` | KE | std 8 | CORE | FWD | sched_iface set_priority |
| 144 | `KeSetDisableBoostThread` | KE | std 8 | COMMON | STUB |  |
| 145 | `KeSetEvent` | KE | std 12 | CORE | IMPL | signal state 1 + sched_iface signalled |
| 146 | `KeSetEventBoostPriority` | KE | std 8 | RARE | TRACE |  |
| 147 | `KeSetPriorityProcess` | KE | std 8 | RARE | TRACE |  |
| 148 | `KeSetPriorityThread` | KE | std 8 | COMMON | FWD | sched_iface set_priority |
| 149 | `KeSetTimer` | KE | std 16 | CORE | FWD | sched_iface set_timer (LARGE_INTEGER by value) |
| 150 | `KeSetTimerEx` | KE | std 20 | CORE | FWD | sched_iface set_timer with period |
| 151 | `KeStallExecutionProcessor` | KE | std 4 | CORE | FWD | sched_iface stall_us |
| 152 | `KeSuspendThread` | KE | std 4 | RARE | TRACE |  |
| 153 | `KeSynchronizeExecution` | KE | std 12 | RARE | TRACE |  |
| 154 | `KeSystemTime` | KE | data | COMMON | DATA | KSYSTEM_TIME |
| 155 | `KeTestAlertThread` | KE | std 4 | RARE | TRACE |  |
| 156 | `KeTickCount` | KE | data | CORE | DATA | ms since boot from the simulated clock (refreshed on every kernel call and by tick()) |
| 157 | `KeTimeIncrement` | KE | data | COMMON | DATA | 10000 (1 ms) |
| 158 | `KeWaitForMultipleObjects` | KE | std 32 | CORE | FWD | sched_iface wait on guest dispatcher objects |
| 159 | `KeWaitForSingleObject` | KE | std 20 | CORE | FWD | sched_iface wait |
| 160 | `KfRaiseIrql` | KE | fast 0 | CORE | IMPL | fastcall; returns the old IRQL |
| 161 | `KfLowerIrql` | KE | fast 0 | CORE | IMPL | fastcall; raising through it is reported |
| 162 | `KiBugCheckData` | KE | data | RARE | DATA |  |
| 163 | `KiUnlockDispatcherDatabase` | KE | fast 0 | RARE | TRACE |  |
| 164 | `LaunchDataPage` | XBOX | data | CORE | DATA | pointer; NULL on a cold boot, set_launch_data() for warm launches |
| 165 | `MmAllocateContiguousMemory` | MM | std 4 | CORE | IMPL | top-down physical run below RAM size, returned as 0x80000000|phys |
| 166 | `MmAllocateContiguousMemoryEx` | MM | std 20 | CORE | IMPL | range, alignment, protection honoured |
| 167 | `MmAllocateSystemMemory` | MM | std 8 | COMMON | IMPL | page allocation, slack canary |
| 168 | `MmClaimGpuInstanceMemory` | MM | std 8 | COMMON | IMPL | top of RAM minus 64 KB padding (Cxbx-Reloaded semantics, unverified) |
| 169 | `MmCreateKernelStack` | MM | std 8 | COMMON | IMPL | stack + NOACCESS guard page; returns the top |
| 170 | `MmDeleteKernelStack` | MM | std 8 | COMMON | IMPL | by top address |
| 171 | `MmFreeContiguousMemory` | MM | std 4 | CORE | IMPL | double free / overflow reported |
| 172 | `MmFreeSystemMemory` | MM | std 8 | COMMON | IMPL | returns pages freed |
| 173 | `MmGetPhysicalAddress` | MM | std 4 | CORE | IMPL | window offset (identity); 0 if not mapped |
| 174 | `MmIsAddressValid` | MM | std 4 | COMMON | IMPL | committed page |
| 175 | `MmLockUnlockBufferPages` | MM | std 12 | COMMON | STUB | no-op: nothing pages out |
| 176 | `MmLockUnlockPhysicalPage` | MM | std 8 | COMMON | STUB | no-op |
| 177 | `MmMapIoSpace` | MM | std 12 | COMMON | IMPL | only device ranges registered by a backend; identity VA (Cxbx-Reloaded behaviour) |
| 178 | `MmPersistContiguousMemory` | MM | std 12 | CORE | IMPL | flag; persisted blocks are not leaks |
| 179 | `MmQueryAddressProtect` | MM | std 4 | COMMON | IMPL | page protection, 0 if not committed |
| 180 | `MmQueryAllocationSize` | MM | std 4 | COMMON | IMPL | page-rounded size of an allocation base |
| 181 | `MmQueryStatistics` | MM | std 4 | COMMON | IMPL | MM_STATISTICS (Length must be 0x24) |
| 182 | `MmSetAddressProtect` | MM | std 12 | CORE | IMPL | recorded per page (not enforced by hardware on the host) |
| 183 | `MmUnmapIoSpace` | MM | std 8 | COMMON | IMPL | must match a mapping |
| 184 | `NtAllocateVirtualMemory` | NT | std 20 | CORE | IMPL | 64 KB reservations, 4 KB commits, TOP_DOWN, protection checks |
| 185 | `NtCancelTimer` | NT | std 8 | RARE | TRACE |  |
| 186 | `NtClearEvent` | NT | std 4 | COMMON | IMPL |  |
| 187 | `NtClose` | NT | std 4 | CORE | IMPL | invalid / double close: warning + STATUS_INVALID_HANDLE |
| 188 | `NtCreateDirectoryObject` | NT | std 8 | RARE | TRACE |  |
| 189 | `NtCreateEvent` | NT | std 16 | CORE | IMPL | named objects: existing name opens it (STATUS_OBJECT_NAME_EXISTS) |
| 190 | `NtCreateFile` | NT | std 36 | CORE | IMPL | all six dispositions, directory options, DELETE_ON_CLOSE, read-only D: |
| 191 | `NtCreateIoCompletion` | NT | std 16 | RARE | TRACE |  |
| 192 | `NtCreateMutant` | NT | std 12 | COMMON | IMPL |  |
| 193 | `NtCreateSemaphore` | NT | std 16 | CORE | IMPL |  |
| 194 | `NtCreateTimer` | NT | std 12 | RARE | TRACE |  |
| 195 | `NtDeleteFile` | NT | std 4 | CORE | IMPL | writable drives only |
| 196 | `NtDeviceIoControlFile` | NT | std 40 | COMMON | IMPL | disk geometry and partition info on a bare `PartitionN` device |
| 197 | `NtDuplicateObject` | NT | std 12 | CORE | IMPL | DUPLICATE_CLOSE_SOURCE |
| 198 | `NtFlushBuffersFile` | NT | std 8 | CORE | IMPL | IVfs flush |
| 199 | `NtFreeVirtualMemory` | NT | std 12 | CORE | IMPL | DECOMMIT ranges, RELEASE whole reservations |
| 200 | `NtFsControlFile` | NT | std 40 | COMMON | IMPL | dismount of a bare `PartitionN` device (no-op) |
| 201 | `NtOpenDirectoryObject` | NT | std 8 | RARE | TRACE |  |
| 202 | `NtOpenFile` | NT | std 24 | CORE | IMPL | FILE_OPEN |
| 203 | `NtOpenSymbolicLinkObject` | NT | std 8 | CORE | IMPL |  |
| 204 | `NtProtectVirtualMemory` | NT | std 16 | COMMON | IMPL | committed pages only (STATUS_NOT_COMMITTED) |
| 205 | `NtPulseEvent` | NT | std 8 | RARE | IMPL |  |
| 206 | `NtQueueApcThread` | NT | std 20 | RARE | TRACE |  |
| 207 | `NtQueryDirectoryFile` | NT | std 40 | CORE | IMPL | FileDirectoryInformation, ANSI names, one entry per call, DOS wildcards |
| 208 | `NtQueryDirectoryObject` | NT | std 24 | RARE | TRACE |  |
| 209 | `NtQueryEvent` | NT | std 8 | RARE | IMPL | EVENT_BASIC_INFORMATION |
| 210 | `NtQueryFullAttributesFile` | NT | std 8 | CORE | IMPL | FILE_NETWORK_OPEN_INFORMATION by name |
| 211 | `NtQueryInformationFile` | NT | std 20 | CORE | IMPL | classes 4, 5, 14, 34 |
| 212 | `NtQueryIoCompletion` | NT | std 8 | RARE | TRACE |  |
| 213 | `NtQueryMutant` | NT | std 8 | RARE | IMPL | MUTANT_BASIC_INFORMATION |
| 214 | `NtQuerySemaphore` | NT | std 8 | RARE | IMPL | SEMAPHORE_BASIC_INFORMATION |
| 215 | `NtQuerySymbolicLinkObject` | NT | std 12 | CORE | IMPL | STATUS_BUFFER_TOO_SMALL with the needed length |
| 216 | `NtQueryTimer` | NT | std 8 | RARE | TRACE |  |
| 217 | `NtQueryVirtualMemory` | NT | std 8 | CORE | IMPL | MEMORY_BASIC_INFORMATION (2-argument Xbox form) |
| 218 | `NtQueryVolumeInformationFile` | NT | std 20 | CORE | IMPL | classes 3, 4, 7; DVD reports no free space |
| 219 | `NtReadFile` | NT | std 32 | CORE | IMPL | synchronous; event signalled; APC routines reported |
| 220 | `NtReadFileScatter` | NT | std 32 | RARE | TRACE |  |
| 221 | `NtReleaseMutant` | NT | std 8 | COMMON | IMPL |  |
| 222 | `NtReleaseSemaphore` | NT | std 12 | CORE | IMPL |  |
| 223 | `NtRemoveIoCompletion` | NT | std 20 | RARE | TRACE |  |
| 224 | `NtResumeThread` | NT | std 8 | CORE | FWD | sched_iface resume_thread |
| 225 | `NtSetEvent` | NT | std 8 | CORE | IMPL |  |
| 226 | `NtSetInformationFile` | NT | std 20 | CORE | IMPL | classes 4 (ignored), 10 rename, 13 delete, 14 position, 19, 20 |
| 227 | `NtSetIoCompletion` | NT | std 20 | RARE | TRACE |  |
| 228 | `NtSetSystemTime` | NT | std 8 | RARE | IMPL | moves wall-clock time only |
| 229 | `NtSetTimerEx` | NT | std 32 | RARE | TRACE |  |
| 230 | `NtSignalAndWaitForSingleObjectEx` | NT | std 20 | RARE | TRACE |  |
| 231 | `NtSuspendThread` | NT | std 8 | CORE | FWD | sched_iface suspend_thread |
| 232 | `NtUserIoApcDispatcher` | NT | std 12 | RARE | TRACE |  |
| 233 | `NtWaitForSingleObject` | NT | std 12 | CORE | FWD |  |
| 234 | `NtWaitForSingleObjectEx` | NT | std 16 | CORE | FWD | file handles are always signalled (synchronous I/O) |
| 235 | `NtWaitForMultipleObjectsEx` | NT | std 24 | CORE | FWD | up to 64 handles, WaitAll/WaitAny |
| 236 | `NtWriteFile` | NT | std 32 | CORE | IMPL | FILE_WRITE_TO_END_OF_FILE; disk full -> STATUS_DISK_FULL |
| 237 | `NtWriteFileGather` | NT | std 32 | RARE | TRACE |  |
| 238 | `NtYieldExecution` | NT | std 0 | CORE | FWD | sched_iface yield |
| 239 | `ObCreateObject` | OB | std 16 | RARE | TRACE |  |
| 240 | `ObDirectoryObjectType` | OB | data | RARE | DATA |  |
| 241 | `ObInsertObject` | OB | std 16 | RARE | TRACE |  |
| 242 | `ObMakeTemporaryObject` | OB | std 4 | RARE | TRACE |  |
| 243 | `ObOpenObjectByName` | OB | std 16 | RARE | IMPL |  |
| 244 | `ObOpenObjectByPointer` | OB | std 12 | RARE | IMPL |  |
| 245 | `ObpObjectHandleTable` | OB | data | RARE | DATA |  |
| 246 | `ObReferenceObjectByHandle` | OB | std 12 | CORE | IMPL | type checked against the *ObjectType data exports; NtCurrentThread() pseudo-handle |
| 247 | `ObReferenceObjectByName` | OB | std 20 | COMMON | IMPL | follows symbolic links |
| 248 | `ObReferenceObjectByPointer` | OB | std 8 | RARE | IMPL |  |
| 249 | `ObSymbolicLinkObjectType` | OB | data | RARE | DATA |  |
| 250 | `ObfDereferenceObject` | OB | fast 0 | CORE | IMPL | fastcall; underflow reported |
| 251 | `ObfReferenceObject` | OB | fast 0 | COMMON | IMPL | fastcall |
| 252 | `PhyGetLinkState` | PHY | std 4 | COMMON | STUB | 0: no link (offline) |
| 253 | `PhyInitialize` | PHY | std 8 | COMMON | STUB | STATUS_SUCCESS |
| 254 | `PsCreateSystemThread` | PS | std 20 | COMMON | FWD | PsCreateSystemThreadEx with defaults |
| 255 | `PsCreateSystemThreadEx` | PS | std 40 | CORE | FWD | thread object + handle; start forwarded to sched_iface create_thread |
| 256 | `PsQueryStatistics` | PS | std 4 | RARE | IMPL | thread objects and open handles |
| 257 | `PsSetCreateThreadNotifyRoutine` | PS | std 4 | RARE | TRACE |  |
| 258 | `PsTerminateSystemThread` | PS | std 4 | CORE | FWD | signals the thread object, sched_iface exit_thread |
| 259 | `PsThreadObjectType` | PS | data | CORE | DATA |  |
| 260 | `RtlAnsiStringToUnicodeString` | RTL | std 12 | CORE | IMPL | Latin-1 mapping; optional pool allocation |
| 261 | `RtlAppendStringToString` | RTL | std 8 | COMMON | IMPL |  |
| 262 | `RtlAppendUnicodeStringToString` | RTL | std 8 | COMMON | IMPL |  |
| 263 | `RtlAppendUnicodeToString` | RTL | std 8 | COMMON | IMPL |  |
| 264 | `RtlAssert` | RTL | std 16 | RARE | IMPL | loud error, continues |
| 265 | `RtlCaptureContext` | RTL | std 4 | RARE | TRACE | needs the recompiler register model |
| 266 | `RtlCaptureStackBackTrace` | RTL | std 16 | RARE | TRACE |  |
| 267 | `RtlCharToInteger` | RTL | std 12 | COMMON | IMPL | NT prefix rules (0x, 0o, 0b) |
| 268 | `RtlCompareMemory` | RTL | std 12 | COMMON | IMPL |  |
| 269 | `RtlCompareMemoryUlong` | RTL | std 12 | COMMON | IMPL |  |
| 270 | `RtlCompareString` | RTL | std 12 | COMMON | IMPL |  |
| 271 | `RtlCompareUnicodeString` | RTL | std 12 | COMMON | IMPL |  |
| 272 | `RtlCopyString` | RTL | std 8 | COMMON | IMPL |  |
| 273 | `RtlCopyUnicodeString` | RTL | std 8 | COMMON | IMPL |  |
| 274 | `RtlCreateUnicodeString` | RTL | std 8 | COMMON | IMPL |  |
| 275 | `RtlDowncaseUnicodeChar` | RTL | std 4 | COMMON | IMPL |  |
| 276 | `RtlDowncaseUnicodeString` | RTL | std 12 | COMMON | IMPL |  |
| 277 | `RtlEnterCriticalSection` | RTL | std 4 | CORE | IMPL | guest RTL_CRITICAL_SECTION; contention waits on its embedded event via sched_iface |
| 278 | `RtlEnterCriticalSectionAndRegion` | RTL | std 4 | COMMON | IMPL |  |
| 279 | `RtlEqualString` | RTL | std 12 | CORE | IMPL |  |
| 280 | `RtlEqualUnicodeString` | RTL | std 12 | COMMON | IMPL |  |
| 281 | `RtlExtendedIntegerMultiply` | RTL | std 12 | COMMON | IMPL |  |
| 282 | `RtlExtendedLargeIntegerDivide` | RTL | std 16 | COMMON | IMPL |  |
| 283 | `RtlExtendedMagicDivide` | RTL | std 20 | COMMON | IMPL |  |
| 284 | `RtlFillMemory` | RTL | std 12 | COMMON | IMPL |  |
| 285 | `RtlFillMemoryUlong` | RTL | std 12 | COMMON | IMPL |  |
| 286 | `RtlFreeAnsiString` | RTL | std 4 | COMMON | IMPL |  |
| 287 | `RtlFreeUnicodeString` | RTL | std 4 | COMMON | IMPL |  |
| 288 | `RtlGetCallersAddress` | RTL | std 8 | RARE | STUB | writes NULLs (no guest unwinder) |
| 289 | `RtlInitAnsiString` | RTL | std 8 | CORE | IMPL |  |
| 290 | `RtlInitUnicodeString` | RTL | std 8 | CORE | IMPL |  |
| 291 | `RtlInitializeCriticalSection` | RTL | std 4 | CORE | IMPL | LockCount -1 |
| 292 | `RtlIntegerToChar` | RTL | std 16 | COMMON | IMPL |  |
| 293 | `RtlIntegerToUnicodeString` | RTL | std 12 | COMMON | IMPL |  |
| 294 | `RtlLeaveCriticalSection` | RTL | std 4 | CORE | IMPL | hand-over signals the embedded event; non-owner leave reported |
| 295 | `RtlLeaveCriticalSectionAndRegion` | RTL | std 4 | COMMON | IMPL |  |
| 296 | `RtlLowerChar` | RTL | std 4 | COMMON | IMPL |  |
| 297 | `RtlMapGenericMask` | RTL | std 8 | RARE | IMPL |  |
| 298 | `RtlMoveMemory` | RTL | std 12 | COMMON | IMPL |  |
| 299 | `RtlMultiByteToUnicodeN` | RTL | std 20 | COMMON | IMPL |  |
| 300 | `RtlMultiByteToUnicodeSize` | RTL | std 12 | COMMON | IMPL |  |
| 301 | `RtlNtStatusToDosError` | RTL | std 4 | CORE | IMPL | table of common codes, FACILITY_WIN32, else 317 |
| 302 | `RtlRaiseException` | RTL | std 4 | COMMON | TRACE | SEH: recompiler-owned |
| 303 | `RtlRaiseStatus` | RTL | std 4 | RARE | TRACE |  |
| 304 | `RtlTimeFieldsToTime` | RTL | std 8 | CORE | IMPL | proleptic Gregorian from 1601; invalid fields -> FALSE |
| 305 | `RtlTimeToTimeFields` | RTL | std 8 | CORE | IMPL | with weekday |
| 306 | `RtlTryEnterCriticalSection` | RTL | std 4 | COMMON | IMPL |  |
| 307 | `RtlUlongByteSwap` | RTL | fast 0 | COMMON | IMPL |  |
| 308 | `RtlUnicodeStringToAnsiString` | RTL | std 12 | CORE | IMPL |  |
| 309 | `RtlUnicodeStringToInteger` | RTL | std 12 | COMMON | IMPL |  |
| 310 | `RtlUnicodeToMultiByteN` | RTL | std 20 | COMMON | IMPL |  |
| 311 | `RtlUnicodeToMultiByteSize` | RTL | std 12 | COMMON | IMPL |  |
| 312 | `RtlUnwind` | RTL | std 16 | CORE | TRACE | SEH unwinding belongs to the recompiler (gap, see section 3) |
| 313 | `RtlUpcaseUnicodeChar` | RTL | std 4 | COMMON | IMPL |  |
| 314 | `RtlUpcaseUnicodeString` | RTL | std 12 | COMMON | IMPL |  |
| 315 | `RtlUpcaseUnicodeToMultiByteN` | RTL | std 20 | COMMON | IMPL |  |
| 316 | `RtlUpperChar` | RTL | std 4 | COMMON | IMPL |  |
| 317 | `RtlUpperString` | RTL | std 8 | COMMON | IMPL |  |
| 318 | `RtlUshortByteSwap` | RTL | fast 0 | COMMON | IMPL |  |
| 319 | `RtlWalkFrameChain` | RTL | std 12 | RARE | STUB | 0 frames |
| 320 | `RtlZeroMemory` | RTL | std 8 | COMMON | IMPL |  |
| 321 | `XboxEEPROMKey` | XBOX | data | RARE | DATA | zero-filled on purpose |
| 322 | `XboxHardwareInfo` | XBOX | data | CORE | DATA | Flags 0 (retail), revisions 0 (unverified) |
| 323 | `XboxHDKey` | XBOX | data | COMMON | DATA | zero-filled on purpose |
| 324 | `XboxKrnlVersion` | XBOX | data | CORE | DATA | 1.0.5838.1 by default (configurable) |
| 325 | `XboxSignatureKey` | XBOX | data | COMMON | DATA | zero-filled on purpose |
| 326 | `XeImageFileName` | XE | data | CORE | DATA | `\Device\CdRom0\default.xbe` |
| 327 | `XeLoadSection` | XE | std 4 | CORE | IMPL | reference counted; bytes from the loader's section_reader |
| 328 | `XeUnloadSection` | XE | std 4 | CORE | IMPL | last reference zeroes the section |
| 329 | `READ_PORT_BUFFER_UCHAR` | PORT | std 12 | RARE | TRACE |  |
| 330 | `READ_PORT_BUFFER_USHORT` | PORT | std 12 | RARE | TRACE |  |
| 331 | `READ_PORT_BUFFER_ULONG` | PORT | std 12 | RARE | TRACE |  |
| 332 | `WRITE_PORT_BUFFER_UCHAR` | PORT | std 12 | RARE | TRACE |  |
| 333 | `WRITE_PORT_BUFFER_USHORT` | PORT | std 12 | RARE | TRACE |  |
| 334 | `WRITE_PORT_BUFFER_ULONG` | PORT | std 12 | RARE | TRACE |  |
| 335 | `XcSHAInit` | XC | std 4 | COMMON | IMPL | SHA-1 (own implementation) |
| 336 | `XcSHAUpdate` | XC | std 12 | COMMON | IMPL |  |
| 337 | `XcSHAFinal` | XC | std 8 | COMMON | IMPL |  |
| 338 | `XcRC4Key` | XC | std 12 | COMMON | IMPL | RC4 (own implementation) |
| 339 | `XcRC4Crypt` | XC | std 12 | COMMON | IMPL |  |
| 340 | `XcHMAC` | XC | std 28 | COMMON | IMPL | HMAC-SHA1 over two data parts |
| 341 | `XcPKEncPublic` | XC | std 12 | RARE | TRACE |  |
| 342 | `XcPKDecPrivate` | XC | std 12 | RARE | TRACE |  |
| 343 | `XcPKGetKeyLen` | XC | std 4 | RARE | TRACE |  |
| 344 | `XcVerifyPKCS1Signature` | XC | std 12 | RARE | TRACE |  |
| 345 | `XcModExp` | XC | std 20 | RARE | TRACE |  |
| 346 | `XcDESKeyParity` | XC | std 8 | RARE | TRACE |  |
| 347 | `XcKeyTable` | XC | std 12 | RARE | TRACE |  |
| 348 | `XcBlockCrypt` | XC | std 20 | RARE | TRACE |  |
| 349 | `XcBlockCryptCBC` | XC | std 28 | RARE | TRACE |  |
| 350 | `XcCryptService` | XC | std 8 | RARE | TRACE |  |
| 351 | `XcUpdateCrypto` | XC | std 8 | RARE | TRACE |  |
| 352 | `RtlRip` | RTL | std 12 | RARE | IMPL | fatal |
| 353 | `XboxLANKey` | XBOX | data | RARE | DATA | zero-filled on purpose |
| 354 | `XboxAlternateSignatureKeys` | XBOX | data | COMMON | DATA | zero-filled on purpose |
| 355 | `XePublicKeyData` | XE | data | RARE | DATA | zero-filled on purpose |
| 356 | `HalBootSMCVideoMode` | HAL | data | RARE | DATA |  |
| 357 | `IdexChannelObject` | IO | data | RARE | DATA |  |
| 358 | `HalIsResetOrShutdownPending` | HAL | std 0 | COMMON | IMPL | set by HalReturnToFirmware/HalInitiateShutdown |
| 359 | `IoMarkIrpMustComplete` | IO | std 4 | RARE | TRACE |  |
| 360 | `HalInitiateShutdown` | HAL | std 0 | COMMON | IMPL | backend hook |
| 361 | `RtlSnprintf` | RTL | cdecl 0 | COMMON | IMPL | cdecl; _snprintf truncation rules |
| 362 | `RtlSprintf` | RTL | cdecl 0 | COMMON | IMPL | cdecl |
| 363 | `RtlVsnprintf` | RTL | cdecl 0 | COMMON | IMPL | va_list is a guest pointer |
| 364 | `RtlVsprintf` | RTL | cdecl 0 | COMMON | IMPL | va_list is a guest pointer |
| 365 | `HalEnableSecureTrayEject` | HAL | std 0 | RARE | STUB | no-op |
| 366 | `HalWriteSMCScratchRegister` | HAL | std 4 | COMMON | STUB | stored only |

## 3. Failure policy: loud, never silent

All messages go through `Diag` (`src/kshim/diag.hpp`): a sink (stderr by default; the Switch backend will route it to
the log file in [PLATFORM_LAYER.md](PLATFORM_LAYER.md) section 8), per-severity counters, the last N entries (for
crash reports and tests) and a fatal hook.

| Situation | Severity | What the caller gets |
|---|---|---|
| Call to a TRACE export | **Fatal**: `xboxkrnl!<Name> (ordinal N, <category>, <tier>) is not implemented; called from <return address>` | if the fatal hook returns: `eax = STATUS_NOT_IMPLEMENTED` (0xC0000002), stack popped by the export's argument size |
| A data export's thunk called as a function | Fatal | same |
| Unknown ordinal (0, > 366, import by name) | Fatal at call time; the binder already lists it before boot | same |
| Guest bug check (`KeBugCheck*`), `RtlRip`, `HalReturnToFirmware` without a backend hook | Fatal | - |
| Guest memory corruption: pool overrun/underrun, double free, contiguous/system slack overwrite, reference count underflow, non-owner mutant or critical-section release, invalid IRQL transition | Error | the documented NT status, state left unchanged |
| Guest access outside guest memory (NULL page, MMIO through plain memory) | Error `guest fault: ...` | reads return 0, writes are dropped |
| Unsupported information class, EEPROM index, SMBus device, PCI access, path outside the mapped namespace, APC completion routine | Warn (or Error for APCs) | the NT error status |
| STUB export called | Debug `stub: xboxkrnl!<Name>` (Warn for `DbgBreakPoint*`), **once per export**; later calls are only counted (`Kernel::stub_calls`) | the documented constant |

The default fatal hook is `std::abort()`: an unimplemented export never returns a fake `0` that the game would take as
success. This is the main difference from xboxrecomp, whose generic stub logs once and returns 0
(`kernel_bridge.c:11044-11067`, `bridge_generic_stub` at `:5527`, commit `e71693bb`) (1). During bring-up the
backend may install a hook that records and continues; the stack stays balanced because every row carries its
argument size. `RtlUnwind`, `RtlRaiseException`, `ExRaiseException`/`ExRaiseStatus` and `RtlCaptureContext` stay
TRACE on purpose: SEH needs the recompiler's frame model (RECOMP_PIPELINE.md), not a kernel stub.

Cost of the policy on the hot path (ADR 0021 F1): `Diag::wants(sev)` is true only for messages at or above
`min_sev`; anything below is counted, never formatted or kept, and call sites with variable text (`Av*`,
`HalReadWritePCISpace`) format only when `wants()` says so. A STUB is logged the first time it is called and then
only counted, so a STUB in a frame loop costs what an implemented export costs and allocates nothing
(`stub_path_logs_once_and_makes_no_allocation` counts global `operator new` calls). Measured with `ngb-rt-bench` R3
(PR #38) on an M1 with Apple clang, medians of 7 rounds, same machine back to back: a STUB call went from 334.7 ns to
9.4 ns; the cheapest implemented call (`KeGetCurrentIrql`) from 26.5 ns to 9.1 ns (mostly F2 below).

Leak detection: `Kernel::report_leaks()` lists every live pool block (with tag and sequence number), every page
allocation except the image, kernel data, GPU instance memory and persisted contiguous memory, and every open handle
(type and name). The backend calls it at exit in debug builds; tests call it directly.

## 4. Memory model

```
guest VA                                   host
0x00000000 - 0x0000FFFF  NULL guard        never mapped; also holds the kernel call tokens (section 8)
0x00010000 - ...         XBE image         claimed by the loader (MemKind::Image)
...      - ram           RAM part          physical == VA; contiguous allocations come from here (top-down)
ram      - window        rest of window    virtual reservations that do not fit, system memory, pool, stacks
0x80000000 + [0, ram)    kernel alias      same bytes as [0, ram): what MmAllocateContiguousMemory returns
everything else          not memory        MMIO (NV2A 0xFD000000, APU, ...) only through MmMapIoSpace devices
```

- **Window and RAM sizes** are configuration: `KernelConfig::window` (default 128 MiB, the ngbrecomp-nx layout,
  [PLATFORM_LAYER.md](PLATFORM_LAYER.md) section 6) and `ram` (64 MiB retail). Committed pages are counted against
  `ram` (the physical budget), so a title that commits more than 64 MB fails as on the console, while address space
  reservations may exceed it (E).
- **Pages and granularity**: 4 KB pages (nxdk `PAGE_SIZE`, (1)); `NtAllocateVirtualMemory` reservations are 64 KB
  aligned and sized up to whole pages (Cxbx-Reloaded `VMManager.cpp:89,1353` at
  [585c49a50af1](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/tree/585c49a50af1), (1); matches NT). Commit inside a
  reservation, `MEM_TOP_DOWN`, `MEM_RESET` (advisory), `MEM_NOZERO`; `DECOMMIT` ranges and `RELEASE` of whole
  reservations; `NtQueryVirtualMemory` reports runs of identical pages.
- **Contiguous memory**: `MmAllocateContiguousMemory(Ex)` takes a free physical run inside `[lowest, highest]` with the
  requested alignment, top-down (Cxbx-Reloaded `PhysicalMemory.cpp:188` searches from the top, (1); the real kernel's
  order is (U)), and returns `0x80000000 | physical` (Cxbx-Reloaded `AddressRanges.h:50-62`, (1)).
  `MmGetPhysicalAddress` folds the alias back. `MmPersistContiguousMemory` marks a block to survive a relaunch (and
  removes it from leak reports).
- **Page protection** is recorded per page (`PAGE_READONLY` ... `PAGE_EXECUTE_READWRITE`, plus `PAGE_GUARD`,
  `PAGE_NOCACHE` 0x200, `PAGE_WRITECOMBINE` 0x400; nxdk values) and validated (one base protection, not
  NOCACHE+WRITECOMBINE together). It is **not enforced**: recompiled code writes guest memory directly, and Horizon
  refuses `svcSetProcessMemoryPermission` on such pages (nfsmw-nx notes, [PLATFORM_LAYER.md](PLATFORM_LAYER.md)).
  NOCACHE/WRITECOMBINE are hints the renderer may read through `MmQueryAddressProtect`.
- **Kernel stacks** (`MmCreateKernelStack`) get a NOACCESS guard page below them; **GPU instance memory**
  (`MmClaimGpuInstanceMemory`) is the top of RAM minus a 64 KB padding, the call returns the end of the area, a
  query with `0xFFFFFFFF` changes nothing and a later smaller claim frees the excess (Cxbx-Reloaded
  `VMManager.cpp:560-625`, (1)).
- **MMIO**: `MmMapIoSpace` maps only ranges a backend registered (`MemoryManager::register_device`, e.g. the HLE
  renderer for NV2A) and returns the physical address unchanged (Cxbx-Reloaded `VMManager.cpp:858-863` returns
  addresses at or above 0xF0000000 unchanged, (1)). An unregistered range is an error: we want to know which title
  path touches hardware.
- **Overflow and use-after-free detection**: the slack between the requested size and the page end of contiguous and
  system allocations is filled with `0xFD` and checked at free and by `check()`; pool blocks have a 16-byte header
  (magic, size, tag, sequence) and an 8-byte `0xFC` trailer; freed and decommitted memory is filled with `0xDD`.
  Freshly committed memory is zeroed (NT guarantee); pool and contiguous blocks are zeroed too, for determinism (E).

## 5. Data exports

Data exports live in one 8 KB kernel data block (`MemKind::KernelData`); the thunk slot of a data import receives the
variable's address (`Kernel::data_address`). Layouts follow nxdk `xboxkrnl.h` (CC0, offsets written out by us).

| Export (ordinal) | Content |
|---|---|
| `KeTickCount` (156) | milliseconds since boot from the simulated clock (V: nxdk comment and Cxbx-Reloaded count ms) |
| `KeTimeIncrement` (157) | 10000 (1 ms in 100 ns units) (V, both emulators) |
| `KeInterruptTime` (120), `KeSystemTime` (154) | `KSYSTEM_TIME` {LowPart, High1Time, High2Time}, High2 written first |
| `XboxHardwareInfo` (322) | {Flags 0 = retail (no devkit/arcade bits), GpuRevision 0, McpRevision 0} (revisions (U)) |
| `XboxKrnlVersion` (324) | 1.0.5838.1 by default, configurable (which kernel the title expects is (U)) |
| `LaunchDataPage` (164) | a pointer: NULL on a cold boot; `Kernel::set_launch_data()` fills a persisted 4 KB page (header: type, title id, 520-byte path, flags; data at 0x400) for warm launches |
| `XeImageFileName` (326) | `ANSI_STRING` `\Device\CdRom0\default.xbe` (configurable) |
| `KdDebuggerNotPresent` (89) / `KdDebuggerEnabled` (88) | TRUE / FALSE |
| `HalDiskCachePartitionCount` (40), `HalDiskModelNumber` (41), `HalDiskSerialNumber` (42) | 3, `ANSI_STRING`s with neutral text |
| `*ObjectType` (16, 22, 30, 31, 64, 70, 71, 240, 249, 259) | `OBJECT_TYPE` blocks with a pool tag; `ObReferenceObjectBy*` maps their addresses back to object types |
| `XboxHDKey`, `XboxSignatureKey`, `XboxLANKey`, `XboxEEPROMKey`, `XboxAlternateSignatureKeys`, `XePublicKeyData` | **zero-filled on purpose**: the project never ships, derives or asks for console keys (AGENTS.md). Consequence: save signatures differ from a console's, so saves are not portable to real hardware |
| `MmGlobalData`, `ObpObjectHandleTable`, `IdexChannelObject`, `KiBugCheckData`, `HalBootSMCVideoMode` | zeroed opaque blocks (`KiBugCheckData` is filled by `KeBugCheckEx`) |

The time variables are refreshed by `Kernel::tick()`, which `Kernel::call` runs before every export, so a title
polling `KeTickCount` in a loop sees time move as the simulated clock does. Since ADR 0021 F2 the refresh is **by
tick**: `tick()` reads the clock and returns at once unless the 1 ms tick (`KeTimeIncrement`) changed; when it did,
it writes the **tick-aligned** time (`floor(t / 10000) * 10000`) into `KeInterruptTime` and `KeSystemTime`, which is
what NT's clock interrupt does (it adds `KeTimeIncrement` each tick). The values are therefore a pure function of
the clock, independent of how often the guest calls the kernel, and replay bit for bit. `KeQueryInterruptTime` and
`KeQuerySystemTime` return the same tick-aligned values (on the console both read the KSYSTEM_TIME the clock
interrupt updates), so a function read followed by a data read never goes backwards
(`query_functions_and_data_exports_never_go_backwards`); only `KeQueryPerformanceCounter` stays exact to 100 ns.
`NtSetSystemTime` forces a rewrite. Cost: `tick()` alone went from 18.9 ns to 2.5 ns (`ngb-rt-bench` R3 `tick_only`, M1, same run as
section 3).

## 6. File I/O

```
OBJECT_ATTRIBUTES (RootDirectory + ANSI ObjectName)
  -> full name (a directory/file handle as root is prefixed)
  -> ObjectManager::resolve_links   (\??\T: -> \Device\Harddisk0\Partition1\TDATA\4E470001, chains, loop guard)
  -> platform::map_xbox_path        (src/platform/path_map: drive table, traversal and character rules)
  -> platform::resolve_case         (case-insensitive lookup through IVfs, ambiguity warning)
  -> IVfs                           (MemVfs in tests; POSIX/libnx backend later)
       ZpackVfs (optional)          decorator over the backend for the game tree: containers written by
                                    `--game-files compress` read back as the original bytes (ADR 0020)
```

- Symbolic links are objects created by `IoCreateSymbolicLink` (XAPI creates `D:`, `T:`, `U:`, `Z:` itself at start-up;
  which targets exactly is (U)). Without a link, `\??\D:\x` still works because the path mapper accepts drive
  letters. Device objects exist for `\Device\CdRom0` and `\Device\Harddisk0\Partition1..5`. The partition-to-drive
  table is the platform layer's ([PLATFORM_CODE.md](PLATFORM_CODE.md) section 4); note that xboxdevwiki
  ([Hard Drive](https://xboxdevwiki.net/Hard_Drive)) lists Partition2 = C (system) and 3/4/5 = X/Y/Z, and
  `path_map` follows it since ADR 0023 (open question K4, resolved).
- `NtCreateFile`/`NtOpenFile`/`IoCreateFile`: the six dispositions with the NT `Information` values, directory and
  non-directory options, `FILE_DELETE_ON_CLOSE`; `D:` is read-only (`STATUS_ACCESS_DENIED`); a writable drive's
  root directory is created on first use (a console always has it). Crash-safe overwrite: an existing file on a
  writable drive opened with truncation (`SUPERSEDE`, `OVERWRITE`, `OVERWRITE_IF`) is written to `<file>.ngb-tmp` and
  moved over `<file>` when the handle closes (rename over, else remove + rename). A run killed mid-save leaves the
  old file; a shadow whose target is gone (stop between remove and rename) is finished on the next open or listing;
  shadows are never listed. Other handles see the last committed bytes until the writer closes.
- `NtReadFile`/`NtWriteFile`: explicit offsets, `FILE_USE_FILE_POINTER_POSITION`, `FILE_WRITE_TO_END_OF_FILE`,
  `STATUS_END_OF_FILE`, `STATUS_DISK_FULL`. Requests complete synchronously: a completion event is signalled, an APC
  routine is reported loudly (it would need a guest callback), and file handles are always signalled for waits.
- `NtQueryInformationFile` classes 4 (basic), 5 (standard), 14 (position), 34 (network open); `NtSetInformationFile`
  4 (accepted, not stored), 10 (rename, with `ReplaceIfExists` and a root handle), 13 (delete on close), 14, 19, 20.
- `NtQueryDirectoryFile` (10 arguments, no `ReturnSingleEntry` on Xbox, (V) nxdk + xboxrecomp): class 1
  `FILE_DIRECTORY_INFORMATION` with an **ANSI** file name at 0x40 (nxdk `OCHAR` is `char`), one entry per call (as
  Cxbx-Reloaded does, (1)), the mask latched on the first call or a restart, DOS wildcards (`*.*` matches names
  without a dot), `STATUS_NO_SUCH_FILE` when nothing ever matched and `STATUS_NO_MORE_FILES` after the last entry, an
  entry that does not fit stays queued (`STATUS_BUFFER_OVERFLOW`). Order is case-insensitive by name; the real
  FATX/XDVDFS order is on-disk order (U).
- `NtQueryVolumeInformationFile` classes 3, 4, 7: DVD 2048-byte sectors and no free space; HDD 512-byte sectors and
  16 KB clusters (FATX, (1)); sizes from `IVfs`.
- `NtDeviceIoControlFile` / `NtFsControlFile` on a bare `\Device\Harddisk0\PartitionN` (first boot: the config area
  has no cache table, so XAPI checks the title's cache partition, dismounts it, writes the table and quick-reboots):
  `IOCTL_DISK_GET_DRIVE_GEOMETRY` (0x70000; one sector per track and track per cylinder, 512-byte sectors, fixed
  media), `IOCTL_DISK_GET_PARTITION_INFO` (0x74004) and `FSCTL_DISMOUNT_VOLUME` (0x90020, a no-op: a host folder
  backs the volume). Offsets and lengths are the retail layout per https://xboxdevwiki.net/Hard_Drive (unverified
  on a console). Other codes, or a handle below the partition root: warning + `STATUS_INVALID_DEVICE_REQUEST`.
  The host harness (tools/host-boot) and the game NRO (src/switch/boot/relaunch.hpp: libnx `envSetNextLoad` on
  itself, then exit; one boot per process) follow that quick reboot, at most 3 relaunches each, so a fresh root (game
  files only) reaches the title. The launch data page is not carried over yet.
- Not supported: classes beyond these (warning + `STATUS_INVALID_INFO_CLASS`), `NtReadFileScatter`/`NtWriteFileGather`
  and IRP-level `Io*` (TRACE).

## 7. HAL, AV and settings

| Export | Behaviour |
|---|---|
| `HalReadSMCTrayState` | `KernelConfig::tray_state`, default 0x60 "media detected"; 0x10 open, 0x40 closed/no media (V: Cxbx-Reloaded `EmuKrnlHal.cpp:63-65` and xemu `smbus_xbox_smc.c:63-65`). xboxrecomp writes 0x10 with a "media detected" comment, which per those two sources means "open" |
| `HalReadSMBusValue` / `HalWriteSMBusValue` | SMC at 0x20/0x21: tray (0x03), CPU/board temperature (0x09/0x0A, plausible constants); writes are recorded and read back; any other device answers `STATUS_UNSUCCESSFUL` with a warning (register meanings (U)) |
| `HalReadWritePCISpace` | reads as an empty slot (0xFF), writes ignored; the first read and the first write warn, later ones are counted |
| `HalReturnToFirmware`, `HalInitiateShutdown` | call the backend hook (exit to the homebrew menu, or relaunch for `XLaunchNewImage`); fatal without a hook. Shutdown notifications are kept for the backend, which must call them through the recompiler |
| `HalIsResetOrShutdownPending`, `HalEnableSecureTrayEject`, `HalWriteSMCScratchRegister` | flag / no-op / stored |
| `Av*` | accepted and traced; the renderer owns the display mode ([RENDERER.md](RENDERER.md)) |
| `ExQueryNonVolatileSetting` | EEPROM values from `KernelConfig`, which the settings bridge fills from the user's TOML: language (`XC_LANGUAGE` 7; 1 English ... 9 Portuguese; from `[general] game_language`, SETTINGS.md section 9), video flags (`XC_VIDEO` 8: 0x10000 widescreen, 0x20000 720p, 0x40000 1080i, 0x80000 480p), audio, AV region (`0x103`, default NTSC-M 60 Hz 0x00400100), game region (`0x104`, 1 = North America), parental controls. Indices (V: nxdk `xboxkrnl.h:4260-4288` and Cxbx-Reloaded); language ids and region values (1). Other indices (MAC address, serial, online key) warn and fail. Type is `REG_DWORD` (4). `ExSaveNonVolatileSetting` keeps user-section changes for the session only |
| `KeQueryPerformanceFrequency` | 3,375,000 Hz, the value Cxbx-Reloaded returns (`EmuKrnlKe.cpp:546,1493-1496`, (1)). 733,333,333 Hz is the CPU clock (`rdtsc`), which titles that read the TSC compile in themselves (xboxrecomp `kernel_hal.c:1762-1775`) (U on hardware) |
| IRQL (`KfRaiseIrql`, `KfLowerIrql`, `KeRaiseIrqlTo*`, `KeGetCurrentIrql`) | tracked; an inverted raise/lower is reported. An ISR runs at its KINTERRUPT's IRQL and a DPC at 2 (section 9a); the IRQL is the scheduler's (`ISched::irql`), per thread: a raised IRQL holds back interrupts at or below it and, from 2, DPCs and thread switches; `KfLowerIrql` delivers them (KINT-3, [SCHEDULER.md](SCHEDULER.md) section 4a) |
| `Phy*` | link down, offline: Xbox Live and system link are out of scope |
| `XeLoadSection` / `XeUnloadSection` | reference counted on the XBE section header (`SectionReferenceCount` at 0x18, head/tail shared-page counters at 0x1C/0x20); the first load copies raw bytes through the loader's `section_reader` and zeroes the tail; the last unload zeroes the section |
| `XcSHA*`, `XcRC4*`, `XcHMAC` | SHA-1, RC4 and HMAC-SHA1 written for this project from FIPS 180-4 / RFC 2104, tested against published vectors (FIPS "abc", RFC 2202). The other `Xc*` (public key, DES) are TRACE |

## 8. Import binding

`binding.hpp` and `tools/ngb bind-imports` implement the same rules:

| Import | Slot value |
|---|---|
| function (any status) | call token `0x0000E000 + 4 * ordinal`. Tokens lie in the never-mapped NULL guard, so they cannot collide with guest code or data; the recompiler's indirect-call resolver passes any token to `dispatch_icall()`, which calls `Kernel::call` |
| data export | the variable's guest VA in the kernel data area (offline: `kernel-data`, assigned at run time) |
| unknown ordinal, import by name, duplicate | binding error: the table is refused (`apply_bindings` returns false; the CLI exits 2) |
| TRACE function | bound (calls fail loudly) and listed in `problems`; `--strict` makes the CLI exit 1 |

xboxrecomp patches function slots with `0xFE000000 + slot * 4` instead (`kernel_bridge.c:133-134`) (1); an ordinal-based
token makes the value independent of the slot order and readable in a crash dump (E).

`tools/ngb bind-imports <default.xbe | folder | image> [--json] [--out FILE] [--strict]` prints one row per thunk slot
(slot VA, ordinal, name, kind, convention, tier, status, slot value) and a summary. `--out` writes the JSON only
outside the repository. The table holds ordinals, names and the thunk address, no XBE bytes. The module is
`tools/ngbtool/bind_imports.py`, registered in `cli.py` by one line; tests (`tools/tests/test_bind_imports.py`) use
the synthetic XBE from `tools/tests/synthetic_xbe.py`.

## 9. Scheduler contract (`src/kshim/sched_iface.h`)

The scheduler task (`src/sched/`, feat/xbox-scheduler) owns guest threads, the simulated clock, waits, timers and
DPCs. The shim never includes `src/sched/`; it declares what it needs in `sched_iface.h`, and `SchedStub` implements
it deterministically for tests (settable clock and current thread, waits that poll once and call an `on_block` hook,
recorded timers/DPCs, deadlock counted instead of hanging).

- Dispatcher state lives **in guest memory** (`DISPATCHER_HEADER.SignalState` of `KEVENT`, `KSEMAPHORE`, `KMUTANT`,
  `KTIMER`, thread objects, and the event at offset 0 of `RTL_CRITICAL_SECTION`). A wait key is the guest VA of a
  header. The scheduler asks the shim, through `IWaitTarget::is_signalled`/`try_satisfy` (implemented by `Kernel`),
  whether a key is signalled and consumes it (auto-reset events reset, semaphores decrement, mutants take an owner).
  WaitAll checks all keys first, then consumes them.
- The shim calls `ISched::signalled(key)` whenever a key may have become signalled (`KeSetEvent`, semaphore release,
  mutant release, critical-section hand-over, thread exit).
- Times use NT 100 ns units; negative intervals are relative. `interrupt_time()` is the simulated clock.
- Calls happen with the kernel lock held on the thread running guest code (one guest CPU, as on the Xbox), so the
  `Interlocked*` exports are plain read-modify-write on guest memory.
- Thread objects are created here (handle, body, `ThreadStart` with start routine, two contexts, stack and TLS sizes,
  the object VA to signal at exit); `create_thread` returns the scheduler's thread id.

The implementation on the real scheduler, and the wait semantics it adds: [KSHIM_SCHED_GLUE.md](KSHIM_SCHED_GLUE.md) (ADR 0017).

### 9a. Interrupts

The shim owns the guest-visible half; the scheduler side (`SchedAdapter`, [KSHIM_SCHED_GLUE.md](KSHIM_SCHED_GLUE.md)
section 5a) owns the device lines and calls the guest ISR.

- `KINTERRUPT` lives in guest memory, layout from nxdk `xboxkrnl.h` (CC0, layout only): `ServiceRoutine` @0,
  `ServiceContext` @4, `BusInterruptLevel` @8, `Irql` @0xC, `Connected` @0x10, `ShareVector` @0x11, `Mode` @0x12
  (0 `LevelSensitive`, 1 `Latched`), `ServiceCount` @0x14, `DispatchCode[22]` @0x18; 0x70 bytes.
  `KeInitializeInterrupt` stores `Vector - 0x30` as the bus level, as Cxbx-Reloaded does (`EmuKrnlKe.cpp`, (1)), and
  leaves `DispatchCode` zero (it is x86 code on the console; nothing runs it here).
- `HalGetInterruptVector(level)` = `level + 0x30` with IRQL `27 - level`, for levels 0..27, else 0 and the IRQL is
  left untouched (Cxbx-Reloaded `CxbxKrnl.h` `IRQ2VECTOR`/`VECTOR2IRQL`, (1); the console's own values are (U)).
- `KeConnectInterrupt` sets `Connected`, records the object for its level and enables the level; it returns FALSE if
  the object is already connected, its level is out of range, or the level already has an object (one per level, as
  in Cxbx-Reloaded; `ShareVector` is not modelled and is reported). `KeDisconnectInterrupt` (BOOLEAN, nxdk
  prototype) undoes it and returns whether the object was connected. `HalEnableSystemInterrupt` /
  `HalDisableSystemInterrupt` set and clear the level's enable bit without touching the connection.
- `Kernel::interrupt_object(level)` is the object to call: connected **and** enabled, else 0. After every change the
  shim calls `ISched::interrupt_changed(level)`, so a line that is already asserted is delivered as soon as an ISR
  can take it. `KeIsExecutingDpc` asks `ISched::in_dpc()` (`SchedStub`: always false).
- Device to level: NV2A 3, APU 5, ACI (AC97) 6 (Cxbx-Reloaded `EmuKrnlHal.cpp` `IRQNames`, taken from Xbox Linux,
  (1)); the mapping lives in `SchedAdapter::bus_level`, the device models only know `IrqSource`.

Sources: nxdk [`xboxkrnl.h`](https://github.com/XboxDev/nxdk/blob/848bc0e9b4cf/lib/xboxkrnl/xboxkrnl.h) (CC0);
Cxbx-Reloaded [`EmuKrnlKe.cpp`, `EmuKrnlHal.cpp`, `CxbxKrnl.h`](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/tree/585c49a50af1255ab155099e06f24505f9c5a800/src/core/kernel)
(GPL-2.0-or-later, read for facts, no code copied).

## 10. Mapping to Switch services

| Shim piece | Switch (libnx/Horizon) mapping | State |
|---|---|---|
| Guest window | one `virtmemReserve` + mapped heap of `window` bytes; host pointer = base + guest VA. The `0x80000000` alias: either a 4 GB reserved window (ADR 0009 B2: a 32-bit offset needs no check) with the RAM part mapped twice, or a second view of the first 64 MB (nfsmw-nx's lazy 4 MB commits avoid mapping-count limits, PLATFORM_LAYER.md section 6) | design; 4 GB reservation on Horizon is (U), ADR 0009 open question |
| Page protection | recorded only (`svcSetProcessMemoryPermission` is refused on such pages, nfsmw-nx) | by design |
| `IVfs` | POSIX on newlib `sdmc:` (`fopen`/`opendir`, the same calls `atomic_save.cpp`'s `PosixFileOps` uses), root from `argv[0]` | to write (backend) |
| Time | `armGetSystemTick()` (19.2 MHz) behind the scheduler's simulated clock; wall-clock boot time from `timeGetCurrentTime` once at start-up | scheduler task |
| Threads, waits | scheduler task: cooperative guest threads on host threads/fibers ([TIMING_AND_THREADS.md](TIMING_AND_THREADS.md)) | scheduler task |
| `HalReturnToFirmware` | `appletRequestExitToSelf` / return from `main`; relaunch for `XLaunchNewImage` | backend |
| `Diag` sink | the platform log ring (`logs/ngb-switch.log`), fatal hook -> error screen with name + ordinal | backend |
| EEPROM settings | settings bridge (`src/platform/settings_bridge.hpp`): language, video mode flags (480p/720p/widescreen), region | backend |
| MMIO devices | `XboxDevices::register_with` (`src/devices/`) registers NV2A, APU and AC97 with `MemoryManager::register_device` ([RENDERER.md](RENDERER.md) section 18) | done on the host; device lines reach the connected guest ISR through `SchedAdapter` (section 9a, [KSHIM_SCHED_GLUE.md](KSHIM_SCHED_GLUE.md) section 5a) |

## 11. How existing projects do it (read-only study)

- **xboxrecomp** (sp00nznet, MIT, [e71693bb](https://github.com/sp00nznet/xboxrecomp/tree/e71693bb389e604cefd2f39dc35cc18b1a8ff5c2)),
  vendored by **ngbrecomp** ([7f884229](https://github.com/gamboozino/ngbrecomp/tree/7f884229d785780dc1ca5bd520352632ffe57b99)/xboxrecomp,
  older copy; `src/main.c:899,909` call `xbox_kernel_init` / `xbox_kernel_bridge_init`). Win32-hosted C kernel in
  `src/kernel/` (about 38 kLOC with the NV2A parts): a `CreateFileMapping` memory layout with 28 mirror views, a
  thunk table patched to `0xFE000000 + slot*4` synthetic VAs, `RECOMP_ICALL` resolving those to per-ordinal
  `bridge_*` wrappers that read the emulated stack, a per-ordinal argument-size table, data exports in a kernel data
  area, path translation to Windows paths, Win32 events/semaphores for sync. Its README claims all 371 ordinals routed
  (347 functions + 24 data); its own coverage tool warns that many routes are "documented stubs" returning 0, and
  that wrappers which allocate on the host heap but hand pointers to guest code crashed titles
  (`tools/kernel_audit/coverage.py` docstring). We keep its overall shape (thunk patching, ICALL routing, data
  area, argument-size table) and change three things: allocations and objects always live in guest memory; the
  export table is data shared with an offline binder; unimplemented exports are fatal, not 0.
- **Cxbx-Reloaded** (GPL-2.0-or-later files, [585c49a50af1](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded/tree/585c49a50af1))
  and **xemu** (LLE, GPL-2.0/LGPL, [9896f073e739](https://github.com/xemu-project/xemu/tree/9896f073e739)): used for
  facts only (values in sections 4, 5, 7), no code.
- **nxdk** ([848bc0e9b4cf](https://github.com/XboxDev/nxdk/tree/848bc0e9b4cf), `lib/xboxkrnl/` CC0-1.0): names,
  prototypes and structure layouts. CC0 would allow copying, but nothing was copied: rows and layouts are written out
  by us. OpenXDK (GPL-2.0, header without a notice) was not used.

## 12. Tests

All host tests are synthetic (no game bytes) and run under AddressSanitizer + UndefinedBehaviorSanitizer:
`make -C src/kshim test` (also wired into CMake/CTest and the `kshim` workflow with GCC and Clang).

| Suite | Tests | Checks | Covers |
|---|---:|---:|---|
| `test_exports` | 6 | 3394 | table covers 1..366, no duplicate ordinals or names, column consistency, status column == implementation |
| `test_mm` | 19 | 147 | guest window, alias, every `Mm*` and `Nt*VirtualMemory` export, granularity, budget, leaks, overflow |
| `test_pool` | 7 | 127 | `ExAllocatePool*`, `ExFreePool`, `ExQueryPoolBlockSize`, overrun, underrun, double free, reuse, exhaustion |
| `test_ob` | 12 | 87 | handles, `NtClose`, `NtDuplicateObject`, `Ob*`, names, symbolic links, handle-table overflow, leaks |
| `test_file_io` | 16 | 179 | every file export over `MemVfs` and `path_map`, case resolution, rename, delete-on-close, directory masks |
| `test_time_sync` | 18 | 178 | time exports (data exports by tick), `KeTickCount`, events, semaphores, mutants, waits, critical sections with contention, timers, DPCs, threads, IRQL, bug checks |
| `test_rtl` | 20 | 165 | strings, conversions, lists, interlocked, large integers, time fields, status mapping, printf family |
| `test_hal_misc` | 14 | 743 | HAL, SMBus, PCI, shutdown, AV, EEPROM, XBE sections, SHA-1/RC4/HMAC vectors, data exports, `KINTERRUPT` layout, connect/disconnect, enable mask, `HalGetInterruptVector` |
| `test_dispatch` | 12 | 684 | thunk ABI (stdcall/fastcall/cdecl, 64-bit returns, LARGE_INTEGER by value), every STUB, every TRACE fails loudly, STUB path logged once with no allocation |
| `test_binding` | 5 | 32 | thunk table read, binding, unknown/duplicate detection, slot patching, call tokens |
| `test_zpack_vfs` (only with libzstd) | 10 | 171 | zpack containers over `MemVfs`: sizes 0 to 3 blocks + 77, raw/zero/mixed blocks, random access, LRU cache, read-only, 13 corruption and truncation cases, NtReadFile through the kernel |
| **total** | **129** | **5736** | |
| `check_coverage.py` | - | - | every IMPL/FWD/STUB/DATA export is named in a test |
| `tools/tests/test_bind_imports.py` | 7 | - | `ngb bind-imports` on synthetic XBEs, table parsing, token base shared with C++ |

## 13. Unverified, limits, open questions

Unverified (U) and single-source (1) facts are marked inline. The main ones: performance-counter frequency;
contiguous allocation order; `MmMapIoSpace` and `MmClaimGpuInstanceMemory` semantics (emulator behaviour only);
SMBus register meanings; `XboxKrnlVersion` and hardware revisions the title expects; directory enumeration order;
the size of the title's SHA-1 context buffer (ours uses 92 bytes); which symbolic links XAPI creates.

Limits by design: synchronous I/O only (no APCs, no `STATUS_PENDING`); no SEH (`RtlUnwind` and friends are the
recompiler's); protections recorded, not enforced; no IRPs, devices, port I/O or public-key crypto; interrupts only for the bus levels above (no shared vectors, no software interrupts); EEPROM
writes last for the session; key material is zero.

Open questions (for the PR and `docs/OPEN_QUESTIONS.md` owners; defaults in brackets):
- **K1 (legal-steward)**: the export table lists the 366 xboxkrnl export names and ordinals. They are interface facts,
  published under CC0 by nxdk and on xboxdevwiki, and RECOMP_PIPELINE.md section 1.2 had chosen not to reproduce a
  name table. Is shipping it acceptable? [yes: CC0 source, names only, no Microsoft text; see ADR 0015]
- **K2 (founder)**: default fatal policy for TRACE exports in release builds: abort with an error screen, or record
  and return `STATUS_NOT_IMPLEMENTED`? [abort in all builds until the first full playthrough log is clean]
- **K3 (scheduler task)**: accept `sched_iface.h` as the contract, in particular dispatcher state in guest memory and
  `IWaitTarget` callbacks. [yes]
- **K4 (switch-platform-engineer)**: `path_map` maps Partition2/3/4 to X/Y/Z, xboxdevwiki says 2 = C and 3/4/5 =
  X/Y/Z. Align `path_map` with the wiki? [yes, in a platform PR]
- **K5 (gpu-renderer-engineer)**: register NV2A/APU MMIO with `MemoryManager::register_device` from the HLE backends,
  and read `PAGE_WRITECOMBINE` via `MmQueryAddressProtect` for upload heuristics. [yes] Registration done (R-02: `src/devices`, RENDERER.md section 18).
