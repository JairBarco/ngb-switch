# RC12 — Runtime Stability, Audio Fidelity, Streaming and Adaptive 30–60 FPS

**Implementation specification for the next release**  
**Baseline:** rc11b, as described in TECH-OVERVIEW.md (2026-12-23)  
**Scope:** All work previously proposed for rc11c, rc11d, rc12 and rc13 is consolidated into RC12. There is no separate experimental-release roadmap.

> This document is a technical action plan, not a claim that the current implementation has been profiled or that a performance guarantee has already been achieved. All thresholds below are proposed engineering targets. Correctness and stability must be confirmed on the physical console before release.

## 1. Release objective and non-negotiable requirements

RC12 must address the causes of the current stalls rather than conceal them with aggressive visual degradation or overclocking. The target is a responsive, full-speed runtime with an adaptive **30–60 FPS gameplay range**: aim for 60 FPS whenever the real workload permits; sustain at least 30 FPS under demanding supported workloads; eliminate visible freezes and pathological frame pacing during transitions, combat and loading.

The target is not a permanent 30 FPS cap, nor an obligation to render 60 FPS everywhere regardless of cost. FPS is an output-performance measurement, not permission to slow gameplay. A 60 Hz display can present a new frame at every refresh or every second refresh; intermediate average FPS are possible through mixed intervals, but those intervals introduce uneven cadence. The scheduler must manage that trade-off rather than oscillate unpredictably. Do not promise uniform 40–50 FPS presentation on a fixed 60 Hz panel without verified refresh-rate support.

### Required outcomes

- Original gameplay timing, animation, physics, input handling, AI and device semantics remain correct.
- Gameplay simulation advances at the intended rate independently of the delivered frame rate wherever the original guest semantics permit.
- Adaptive rendering can transition between 30 and 60 FPS, prioritizing 60 when sustainable and an evenly paced 30 under pressure.
- No unexplained 1–2 FPS freezes, 50-second stalls, repeated long waits, or recurring scene-transition hitching.
- Audio is faithful, intelligible, free from crackling, repeated fragments, excess clipping, and unstable pitch during normal gameplay.
- Audio, FMV playback and video presentation do not introduce independent clock drift or starvation.
- Runtime remains functional and acceptably performant at normal supported console frequencies. Overclocking is optional, never a prerequisite.
- All originally planned RC13 optimizations are included: CPU hot-path optimization, NEON/SIMD, draw submission improvements, shadow/alpha/effect performance, and a deko3d backend path when it provides a meaningful improvement and preserves correctness.
- No separate benchmark campaign or future version is required. Instrumentation, short targeted checks, and on-console acceptance tests are integrated into RC12 implementation rather than treated as independent milestones.

**Important:** A strict absolute minimum FPS cannot be guaranteed from an architectural document alone. The acceptance gates at the end define what must be demonstrated. Where an unavoidable actual loading screen exists, measure load completion and responsiveness separately; do not make a frozen image appear to be a successful 30 FPS workload by counting duplicated presents.

## 2. Baseline diagnosis

The rc11b overview reports:

| Observation | Interpretation |
|---|---|
| Chapter-title slowdown lasting approximately 50 seconds, around 5 FPS / 12% game speed | Severe loss of guest progress; investigate the scheduler, timers, waits, I/O and GPU command delivery first. |
| During that episode: renderer CPU ~0.9 ms, GPU ~2 ms | The measured renderer is not busy enough to explain the entire slowdown. This does not prove that the entire CPU is idle. |
| Combat GPU execution ~11–14 ms at an observed 614 MHz | Very little GPU headroom at 60 FPS; but a GPU time of 11–14 ms alone does not explain a collapse to 1–2 FPS. |
| Frequent shadow/effect draw calls | Potential CPU submission, fragment overdraw, blending, synchronization and memory-bandwidth bottlenecks. |
| Audio underruns reported near zero after fixes, yet distortion persists | Timing is one candidate, but decode, voice processing, filtering, gain, resampling, clipping and measurement visibility must also be investigated. |
| 878 prewarm pipeline recipes and a seeded driver cache | Most known pipeline creation stalls have been addressed, but unseen combinations, driver lock contention and first-use uploads remain candidates. |
| Render split previously disabled itself during heavy scenes | A fallback triggered by misleading metrics can destroy concurrency exactly when it is needed. |
| Present cadence alternates one and three refreshes | 30 FPS average with poor perceptual smoothness; potential double-throttling or missed deadlines. |
| Requested 921.6 MHz; observed 614.4 MHz | On Mariko, this is consistent with the normal handheld protection policy documented by sys-clk if that module is active. Verify rather than repeatedly overriding clock caps. |
| Mac slowdown harness imperfectly models Switch GPU | Physical console telemetry is the authoritative evidence for RC12 acceptance. |

### Priority order within one release

