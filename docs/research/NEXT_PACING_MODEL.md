# Next: pacing under the console-like model (presenter model, grace, vblank phase)

Status: research note for "next" (2026-12-22, after the final rc11). No runtime code changed. Inputs: the L10 baseline
flip logs (local harness runs of build 12df6f1, console-like model: real time, game speed auto, async pusher,
`--cpu-slow 12` / `14`, 2 ms reads, miss-only compile delay, warm pipeline cache). No console data in this note: the
founder's console diags predate the GFRAME_VBL line (#331).

## 1. The harness has no presenter

`tools/host-boot --flip-log` writes the wall time each frame left the render thread, with no vsync. The console
presenter wakes on vsync and, at the 30 lock, shows a frame at most every second vblank: the newest finished frame,
dropping older unshown ones, keeping the previous one on screen when nothing is new. M1/M3 computed on the raw harness
times (scripts/under30-from-fliplog rounds each interval to vblanks) therefore count render-finish jitter, not what the
screen would show. In particular, the 1-vblank/3-vblank "judder" pairs (M3 87-189 per minute in the baseline) disappear
once the times are put on a vsync grid.

[scripts/vsync-model](../../scripts/vsync-model) is that presenter as a script (60 Hz grid, `--interval 2` for the 30
lock, `--grace-ms` for present::GraceWindow / NGB_PACE_GRACE_MS, `--phase-ms` to move the grid). Its output is the
input format of under30-from-fliplog, so the raw log, the model and a console UNDER30 line can be compared with the same
definitions.

## 2. Numbers (gameplay class, 10 s windows under 29.5 fps)

| Run | raw harness m1j / windows under / judder per min | model m1j / windows under | grace 2 / 4 / 6 ms m1j | best static phase m1j |
|---|---|---|---|---|
| fight c12 | 64.2 / 3 of 14 / 149 | 78.1 / 14 of 14 | 79.7 / 81.5 / 82.5 (14 of 14 under at every grace) | 81.0 (8 ms) |
| gameplay-long c12 | 65.3 / 0 of 22 / 139 | 83.1 / 22 of 22 | 84.8 / 86.6 / 88.2 (21, 21, 20 of 22 under) | 84.0 (6 ms) |
| fight c14 | 69.7 / 3 of 18 / 156 | 72.2 / 18 of 18 | 73.5 / 75.1 / 76.6 | 72.7 (6 ms) |
| gameplay-long c14 | 45.8 / 39 of 44 / 138 | 57.3 / 44 of 44 | 58.6 / 60.1 / 61.9 (44 of 44 under) | 57.3 (8 ms) |

Judder per minute in the model is 0 in every row: M3 measured on raw harness logs is a model artefact.

## 3. What limits the model, and what does not

- The guest makes enough frames but bunches them. fight c12 gameplay: 5,023 frames leave the render thread in 143 s
  (35 per second); 13 % of the intervals are under 12 ms and 17 % over 45 ms (the game's own limiter alternating 3- and
  1-vblank waits under `--cpu-slow`, plus reanchors). A presenter shows at most one frame per wake, so the second frame
  of a pair is dropped or late, and almost every 10 s window falls under 29.5 fps.
- Grace helps steadily but little: about +0.8 m1j points per ms, at most 2 windows out of 22 recovered at 6 ms.
- A static phase between the guest's flips and the vsync grid is worth under 3 points (best of 0-14 ms): the flips are not on a
  stable grid to align with, so a vblank IRQ phase change (rc12 note 1, cf. the existing opt-in NGB_PACE_PHASE_LOCK)
  cannot be judged with this model.
- The Mac render and record threads are about 98 % idle in these runs; the guest is 86 % in emulated vblank waits and
  7.7 % in the modelled 2 ms reads. Cutting record or submit CPU does not move M1 here.

## 4. How far the model is from the console

The nearest console proxy (rc10 diag, Performance preset at the 30 lock, 1,366 frames: mean 33.30 ms, p95 39.57,
p99 39.96, max 116) is much tighter than the model (p95 50-60 ms): fewer than 1 % of console frames reach 40 ms. The
model probably overstates the bunching; `--cpu-slow` scales the guest's work but not the way the console's guest thread
meets its vblank wait.

## 5. Next

1. Get the console UNDER30 and GFRAME_VBL lines (rc11 build) for fight and the chapter 1 walk; run scripts/vsync-model
   on a harness log of the same routes; compare M1/M2/M3. Tune the model (or `--cpu-slow`) until they agree before any
   pacing change is judged with it.
2. If the console shows the 1/3-vblank alternation: prototype the vblank IRQ grace (deliver the vblank up to G ms late
   while the guest is inside its frame, keeping the count per second), behind a flag, judged on the console.
3. Grace (NGB_PACE_GRACE_MS) stays opt-in: the model gives +4-5 m1j points at 6 ms and no window fix.
