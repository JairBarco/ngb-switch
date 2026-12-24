# GPU_SPIKES (diag only)

Why: the HITCH lines list presented frames of 50 ms or more, so 33-50 ms GPU frames (a missed 30 fps frame) were never
counted. GPU_SPIKES counts them and tags the worst with what the GPU frame held.

## Lines (every diag block)

    GPU_SPIKES cls=gameplay frames=N over33=A over50=B max_ms=.. mean_ms=.. blk_frames=.. blk_over33=.. blk_over50=..

- One line per scene class that has frames (menu, movie, loading, gameplay; the profiler's classes) and always `cls=all`.
  Without the profiler only `all` is fed.
- A frame is one presented game frame; its GPU time is what the renderer's completed-submit GPU time grew since the previous
  frame (timestamp queries, so it can trail one frame). `over33` counts GPU time > 33.3 ms, `over50` > 50 ms.
- Counts are cumulative since boot; `blk_*` are the counts since the previous block. Spikes per minute = blk_over33 / block
  minutes (tools: lagsum.py in the local kit).

## Spike detail

- `HITCH` (presented frame >= 50 ms) and the new `SPIKE` line (presented frame under 50 ms whose GPU time alone was over
  33.3 ms; first 30, then 4 per block) add: `shadow_stages` (texture stages bound to a real shadow map), `blended`
  (draws with blending), `uber_draws`, `scale_changed` (render scale differs from the previous frame), `scale`, `msaa`,
  `gpu_mhz` (-1 when unreadable). Counts are deltas since the previous presented frame; `tex_uploads` and `targets` as in HITCH.
- `DYN_RES` gains `t_s` (seconds since the diag log opened, same base as HITCH t=).

Diag only: counters and log lines, no change to the picture or the audio.
