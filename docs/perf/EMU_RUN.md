# Emulator run of the game package (2026-12-17)

All results: **emulator-verified, console unconfirmed.** Emulator: Ryubing 1.4.0 on an Apple M1, application mode through
`scripts/emu-run.sh`, no firmware or keys (HOS reads 3.0.0), a virtual 1920x1080 display. The emulator's CPU speed is
not the Switch's: use these numbers for crashes, hangs and behaviour, not for fps. Both runs used the CPU reference
renderer (the shader step had not been fixed yet, #161); a GPU-renderer rerun is pending.

| Run | Package | Result |
|---|---|---|
| 1 | rc3 | Emulator started, game loaded, then an emulator-side abort about 2 s into the guest: Ryubing throws `NvIoctlNotImplementedException` for `/dev/nvhost-ctrl-gpu` ioctl 0x80044715 (the GPU-load meter). Boot reached `GuestStart`, `VK_DEVICE_OK`, `DISPLAY_OK`, audio, settings. |
| 2 | main `7eb6ecc` + the fix | First launch on a fresh SD: guest finishes first-boot setup in 8 s, asks to restart itself, `RELAUNCH_SKIPPED next_load=0` (a directly launched NRO has no hbmenu chaining), screen stalled forever. Second launch: `FirstDraw` 342 ms, `FIRST_GAME_FRAME 720x480`, `TitleFrame` 3.4 s, `Done` 8.4 s, then 150 s without crash or hang. |
| 3 | main `673bce0` + PR #165 | Fresh SD: after setup the screen shows "First-time setup finished: start Ninja Gaiden Black again" for 6 s and exits (`EXIT_OK`). Second launch: `TitleFrame` 4.3 s, `Done` 9.3 s, 300 s run without crash or hang, 1032 game files opened (the movie files open after about 200 s). |

Numbers (run 3, second launch, 300 s): presenter 60 Hz, mean 16.67 ms, p99 19.9 ms, 3 frames of 50 ms or more (max 108 ms);
guest flips about 17 per second (emulated CPU plus CPU renderer, not a Switch figure); memory peak total 430 MiB
(guest window 61.5, heap 336); zpack hit rate 0.75, async IO blocked 305 ms in total, max single stall 31 ms.
No `STALL` lines in a launch that reached the title.

Not observable here: notice screens and the intro movie as pictures (screen capture is not permitted in this
environment), and audio output. The guest-side logs (`boot-ui.log`, `boot-stage.txt`, `boot.log`, `diag-NNN.txt`) are
the evidence.

Bugs found and fixed (PR #165): the GPU-load ioctl abort (meter off by `no-gpu-load` flag file or HOS < 6), and the
first-boot restart waiting forever when it cannot chain (now a message and a clean exit, tested in
`tests/boot/test_relaunch.cpp`). Emulator setup note: macOS can show a "reopen windows" alert after the emulator was
killed; set `ApplePersistenceIgnoreState` for the emulator's own preferences domain to avoid it.