1. **P0 — Runtime and timing:** stop unexplained guest/pusher stalls and correct clock semantics.
2. **P0 — Audio:** independently verify fidelity, real-time scheduling, and output continuity.
3. **P0 — Streaming:** remove synchronous asset preparation/upload from the critical path wherever safe.
4. **P0 — Frame pacing:** preserve full-speed simulation while adaptively rendering 30–60 FPS.
5. **P1 — Graphics:** reduce avoidable work, submission overhead, and GPU synchronization; implement a deko3d backend path and select it only when console evidence supports it.
6. **P1 — CPU:** optimize original runtime code and hot paths using measured event counters and existing PGO infrastructure.
7. **P0 — Integrated acceptance:** verify the complete RC12 build on physical hardware.

These priorities define dependency order, not multiple releases. Independent subsystem work can proceed concurrently, but merge changes behind isolated flags or interfaces to preserve bisectability.

## 3. P0 — Find and eliminate guest/runtime stalls

### 3.1 Replace coarse diagnostic aggregation with event-level tracing

Keep the existing periodic PIPELINES, HITCHES, SPLIT, PUSHER, IO, AUDIO, APU_VOICES, GAME_SPEED, GFRAME_VBL, UNDER30, RENDER_PHASES and clock telemetry. Add low-overhead per-event tracing with a shared monotonic host timebase.

Use a bounded, preallocated circular trace buffer (prefer per-thread buffers or another bounded nonblocking mechanism); no file writes, formatting, heap allocation or global logging locks in critical threads. Export only after a trigger or via the existing overlay. Record counters and metadata, not content.

Record start/end or wait/signal events for:

- Guest thread running, ready, blocked, sleeping, wake and dispatch timestamps.
- Kernel waits, scheduler event notifications, object type, wait reason, owner/signaler, timeout, completion status, and blocked guest address if available.
- Guest program-counter or symbolized runtime location for long stalls; avoid per-instruction logging.
- MMIO/device transactions, FIFO GET/PUT progress, queue backlog, interrupts and wakeups.
- I/O submission, cache lookup, storage read, decompression, copy, request completion, and time until the guest can resume.
- Renderer: parse, resource preparation, upload, wait, command record, queue submission, GPU timestamps and present.
- Audio: producer progress, ring fill, hardware queue depth, missed deadlines, clipping, duplicated frames, and underrun duration.
- Clock request, effective measurement, governor/profile, and the timestamp of each sample.

Trigger a snapshot when guest or pusher progress stops abnormally during active gameplay, a new frame misses two refresh intervals, or audio underruns occur. A 100 ms stall watchdog is appropriate for diagnostic capture; it must not fake a completion or modify gameplay semantics. Retain several seconds before and after the trigger.

Example event schema:

```text
STALL_EVENT:
  host_monotonic_ns
  guest_thread_id
  guest_pc_or_runtime_symbol
  state: RUNNING | READY | BLOCKED | SLEEPING
  wait_object_type, wait_object_id, wait_owner_or_signaler
  requested_timeout, computed_deadline, actual_wait_ns, completion_status
  fifo_get, fifo_put, pending_interrupts
  io_queue_depth, decompression_queue_depth, upload_queue_depth
  gpu_wait_reason, renderer_queue_depth
  audio_ring_fill_frames, audio_hardware_queue_depth
  scheduler_wake_latency_ns
```

A stall must have a root-cause classification: execution, scheduler starvation, guest wait, device synchronization, storage, decode, upload, pipeline creation, present wait, or unknown. Unknown remains a failure to investigate, not an accepted optimization result.

### 3.2 Kernel shim and scheduler audit

Audit src/kshim, src/sched and src/devices together.

- Validate relative and absolute timeout conversions, signedness, overflow, integer width, timer granularity, rounding, wraparound, and monotonic versus wall-clock domains against the relevant guest API contract.
- Verify zero-duration waits, indefinite waits, reset semantics, wake ordering, auto/manual-reset events, wait status, semaphore accounting, and interruption paths.
- Verify asynchronous file completion is signaled exactly once, with the right byte count and status. Errors must not become unbounded retries.
- Check every long wait for a corresponding completion/signal and identify why the signal is late.
- Replace host CPU-burning polling loops with guest-semantics-preserving condition/event waits where possible; preserve legitimate observable hardware behavior.
- Ensure guest, pusher, renderer, audio, I/O and shader workers cannot starve each other. Use measured per-thread CPU execution and wake latency to choose priorities and affinity, respecting Horizon's available core masks and priorities. Do not pin all heavy workers to a single core.
- Do not hold a scheduler/MMIO/global memory lock while performing disk I/O, decompression, GPU waits, potentially expensive allocation, or pipeline creation.
- Verify resource lifetime and memory visibility across device, renderer and guest threads. Use correct acquire/release or explicit synchronization, not unsynchronized guest-memory reads.
- Inspect device waits, lost notifications, guest FIFO and interrupt delivery. Preserve genuine guest-visible GPU ordering; never simply return a fabricated completion to make the frame faster.
- Diagnose the chapter-title block with captured dependency data. If a timeout or event is responsible, fix its implementation and add a focused regression check.

