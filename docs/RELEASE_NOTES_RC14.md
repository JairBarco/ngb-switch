# 0.9.0-rc14: release notes

Build: @BUILD_ID@. Replaces rc13 (same title ID, install over it, saves and settings stay). Vulkan stays the default renderer. The delivered RC13 package is
unchanged; nothing here includes game data, keys or addresses. Result tags in the PRs say what is [console] tested; deko3d has not
run on a console yet unless a PR says so.

## In this build (merged into main)

Console load speed
- #530: kshim io: split the open cost in the IO line (RC13 load lane)
- #531: console diag: LOAD_IO per-scene open/read cost, from the IO summary (RC13, log only)
- #532: kshim io: opt-in name cache for the cache drives (NGB_IO_WR_CACHE)
- #533: host-boot: slow-storage model (--io-model) and open-sequence recorder
- #534: kshim: per-scene open-sequence prefetch module (OpenPrefetch, opt-in NGB_IO_PREFETCH)
- #536: kshim: OpenPrefetch reads NGB_IO_OPEN_PREFETCH (NGB_IO_PREFETCH is the zpack read-ahead)
- #538: kshim io: opt-in name-only folder listings for name resolution (NGB_IO_FAST_LIST)
- #539: kshim io: wire the open-sequence prefetch (NGB_IO_OPEN_PREFETCH)
- #542: kshim io: load caches on by default (RC14), kill switches and IO_CACHES boot line

Diagnostics
- #511: perf: split the decode part of the device-hold time by pusher phase (RC13 C2, counters only)
- #526: console diag: DEV_WAIT line, the device-wait split by pusher phase (RC13 C2, log only)

Lab test rows (opt-in)
- #525: Lab: Shadow PCF test row (Off / 4096) writes NGB_PGRAPH_SHADOW_PCF_MIN_PX
- #528: Lab: Device hold cap (test) and Dyn-res cadence (test) rows
- #541: Lab: Load caches (test) row (Default / Off) writes NGB_IO_WR_CACHE, NGB_IO_FAST_LIST, NGB_IO_HDR_KEEP = 0

Graphics
- #516: gfx: opt-in shadow PCF by screen size (NGB_PGRAPH_SHADOW_PCF_MIN_PX, G5a), both backends
- #524: PgraphTap::methods: write the records and look for a flip in one pass (RC13 C1 follow-up)
- #527: dyn-res: opt-in cadence fix (NGB_DYN_RES_CADENCE): floor restart after a Stable 30 pin, 30 fps budget

Performance
- #520: MethodRecorder::methods: one update per run (RC13 C1 follow-up)

Tools, CI and docs
- #522: ci: advisory line-coverage report of the host tests (Lex audit R28)
- #523: R27: .reset(new T) becomes std::make_unique in the harness-built and present sources not in other PRs (class A, step 2)
- #529: docs: Lex audit status after RC13 (R27/R28 progress, why the Vulkan extension list stays as is)

Other changes
- #535: kshim zpack: opt-in container keep cache (NGB_IO_HDR_KEEP=N)

## Not in this build yet (open; moves up when merged)

(none)

## Console load speed [on][Mac]

- Faster loading is on by default: writable-folder cache, name-only listings, container header keep (32). Mac model: card-route load 193 s -> ~112 s,
  worst file open 1.9 s -> 0.2 s. Turn off: Settings > Lab > Load caches (test) = Off. `NGB_IO_OPEN_PREFETCH` (per-scene open prefetch) stays off (opt-in).
- Diagnostics (log only, no behaviour change): `LOAD_IO` (per-scene open/read cost) and `DEV_WAIT` (device wait split by pusher phase) lines in logs/diag-NNN.txt;
  Export logs bundles them.

## Lab test rows (opt-in, restart needed, Off by default)

Device hold cap (test): Default / 2 ms / 0 ms. Dyn-res cadence (test): Off / On (`NGB_DYN_RES_CADENCE`). Shadow PCF test: Off / 4096. Load caches (test): Default / Off.

## For testers

"What is new in RC14" in INSTALL.txt and TEST-CHECKLIST.txt (in the package). Send back Settings > Lab > Export logs.
