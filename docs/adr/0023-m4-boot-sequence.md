# ADR 0023: M4 boot sequence, reserved guest space, per-thread registers, host boot harness

- Status: Accepted (2026-12-15, standing policy)
- Date: 2026-12-15
- Deciders: founder (accepts); proposed by recomp-engineer

## Context
After M3 (ADR 0022) the lifted code links but nothing runs it. ADR 0022 lists the M4 follow-ups: load the XBE into
the guest window and set the lifter's code range, bind the kernel thunks, reserve the guest address range so
kernel-alias and MMIO accesses reach the ADR 0018 fault handler, an SD-card file backend, and per-thread guest
registers. The lifter keeps its whole register block in one thread-local struct (`g_regs`), while our guest
threads are fibers on one host thread (ADR 0014/0017), so without a fix every fiber switch would hand one thread's
registers to the next.

## Decision
1. **One boot sequence** (`src/recomp_rt/rt_boot.cpp`) shared by the Switch NRO and a host harness: reserve the
   guest space, build the kernel shim with the POSIX file backend and the scheduler glue, attach the Xbox devices
   (bus, IRQ sink, 60 Hz vblank), install the MMIO fault handler where the platform has one, load the XBE, set
   `g_xbox_code_lo/hi`, bind the thunk table, start the entry point as the first guest thread
   (`SchedAdapter::start_thread`), run. The first unimplemented kernel service ends the run (the shim's fail-loud
   path parks the thread and requests a stop); the report holds counts and our export names only.
2. **Reserved 4 GiB guest space** (`src/platform/mem/guest_space.*`): a `PROT_NONE` reservation with the RAM window
   at 0 and a second mapping of the same pages at `0x80000000` (the kernel alias), from one anonymous shared-memory
   object. `GuestMemory` can use it as external backing (`KernelConfig::host_window`), so the shim and the lifted
   code see the same bytes. Everything else faults into the ADR 0018 handler. Horizon: not yet (falls back to the
   shim's owned window; MEM-1).
3. **Per-thread registers by save/restore at preemption points**, not a pointer swap: the lifted code addresses
   `g_regs` directly, so the kernel trampoline saves the whole block on the calling fiber's host stack before
   `Kernel::call()` and restores it after (keeping only eax/ecx/edx/esp from the call); the spin hook does the same;
   guest entry from the host (`ngb_rt_enter`: thread starts, DPCs) runs on a fresh block and restores the caller's.
   Cooperative scheduling means kernel calls and spin back edges are the only switch points. Cost: one ~330-byte copy
   each way per kernel call. ADR 0017's `ngb_guest_cur` still carries esp/fs_base/stack for the glue.
4. **POSIX file backend** (`src/kshim/posix_vfs.*`): `IVfs` over open/read/lseek/opendir/statvfs; libnx maps the same
   calls to `sdmc:`, so one backend serves the host and the Switch. D:\ = `<root>/game` is read-only.
5. **Host boot harness** (`tools/host-boot`, ADR 0019 stage B3): `make -C tools/host-boot NGB_GEN_DIR=<abs>`
   compiles the player's lift for the host and links it with our runtime. It refuses an output or lift directory
   inside the repository and refuses to run under `CI`; outputs default to `~/ngb-local/host-boot`. No workflow
   builds it. Its binary and detailed log are game-derived and stay local.

## Consequences
- Good: the same code boots on the Mac and the Switch; per-thread registers need no lifter change; the reserved
  space makes stray and MMIO accesses loud on the host.
- Bad: host-only fault catching until the Horizon guest space and exception entry exist; the fresh x87 control word
  at thread start (0x037F, x86 reset default) is unverified for the Xbox kernel's thread start.
- Follow-ups: Horizon guest space (virtmem reservation + alias) and fault entry; close kshim exports in the order the
  harness reaches them.