### 3.3 Render split

Keep split rendering enabled during normal operation. Remove heuristics that misclassify GPU-bound work as a reason to disable the split.

- Track parser, recording and GPU queues separately.
- Use bounded queues and backpressure; allow guest progress until it encounters a genuine dependency or capacity limit.
- Avoid full-pipeline flushes for unrelated work.
- Preserve ordering and resource lifetime across command buffers.
- Use a fallback only for an identified correctness/safety failure, never merely a heavy scene. Record the fallback reason and recovery state.

## 4. P0 — Audio fidelity and real-time output

### 4.1 Isolate the source of distortion

Capture short, local diagnostic samples or checksums from each stage using appropriate test signals. Use generated test fixtures for automated validation; do not distribute game audio.

1. ADPCM/PCM decode output.
2. Per-voice pitch/filter/envelope output.
3. HRTF/3D processing and effects output.
4. Final mixed floating-point or wide-integer output.
5. Output resampler.
6. PCM written to the Switch output queue.

If clean PCM becomes corrupted at a given boundary, fix that stage. If all internal output remains clean while the physical speakers crackle, focus on the device queue, data lifetime and output timing.

### 4.2 Codec and voice correctness

Xbox-format ADPCM must be validated independently from generic IMA ADPCM. Technical references distinguish Xbox's 64-sample block behavior from variants commonly producing 65 samples. Verify against known test vectors and an independent compatible decoder (for example FFmpeg used offline), not just listening.

Verify:

- Sample count, compressed block alignment, predictor, step index, nibble order, saturation and stereo interleaving.
- State transitions and sample/loop boundaries; do not carry invalid decoder state across voices or reset valid state prematurely.
- Resampling source-rate/pitch semantics and fractional phase continuity.
- Exact signedness and normalization for PCM formats.
- Envelope and voice termination timing, silence handling, and notification semantics.
- Wide accumulator or float mix; measure peak, RMS, DC offset, non-finite samples, saturation/clipping and per-voice gains before final quantization.
- Correct channel routing and downmix coefficients.

Add independent switches for HRTF, 3D filters, room reverb, attenuation and adaptive resampling, solely to isolate the faulty processing stage. The xemu #2343 discussion reports an audio-volume issue in which disabling HRTF restores sound-effect level; it is a useful diagnostic lead, not proof of the same defect here. Do not ship with spatialization disabled merely to hide a correctness problem unless explicitly documented as a fallback.

### 4.3 Real-time producer/consumer architecture

The historical APU emulates specialized hardware functions; simply running its mixer on a new thread is insufficient if that thread shares blocking dependencies with guest execution, I/O, GPU, or shader compilation.

```text
Guest control commands ───> bounded voice/control queue ───┐
                                                          ├─> APU mixer ─> output PCM ring ─> Switch device
Audio I/O worker ─────────> preloaded source PCM/ADPCM ────┘
                              (safe ownership/lifetime)
```

- Preallocate mixer state, voice buffers, decoder scratch, and output buffers.
- Avoid disk reads, decompression requiring unpredictable time, or blocking global locks on the real-time mixer/output paths.
- Use a bounded SPSC queue only where there is exactly one producer and one consumer; otherwise use an appropriate safe bounded queue.
- Preload short frequently used source data and stream long audio through I/O workers with sufficient lookahead.
- Transfer guest voice updates through ordered snapshots or commands with correct synchronization and notification timing.
- Preserve rc11b's non-stalling voice-termination processing while proving that guest-visible acknowledgement and interrupt semantics remain correct.
- Give the mixer an appropriate real-time scheduling priority without starving the guest or OS.
- Use libnx's asynchronous buffer submission and recycle output buffers only after release/completion. Verify alignment, size, data size, lifetime and output format. Do not invoke a blocking play-and-wait path on the producer.

### 4.4 Practical output defaults and underrun recovery

| Parameter | Proposed initial configuration |
|---|---|
| Output sample rate | 48 kHz, as supported by audout |
| Output | Stereo signed PCM16; higher internal mix precision |
| Mixer/output block | 256–512 frames (approximately 5.3–10.7 ms at 48 kHz) |
| Target buffered audio | Initially 40–80 ms, then choose the lowest stable value during integrated console checks |
| Nominal ratio | Derived from actual input and output sample clocks |
| Adaptive correction | Small, smooth, bounded correction for clock drift only |
| Recovery | Short fade toward silence on prolonged underrun; smooth re-entry when valid samples return |

At 48 kHz stereo PCM16, 60 ms is about 11.5 KB. Latency, not memory, is the main cost. Do not increase the queue indefinitely to mask scheduling failures. Measure software ring and hardware queued latency together.

