# ADR 0015: Kernel shim design and licensing

- Status: Accepted (2026-12-15, standing policy); caveat: K1 is a legal working assumption, not legal advice, lawyer review owed
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer

## Context
Recompiled Xbox code reaches the kernel only through the XBE's kernel thunk table: `0x80000000 | ordinal` words for
the 366 retail exports of `xboxkrnl.exe` ([xboxdevwiki Kernel](https://xboxdevwiki.net/Kernel); nxdk
`lib/xboxkrnl/xboxkrnl.exe.def`, CC0-1.0, [848bc0e9b4cf](https://github.com/XboxDev/nxdk/tree/848bc0e9b4cf)).
ADR 0001/0005 plan to fetch ngbrecomp and its vendored xboxrecomp (MIT) at build time; their kernel layer
(`xboxrecomp/src/kernel/`, about 38 kLOC with NV2A parts) is Win32-hosted, keeps some allocations on the host heap
while handing pointers to guest code, and returns 0 from unimplemented exports (its own coverage tool documents both
problems: `tools/kernel_audit/coverage.py`, commit `e71693bb`). We need a kernel layer that builds and is tested on
macOS/Linux now, maps onto Horizon later, and tells us which exports a title needs before the disc dump arrives.
Guest threads, waits and the simulated clock belong to the scheduler task (`src/sched/`), which this layer must not
edit.

## Options considered
1. **Use xboxrecomp's kernel as is** (fetched, MIT). Most coverage on paper; Win32 APIs throughout (CreateFileMapping,
   Win32 events, Windows paths) would need a port anyway; silent 0 returns hide missing exports; host-heap pointers in
   guest memory have crashed titles. Not host-testable on our CI without that port.
2. **Port xboxrecomp's kernel file by file** to POSIX/libnx with attribution. Keeps its structure and its bugs (tray
   state value, EEPROM index order, mis-sized arguments: see KERNEL_SHIM.md sections 2 and 7) and its 11 kLOC bridge
   file; tests would have to be written afterwards.
3. **Write our own portable shim** (this ADR): guest-memory-only data model, export table as data shared with an
   offline binder, fail-loud policy, scheduler behind a thin interface, tests for every claimed export. More work up
   front; nothing to port later except the backends.

## Decision
Option 3, as implemented in `src/kshim/` and described in [KERNEL_SHIM.md](../architecture/KERNEL_SHIM.md):
- `exports.def` is the single export table (ordinal, name, kind, convention, argument bytes, category, tier, status),
  authored as data, consumed by C++ and by `tools/ngb bind-imports`; tests require ordinals 1..366 exactly once.
- Every guest-visible structure (pool blocks, object bodies, dispatcher headers, strings, kernel data) lives in guest
  memory and is reached through the bounds-checked `GuestMemory`; nothing host-allocated is ever handed to the guest.
- Unimplemented exports are **fatal with name and ordinal** (never a silent 0); memory corruption is reported loudly;
  stubs are documented and traced.
- Threads, waits, timers and DPCs go through `src/kshim/sched_iface.h` only; dispatcher state stays in guest memory and
  the scheduler queries it through `IWaitTarget`.
- Function thunk slots receive call tokens `0xE000 + 4 * ordinal` inside the unmapped NULL guard; data slots the data
  export's address.

## Licensing notes
- All code in `src/kshim/`, `tests/kshim/` and `tools/ngbtool/bind_imports.py` is original, GPL-3.0-or-later. No code
  was copied from xboxrecomp (MIT), ngbrecomp (GPL-3.0-or-later), Cxbx-Reloaded (GPL-2.0-or-later files), xemu
  (GPL-2.0/LGPL-2.1) or nxdk (CC0-1.0 headers). They were read for facts (values, layouts, behaviour), each cited in
  KERNEL_SHIM.md with commit and path; rows in `docs/ATTRIBUTION.md`.
- Export names, ordinals, prototypes and structure layouts are interface facts needed for interoperability; our table
  was written by us and cross-checked against nxdk's CC0 headers, which would permit reuse in any case. This reverses
  RECOMP_PIPELINE.md section 1.2's earlier choice not to reproduce a name table; the legal question is recorded as K1
  for legal-steward (not decided here).
- SHA-1, RC4 and HMAC are implemented from the public specifications (FIPS 180-4, RFC 2104).
- Console key material (`XboxHDKey`, `XboxSignatureKey`, `XboxLANKey`, `XboxEEPROMKey`, `XboxAlternateSignatureKeys`,
  `XePublicKeyData`) is zero-filled. The project never ships, derives or requests keys. Consequence: save signatures
  differ from a console's.

## Consequences
- Good: 205 exports implemented or stubbed and 22 forwarded, all unit-tested on the host under ASan/UBSan; the binder
  lists a title's unimplemented imports offline; leaks, overruns, double frees and handle leaks are reported with tags.
- Bad: 105 exports are TRACE (driver/IRP, interrupts, port I/O, public-key crypto, SEH, IO completion, directory
  objects); the first boot of the real title will hit some of them and fail loudly, by design. File I/O is synchronous.
  Page protection is recorded, not enforced.
- Follow-ups: POSIX/libnx `IVfs` backend and `Diag` sink (switch-platform-engineer); the scheduler adapter for
  `sched_iface.h` (scheduler task); SEH (`RtlUnwind`) with the recompiler; registering MMIO devices from the HLE
  backends; the guest window/alias mapping on Horizon (ADR 0009 B2 question). Open questions K1-K5 in
  KERNEL_SHIM.md section 13.
