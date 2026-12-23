# RC12 5.3 (GPU upload policy): what exists, why the rest is deferred, where it plugs in

## What exists

- Staging ring per context, reclaimed by the context's completion fence. `NGB_PGRAPH_STAGING_KEEP=1` keeps it sized to
  the largest frame's uploads, so a scene change's burst is not split into extra submits (#326).
- A per-frame upload budget for textures that no draw of the frame samples (`NGB_PGRAPH_UPLOAD_BUDGET_KB`,
  `VkNvRenderer::prefetch_texture`, #326). Over the budget, such uploads wait for a later frame. A texture that a draw
  samples is always uploaded in its own frame, because deferring it would draw it missing or stale.
- Counters: `RENDER_PHASES upload_ms upload_kb staging_flushes upload_deferred` in every console diag block.

## Why nothing more is in RC12

- **The budget has no producer.** `prefetch_texture()` is only called from the renderer's own deferred drain and its
  unit test. Every real upload is demand (a draw samples it), so `NGB_PGRAPH_UPLOAD_BUDGET_KB` never defers anything
  (the test checklist says "no change expected yet").
- **Uploads are not where the time goes** [measured on console, rc11b diag-007, chapter card block 180-240 s]:
  `upload_ms` is 0.88 per flip, `upload_kb` is 1162 per flip, and `staging_flushes` is 0. The host stall trace also
  puts texture decode and uploads under 4 % of scene-change stall time (RC12_STALLS.md).
- **The producers that remain carry risk to frames.** Re-uploading textures the budget evicted is safe but rare: 33
  evictions in 240 s on the console. Uploading textures that are bound but not yet sampled is unsafe: the game may
  still be writing the texels, so an early upload could be stale. That needs a write-tracking check the renderer does
  not have.

## The hook, when a producer is worth it

- `io::RequestTable` (`src/kshim/io_request.hpp`, #393) already has the `Uploading` and `GpuReady` states, demand >
  audio > speculative classes, pins and deferred eviction.
- A renderer producer would:
  1. Submit a texture as `Speculative`.
  2. Advance it to `Uploading` when it copies into the staging ring.
  3. Advance it to `GpuReady` when the copy's fence signals.
  4. Pin it while a draw or copy uses it.
- The first draw that samples it waits only on that request (`wait_ready`), never on the queue or the device.
- A failed or stale upload goes to `Failed`, and the draw uploads the texture as it does today.