Keep the existing high-quality sinc path where affordable; optimize hot resampling kernels later in the same RC12 cycle. Linear interpolation is a useful diagnostic/fallback but should not be the default quality fix.

Replace repeated-last-buffer recovery with a short, controlled fade when starvation persists. Track total missing, repeated and synthesized samples, not merely underrun event count. Audible repeated fragments can exist even when the underrun counter looks small.

### 4.5 Clock drift and FMV audio

Keep voice pitch, source sample rate, hardware sample rate, drift correction and gameplay speed separate. The PI controller must be bounded, slew-limited and protected against integrator wind-up. Freeze or reset correction state after discontinuities or prolonged stalls as appropriate; never use rate control to compensate for a major gameplay slowdown.

For prerendered video, use media timestamps and a single presentation clock with an explicit audio/video synchronization policy. Maintain a small prepared frame queue, prioritize audio continuity, and if decoding falls behind, present/drop only visual frames when this is safe and supported by the media pipeline (never skip required simulation or device side effects). Do not fix A/V sync by repeatedly replaying audio.

## 5. P0 — Asset streaming and transition latency

### 5.1 Treat Zpack as a possible source of stalls, not an assumed culprit

Keeping installation size small does not automatically make runtime streaming efficient. Random access to compressed and reference-linked blocks can amplify read, decompression and copy work.

Without a separate benchmark project, add runtime counters and make RC12 packaging support a selectively uncompressed or independently compressed storage mode for latency-sensitive data. Use the existing source data locally; preserve byte identity after decoding.

- Record requested bytes vs bytes physically read/decompressed, cache hit rate, reference-chain depth, decompression time and time blocked on the request.
- Prefer independent frames for random-access ranges. Avoid deep or serial reference dependencies on the critical path.
- Use reasonable independent block sizes such as 64–256 KiB as starting candidates, then select based on actual request sizes and access locality. Do not declare one fixed block size optimal for all data.
- Use raw/bypass storage for already-compressed or latency-critical content when runtime compression provides little benefit.
- Preallocate per-worker Zstd contexts and scratch memory where valid; avoid repeated decoder initialization and unnecessary temporary copies.
- Consolidate reads, maintain useful read-ahead, and avoid repeated file-open/seek metadata overhead.
- Compare cold and warm cache behavior in the same integrated scene-transition smoke route. This is a short required validation, not a new benchmarking phase.

### 5.2 End-to-end prefetching

Extend NGB_IO_SCENE so that "prefetched" means a resource is actually usable, not merely read from storage.

```text
Demand observation / predictive prefetch
        ↓
Priority I/O queue
        ↓
Read compressed blocks
        ↓
Decode / resolve dependencies
        ↓
Validate and cache decoded ranges
        ↓
CPU resource preparation / format handling
        ↓
Staging allocation and bounded GPU upload
        ↓
Completion fence / residency / ready resource
        ↓
Safe use by guest and renderer
```

Use observed access patterns to prioritize likely next-scene and shared working-set data. Do not modify the original level content or substitute gameplay objects to create the illusion of smooth loading.

- Maintain request states and precise readiness: queued, reading, decoding, CPU-ready, uploading, GPU-ready, failed.
- Coalesce duplicate requests; demand requests outrank speculative prefetch.
- Give audio streaming and imminent required data priority over speculative work.
- Use resource budgets and backpressure. Queue lengths must stay bounded even when the user repeatedly changes direction or triggers different transitions.
- Keep shared and frequently reused resources resident when possible. Protect the current working set from eviction by FMVs or speculative prefetched content.
- Size caches using the actual application memory budget, including guest memory, staging, command buffers, pipelines, audio and OS requirements; avoid constant eviction thrashing.
- Resource eviction/free must be deferred until all consumers and GPU references finish.
- Preload priority assets before transitions; do not implement fake ready flags or violate resource dependencies.
- For synchronous guest reads, a prefetch hit must satisfy actual completion semantics without additional avoidable processing. Preserve correct missed-prefetch behavior instead of pretending missing assets are present.

### 5.3 GPU upload policy

Move preparation and uploads away from the render-critical path where the backend permits.

- Reuse persistent mapped/staging allocations and ring suballocations; reclaim by completion fences.
- Batch small copies and defer nonurgent transfers according to per-frame slack.
- Coordinate upload completion with the first consumer rather than blocking the whole queue or device.
- Use proper barriers, access scopes, layout transitions where applicable, and resource visibility.
- If the hardware/driver exposes no useful independent transfer queue, keep the same scheduling policy using a carefully managed existing queue; do not assume true parallel DMA.
- Rapidly diagnose staging exhaustion, readbacks, cache invalidation, resource conversion, and host synchronization.

## 6. P0 — Adaptive 30–60 FPS, full-speed simulation and presentation

### 6.1 Separate timing domains

Model simulation/device time, host monotonic time, vblank/presentation and audio sample clocks explicitly. Preserve guest-observable semantics.

