# Raw allocation triage (Lex audit R27, step 1: triage only, no code changed)

Date 2026-12-25, `origin/main` ae0a0870+. Method: `git grep -P` for `malloc/calloc/realloc/free(`, `new T`, `delete` under `src/`
(comments, `= delete`, `pool.free` and string literals filtered by hand). 93 raw hits; 8 are not allocations (messages containing
"new" or "free", a declaration `Pool::free`, an API comment), so 85 real sites in 28 files. No `catch(...)`; `new` never appears
in a signal handler (mmio_fault allocates at init, see E).

## Classes

| Class | Sites | Verdict |
|-------|-------|---------|
| A. Owned by `unique_ptr` already, spelled `.reset(new T(...))` | devices/apu_audio.cpp:32,57; glue/sched_adapter.cpp:105,219; kshim/zpack_vfs.cpp:258; pgraph/host_frames.cpp:721 (private ctor, keep); switch/present/display_stack.cpp:109; recomp_rt/rt_boot.cpp:518,581,651,652,655,764,802,803,885,975,979,1286; switch/boot/main.cpp:241,1084,1085,1098,2598 | Safe to turn into `std::make_unique` (same ownership, exception-safe). Mechanical. Not applied: they are boot code and game-adjacent (identity gate), and most sit in files other PRs still touch. |
| B. Deliberate leak, documented in a comment | recomp_rt/rt_boot.cpp:489 (`Runtime`, stopped fibers may still reference it); switch/boot/main.cpp:570 (`StepJob`, stuck thread), :700 (`GameFrames`) | Keep. The comment states why; a `unique_ptr` would be a use-after-free risk. |
| C. Ownership handed through a C callback context | glue/sched_adapter.cpp:596,655,683 (+ deletes 140,664,670,690,695); kshim/file_io.cpp:1530 (+1538,1543); kshim/zpack_vfs.cpp:653 (+272) | Keep as is; a `unique_ptr` released into the context and re-adopted in the callback is possible but adds nothing the audit asks for. The delete paths were not traced here. |
| D. Opaque C API handles (deko3d shim) | pgraph/dkshim/dkshim.cpp:1624-2016 (14 sites) | Keep: the shim imitates a C API (create/destroy pairs); owned by the caller. D-render's file. |
| E. Arrays | devices/nv2a.cpp:123 (`new uint8_t[]`, member unique_ptr); devices/stub_device.cpp:8 (value-init); pgraph/pgraph_tap.cpp:39,214; pgraph/render_split.cpp:110,114; platform/mem/mmio_fault.cpp:155-167 | `make_unique<T[]>(n)` zero-fills, `new T[n]` does not: not identity-neutral for the large rings (extra page touches at start) and nv2a. Leave; mmio_fault is raw on purpose (init-time, no allocation in the fault handler). |
| F. Fibers and stacks | sched/fiber.cpp (9 sites: `posix_memalign`/`free`, `mmap`, `delete f`) | Keep. Hot path of the scheduler; HOT, one at a time (R20). |
| G. C interop | kshim/guest_mem.cpp:36; switch/backend/audout_sink.cpp:71; switch/diag/diag_guestmem.cpp:199,284; switch/gfx_dk/dk_renderer.cpp:135; switch/present_vk/vk_backend.cpp:110,115; recomp_rt/rt_runtime.cpp:404,448; platform/event_trace.* (:257 `delete s_`, hpp:96) | Keep: libnx / Vulkan / guest memory ownership is C-shaped. `calloc` + `free` for the Vulkan extension list (vk_backend.cpp:110) is a candidate for `std::vector`. |

## Result

- Real defects found: none by this triage, which classifies each site from the grep line and its surrounding comment; it did not trace every error path. A path-by-path ownership check (ASan/LSan runs on the host suites are the cheaper evidence) is still open. The deliberate leaks are documented in comments.
- Worth doing later, as one identity-gated PR each (not now): class A to `make_unique` (about 25 lines, boot files); `vk_backend.cpp` extension list to `std::vector`.
- Not worth doing: B, C, D, F.
- Method to re-run: the `git grep -P` above, then diff the file list against this table.