The rc11b game-speed controller reportedly switches between 60 and 30 ticks with a backoff policy. Audit this logic before using it as a performance solution. Lower render refresh must not automatically lower simulation speed or alter timers.

A 60 Hz simulation cadence is an **intended design target only if it matches the original timing contract**. If the guest tightly couples logic to device presents, first verify and preserve that behavior rather than inserting naive fixed-timestep logic or dropping arbitrary guest commands.

- Maintain one authoritative presentation scheduler. Avoid double-waiting on guest vblank and host pacing.
- Compute deadlines using monotonic timestamps and real refresh cadence; avoid sleep-based accumulated drift.
- Measure newly completed/presented frames separately from repeated/duplicated frames.
- In normal gameplay, deliver the next unique frame no later than two display refreshes where workload permits.
- Do not count duplicate frames as genuine visual progress.
- Keep intentional loading and FMV timing separate from active combat/interactive FPS.
- Preserve input latency, animation cadence, AI, physics, collision and guest device side effects when reducing rendered frame rate.

### 6.2 Adaptive quality controller

Target 60 FPS first, a continuous 30–60 FPS throughput range where feasible, and a stable 30 FPS floor when 60 cannot be sustained. Prefer evenly paced intervals during sustained pressure rather than a chaotic alternating pattern.

| Target | Frame interval on 60 Hz | Interpretation |
|---|---:|---|
| 60 FPS | 16.67 ms | One refresh per new frame |
| 30 FPS | 33.33 ms | Two refreshes per new frame |
| 40–50 FPS average | Mixed 16.67 and 33.33 ms | Feasible throughput, but mixed intervals may cause judder |
| Below 30 FPS | More than two refreshes | Treat sustained active-gameplay cases as failure to diagnose |

Do not force a global quality downgrade simply because one frame was late. Feed a controller with recent CPU critical-path duration, GPU execution, wait reasons, upload/decode backlog, and presentation misses. Parallel work can overlap; do not blindly add CPU and GPU durations or treat all idle time as spare compute.

Use a prioritized quality ladder:

1. Defer speculative background work when frame deadlines are threatened.
2. Reduce the cost of optional shadow quality (resolution, filtering, update strategy) only where verified visually and semantically safe.
3. Adjust dynamic resolution gradually, with independent upper/lower thresholds and hysteresis.
4. Adjust optional postprocessing, upscale/sharpen costs and cosmetic effects quality without deleting required gameplay effects.
5. If the workload still cannot deliver 60, schedule a stable two-refresh cadence. Recover toward 60 after sustained headroom rather than alternating every frame.

The controller should not change gameplay logic, enemy count, input frequency, required visual information, collision, or device notification semantics. Do not skip required rendering side effects or silently disable important effects merely to hit a number.

Suggested policy:

```text
If a deadline is threatened:
    Identify the critical-path category.
    If background contention is the cause: reduce optional worker activity.
    If GPU-bound: apply one safe quality step with hysteresis.
    If CPU/IO/device-wait bound: correct or remove that bottleneck;
                          resolution scaling is not the primary remedy.
    If 60 is temporarily unsustainable: schedule two-refresh presentation.
When sustained headroom returns:
    Recover quality and target cadence conservatively.
    Do not rapidly toggle modes or produce repeated 1/3-refresh patterns.
```

Keep thresholds configurable and use physical console feedback. No claim is made that any quality ladder can guarantee 30 FPS against an unresolved multi-second deadlock.

## 7. P1 — Graphics performance and deko3d (all in RC12)

### 7.1 Preserve the existing useful renderer work

Keep the NV2A command translator, correctness tests, vertex-program path, combiner shader semantics, shader recipe coverage, dynamic-resolution controls, and backend-independent state definitions. Do not replace working functionality simply because another graphics API exists.

Continue using hybrid specialized/uber pipelines: render with a semantically equivalent fallback while new specialized variants compile; prioritize on-demand pipelines and avoid unnecessary shader variant explosion.

- Keep canonical pipeline keys stable and include only state that truly changes compilation.
- Track pipeline creation/cache misses, fallback draw time, compilation CPU cost and cache lock wait.
- Restrict background compilation during combat/streaming/audio pressure.
- Ensure correct Vulkan pipeline-cache synchronization; use separate worker cache instances with safe merge if justified by lock contention and API constraints.
- Validate driver UUID and cache compatibility. Seeds are acceleration hints, not required for correctness.
- Separate game-derived local inputs from distributable original runtime code, following the existing project policy.

### 7.2 Remove unnecessary GPU serialization

Audit vkDeviceWaitIdle, vkQueueWaitIdle, vkWaitForFences, vkAcquireNextImageKHR, pipeline creation, readbacks and synchronous upload paths. Some waits are necessary and must be preserved; replace global idle waits with precise per-resource or per-frame dependencies where safe.

- Maintain a small bounded number of frames in flight tuned for throughput and latency.
- Avoid redundant command-buffer resets, descriptors, state rebinding and allocation.
- Reuse transient arenas; defer destruction with GPU completion tracking.
- Use minimal correct barrier scopes rather than broad unconditional stalls.
- Group compatible draws or cache translated state/descriptors without reordering dependent operations.
- Monitor queue submission time, GPU idle bubbles, buffer exhaustion and resource hazard waits.

### 7.3 Shadows, alpha blending, transparency and draw submission

The observed draw rate and reported combat spikes make this a meaningful RC12 optimization area even after transition stalls are fixed.

- Count draw calls, state changes, pipeline switches, uploads and render passes per frame, with shadow and effect categories.
- Cache stable translated state and geometry/vertex metadata where safely invalidated.
- Reduce redundant state changes and submissions; batch compatible work without changing blending, depth, ordering or guest-visible effects.
- Use sensible shadow target budgets, reuse valid resources, and avoid unnecessary shadow pass work. Quality reduction must be visually acceptable and reversible.
- Optimize alpha/transparent passes and overdraw without changing compositing correctness; selectively reduce the cost of optional effects rather than removing them.
- Use compatible GPU formats, avoid redundant format conversions and copies, and keep texture upload paths efficient.
- Distinguish fragment-bound work from CPU submission-bound or memory-bandwidth-bound work before applying resolution changes.
- Maintain texture filtering, bump mapping, shadow and color-channel correctness. Preserve existing fixes; investigate the reported character-rendering anomaly through frame captures rather than introducing unrelated hacks.
- Use optional FSR only when the actual render-scale savings exceed upscale cost. Native scale and simplified upscaling must remain available when the workload dictates.

### 7.4 Implement a deko3d backend path within RC12

**Decision:** deko3d is a real RC12 work item, not deferred to RC13. Its native Tegra-specific design is promising, but neither a performance improvement nor feature parity can be assumed without execution on the console. Do not conduct a large independent benchmark campaign; build and integrate the alternative backend and use the same short integrated acceptance routes to decide which backend ships as the default.

Architecture:

```text
Guest GPU command translation / device semantics
                      ↓
Backend-independent render IR / resource lifecycle
                      ↓
             Renderer abstraction
              ├── NXVK backend (existing fallback)
              └── deko3d backend (Switch-native implementation)
```

Keep shared correctness-critical decoding in one place. Backend interface should cover:

- Resource creation, memory allocation/suballocation, uploads, resource lifetime and residency.
- Shader modules, pipeline/state keys, render targets, textures, samplers and descriptors/bindings.
- Draw and dispatch recording, barriers/dependencies, synchronization, frame submission and presentation.
- Equivalent render-target/texture format handling, depth/stencil, blending, fixed-function combiner semantics, vertex-program output and all existing visual features.
- Backend diagnostic counters and identical high-level capture semantics.

deko3d work:

1. Abstract backend-dependent allocation, shader creation, render-target/state management and command recording from the existing translator.
2. Implement native resource and staging allocation with correct alignment, memory/cache visibility and GPU completion lifetime.
3. Implement native command recording, queue submission, presentation and dependency tracking; do not force global waits on texture uploads or state changes.
4. Build a supported shader compilation workflow targeting deko3d-compatible shader binaries; Vulkan driver cache blobs and SPIR-V are not automatically interchangeable with native deko3d shaders.
5. Preserve specialized/fallback shader strategy if technically appropriate; establish separate compatible cache formats and version keys for each backend.
6. Port the complete required graphics feature set, including combiner behavior, vertex programs, texture sampling/format correctness, depth, blending, bump mapping, shadows and FMV composition.
7. Integrate both backends into the same overlay, telemetry and acceptance routes. Provide a backend switch and safe fallback on startup.
8. Select deko3d as default only if physical console results show a material reduction in critical-path/render pressure and fewer misses without correctness regressions. Use NXVK if the native path is incomplete, slower, or incorrect. A native backend that cannot render correctly is not a performance improvement.

The backend implementation belongs in this release; the default selection is evidence-based. If neither backend meets the 30 FPS floor, identify the remaining bottleneck rather than falsely claiming the requirement is met.

## 8. P1 — CPU and SIMD optimization (former RC13, now RC12)

The static x86-to-AArch64 approach and existing PGO infrastructure should be retained. Use existing profiles, lightweight event counters and the identified hotspot paths rather than performing speculative broad rewrites.

- Extend PGO coverage with representative loading, combat, transitions and FMV runtime activity when those paths are available. Keep pinned compiler/profile versions and reproducibility.
- Inspect the hot guest-memory access and dispatch paths. Hoist redundant checks only where correctness can be proven; retain bounds, pointer validation, MMIO semantics and thread safety.
- Optimize address translation, frequently used kernel shim paths and lookup structures; reduce repeated hashing, heap allocation, copies and normalization work.
- Keep a clear distinction between ordinary guest memory and MMIO/device accesses.
- Optimize original CPU-side texture conversion, swizzling/unswizzling, copies, audio mixing/resampling and movie-decoder kernels using AArch64 NEON/SIMD where bit-precision or documented tolerances and alignment permit.
- Use scalar reference paths and flags-off identity tests. Avoid unsafe fast-math or changing required numerical behavior merely to improve throughput.
- Use per-thread scratch pools/arenas for short-lived allocations and avoid allocator contention.
- Avoid creating or waking large numbers of workers during streaming spikes. Bound worker concurrency based on available cores, critical thread wake latency and queue pressure.
- Prefer batching and contiguous working sets, reducing memory traffic and avoiding cache-unfriendly unnecessary copies.
- Do not assume a faster CPU clock fixes a synchronization problem. CPU work must be useful work, not repeated polling or avoidable retranslation.

## 9. P1 — Clock management and operating profiles

Fix the OC_SAMPLE timestamp and sample the effective frequencies at meaningful points during real workloads. Record requested and actual frequency, handheld/docked profile, governor state, power mode and temperature if available through the supported telemetry.

The documented upstream sys-clk policy limits handheld Mariko GPU requests to approximately 614 MHz for battery protection. The observed 614.4 MHz is consistent with that possibility if sys-clk is active. Confirm the responsible policy; a requested frequency is not proof of the effective clock.

- Avoid conflicting clock controllers or continually rewriting a capped frequency.
- Respect system protections and normal supported operating limits.
- Maintain usable normal-frequency profiles; optional higher-clock profiles are additive.
- Verify launch, suspend, resume, dock/undock, quit, and restoration behavior.
- Do not infer the GPU is throttling thermally from one temperature/frequency sample.
- Prefer better resource scheduling, rendering efficiency and quality adaptation over aggressive clock settings.

## 10. Integrated RC12 implementation plan

All work lands in the **same release**. Use isolated feature flags/interfaces internally so failures can be located quickly, but do not require additional public RCs.

| Workstream | Required output | Dependency |
|---|---|---|
| Runtime / scheduler | On-demand event trace; no unexplained wait stalls; correct clocks/events | First, supports all others |
| Audio | Independent decode/mix validation, nonblocking producer, stable output queue and recovery | Runtime telemetry |
| Streaming | Priority I/O; cache/buffer ownership; ready-state tracking; safe upload; selective compression path | Runtime telemetry and resource lifecycle |
| Presentation | Full-speed simulation contract; single pacer; adaptive quality and 30–60 FPS | Runtime/timing and renderer |
| NXVK + deko3d | Shared backend interface; native renderer path; safe existing fallback; correct rendering | Renderer resource lifecycle |
| CPU/GPU optimization | NEON, hot-path/PGO, reduced overhead, shadow/alpha optimization | Identified hot paths, backend interfaces |
| Release integration | Unified diagnostics, regression checks, short console acceptance route and signed-off release behavior | All workstreams |

### Required integration discipline

- Keep known rc11b corrections for audio voice traps, texture color decoding, split restart, and safety checks.
- Review lock ordering and resource lifetimes whenever a worker/queue is introduced.
- Keep original runtime code changes reviewable and isolated. Do not commit generated game-derived source, disc contents, keys, or copyrighted assets.
- Preserve error visibility. Unsupported operations should fail diagnostically, not silently report successful work.
- Do not merge a backend or timing optimization merely because average FPS rises if it changes visual correctness, responsiveness, simulation speed, or audio fidelity.

## 11. Definition of done — integrated acceptance, not a separate benchmarking program

There is no time for an exhaustive performance study. There **must** still be evidence that RC12 resolves the reported failure modes. Reuse existing CI, flags-off identity checks, smoke routes, TSan, pipeline pin checks and stability checks. Run short, focused tests during each integration and a final physical-console acceptance session using the same trace infrastructure.

### Minimum required routes

1. Boot and chapter-title/loading transition previously exhibiting the long stall.
2. Cold and warm transition between playable areas, including a transition into active combat.
3. Representative heavy gameplay with multiple actors and visual effects.
4. Prerendered video, followed by gameplay and an audio-heavy scene.
5. Suspend/resume, quit/relaunch, and (where practical) handheld/docked state transitions.
6. Sustained mixed gameplay to catch growing queues, memory leaks, cache thrashing, or clock drift. Aim for the existing planned 60-minute soak when possible; a short smoke is not evidence of equivalent long-session stability.

### RC12 target metrics

| Metric | Proposed release target |
|---|---|
| Interactive simulation rate | Original intended rate / approximately 100% real time; no artificial slowdown caused by presentation mode |
| New rendered frame interval | Target 16.67 ms, with a paced 33.33 ms floor for supported active-gameplay workload |
| Adaptive range | 30–60 delivered unique FPS; stable behavior when switching cadence |
| 1% lows / frame-time tail | Aim for >=30 FPS 1% low in representative active gameplay; explicitly report and investigate exceptions |
| Severe hitches | Zero unexplained active-gameplay stalls >100 ms; no recurrent >50 ms hitches |
| Chapter-title stall | Eliminate the abnormal ~50-second slowdown; genuine load times measured separately |
| Transition | No unexplained 1–2 FPS intervals during interactive progression; resource readiness reported |
| Audio | Zero audible underruns/repeated fragments or obvious clipping in tested gameplay; accurate decode reference checks |
| A/V sync | No accumulating desynchronization or repeated audio during tested video playback |
| Pipelines | No avoidable synchronous gameplay pipeline-creation waits |
| Resources | No unbounded queue growth, repeatable leaks, or constant eviction thrashing |
| Graphics | Feature parity and no new known visual regressions before enabling a new default backend |
| Clocks | Effective telemetry valid; normal supported operation and clock restoration on exit |

Interpret FPS using measured unique frame timestamps, not only rolling averages, duplicated frames, or CPU-side submit rates. Report P50/P95/P99 frame times, worst hitch, count of intervals longer than 33.33 ms, simulation rate, and correlated stall causes. A 30 FPS average can hide alternating 16.67 and 50 ms intervals; this pattern is not acceptable as stable pacing.

If there is no hardware evidence for an absolute minimum, do not claim that it is guaranteed. If a gate is missed, mark the failing subsystem and actual measured result instead of declaring the release stable. The goal is to deliver the best smooth 30–60 FPS experience, not to hide misses with misleading counters or player-facing claims.

## 12. Technical references and relevant developer discussions

The following sources informed the architecture review. Reported issues are useful leads; they do not prove identical root causes in RC12.

### Audio and device timing

- xemu issue #2343 — combat sound level / HRTF diagnostic: https://github.com/xemu-project/xemu/issues/2343
- xemu issue #1724 — prerendered video stutter and audio desynchronization: https://github.com/xemu-project/xemu/issues/1724
- xemu issue #2072 — crackling and potential performance-related underrun: https://github.com/xemu-project/xemu/issues/2072
- Xbox ADPCM sample count issue #76: https://github.com/JayFoxRox/xbox-tools/issues/76
- FFmpeg ADPCM format distinctions: https://github.com/FFmpeg/FFmpeg/blob/master/libavcodec/utils.c
- XboxDev nxdk audio API discussion: https://github.com/XboxDev/nxdk/issues/20
- libnx audio output service: https://switchbrew.github.io/libnx/audout_8h.html
- PortAudio real-time callback guidance: https://github.com/PortAudio/portaudio/wiki/Tips_Callbacks
- bsnes dynamic audio rate control: https://bsnes.org/articles/dynamic-rate-control
- Adaptive resampling technical paper: https://kokkinizita.linuxaudio.org/papers/adapt-resamp.pdf

### Streaming, graphics and performance

- Zstd independent seekable frames: https://github.com/meta/zstd/blob/dev/contrib/seekable_format/README.md
- Khronos synchronization and streaming guidance: https://github.com/KhronosGroup/Vulkan-Tutorial/blob/main/en/Building_a_Simple_Engine/Advanced_Topics/Synchronization_and_Streaming.adoc
- Khronos CPU/GPU synchronization and wait-idle sample: https://docs.vulkan.org/samples/latest/samples/performance/wait_idle/README.html
- Khronos pipeline caching: https://docs.vulkan.org/samples/latest/samples/performance/pipeline_cache/README.html
- Khronos pipeline barrier guidance: https://docs.vulkan.org/samples/latest/samples/performance/pipeline_barriers/README.html
- Dolphin hybrid ubershader performance guidance: https://dolphin-emu.org/docs/guides/performance-guide/
- xemu issue #453 — performance degradation in transparency/effects: https://github.com/xemu-project/xemu/issues/453
- deko3d native Switch graphics API: https://github.com/devkitPro/deko3d
- NXVK current alternative Vulkan driver: https://github.com/PalindromicBreadLoaf/nxvk
- Examples of alternative backend work on Switch homebrew: https://github.com/nx-mod/haloce-nx/blob/switch/port/switch/DEKO3D.md

### Frame pacing and clocks

- Fixed-timestep design principles: https://new.gafferongames.com/post/fix_your_timestep/
- Android Game Development frame pacing documentation (general design reference, not a Switch dependency): https://developer.android.com/games/sdk/frame-pacing/
- sys-clk profile caps, including Mariko handheld behavior: https://github.com/retronx-team/sys-clk/blob/develop/README.md

---

**Final directive:** RC12 is a complete runtime improvement release. Do not postpone the former RC13 work. Fix causes of lost guest progress, preserve audio fidelity, stream resources ahead of demand, reduce CPU/GPU overhead, build the native backend path, and deliver adaptive 30–60 FPS at full gameplay speed with evidence from the physical console. Do not trade correctness or safety for nominal FPS.
