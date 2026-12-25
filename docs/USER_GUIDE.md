# ngb-switch user guide

This guide takes you from your own *Ninja Gaiden Black* disc dump to a folder you copy to your Switch's SD card.
Design details: [USER_BUILD_FLOW.md](architecture/USER_BUILD_FLOW.md) and [ADR 0010](adr/0010-user-build-driver.md).

The exact local build recipe for the final install is [FINAL_BUILD.md](FINAL_BUILD.md); what to run on the console
afterwards is [CONSOLE_TEST_CHECKLIST.md](CONSOLE_TEST_CHECKLIST.md).

> **Status, December 2026.** The build stops partway with "not implemented yet: needs real game analysis on the
> founder's own disc" (exit code 6). That is expected until the recompilation stages are wired. Everything before
> that point already works: checking your dump, unpacking it, and fetching the recompiler. This guide will not
> change when the rest arrives; you will just get further.

## Legal reminder: your own copy only

- Use only a copy of the game **you own**, dumped by you from your own disc. This project never provides the game,
  its files, its code, or a ready-made build, and nobody involved will send you one. Do not ask for one, and do
  not share yours.
- The folder you build contains the game's files and code generated from them. **Keep it to yourself.** Do not
  upload it, post it, or put it in a git repository. The tools refuse to write into one.
- How you dump your disc and how your Switch runs homebrew are outside this project. We give no instructions for
  either. This is not legal advice; see [LEGAL.md](LEGAL.md).

## What you need

| Item | Notes |
|---|---|
| Your dump of *Ninja Gaiden Black* | An `.iso`/`.xiso` (trimmed or full disc), or a folder with `default.xbe` at its top. A `.cue` works only for one `MODE1/2048` track. Unpack `.7z`/`.zip` archives first. |
| A computer | macOS or Linux. Windows through WSL2 is expected to work (*unverified*). |
| Python 3.10 or newer | The ngb tools themselves run on 3.9; the recompiler needs 3.10+. |
| git | To get this repository. |
| devkitPro (devkitA64, libnx, switch-tools) **or** Docker | For the Switch build. `doctor` tells you which is missing. |
| Free space | About 20 GB where you build (*estimate*). |
| Memory | 8 GB or more is comfortable (*estimate*); less works with `NGB_BUILD_JOBS=1`. |
| A Switch that runs homebrew | Your responsibility; not covered here. |
| Internet, once | To fetch the pinned recompiler (about 5 MB). After that you can build offline. |

## Where to put your dump

Anywhere **outside** this repository. The default work area is `~/ngb-local/`:

```
~/ngb-local/
  disc/NGB.iso          your dump (or disc/ with default.xbe and the other files)
  build/                created by ngb build: work files, logs, and the SD-card folder
  cache/                created by fetch-recompiler: the pinned recompiler
```

Set `NGB_LOCAL=/some/big/disk/ngb-local` to move the whole area. Never place the dump or the build folder inside
the `ngb-switch` folder or any other git repository.

## The commands

Run them from the `ngb-switch` folder.

```sh
# 1. Is my computer ready? (installs nothing)
tools/ngb doctor

# 2. Is this the release the port supports? (reads default.xbe straight from the .iso)
tools/ngb verify-input ~/ngb-local/disc/NGB.iso

# 3. See what will happen, without writing anything (it also checks that the image can be read)
tools/ngb build --input ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build --dry-run

# 4. Build. Safe to stop with Ctrl-C and run again: it resumes where it stopped.
tools/ngb build --input ~/ngb-local/disc/NGB.iso --out ~/ngb-local/build
```

When the build finishes, copy **the contents** of `~/ngb-local/build/dist/sd/` to the root of your SD card. You get:

```
sdmc:/switch/ngb-switch/ngb-switch.nro
sdmc:/switch/ngb-switch/game/default.xbe   (and the rest of your disc files)
sdmc:/switch/ngb-switch/saves/  cache/  logs/
```

Launch it from the homebrew menu opened **through a game title** (application mode), not from the Album: other
Xbox-era ports report that applet mode does not leave enough memory. Settings (resolution, graphics, frame rate)
are stored in `ngb-switch.toml` next to the `.nro`, created on first run.

### One step: build and make the console package

`ngb install` runs the same build (stages that are already done are skipped, so a built `.nro` is reused) and then
writes a folder ready for the SD card, with step-by-step instructions inside:

```sh
tools/ngb install --input ~/ngb-local/disc/NGB.iso --package-dir ~/ngb-switch-package    # add --vulkan if you have the NXVK image
```

```
~/ngb-switch-package/
  ngb-switch.nro      the same NRO as on the card (to update, copy just this one)
  INSTALL.txt         copying, launching, the Minus+R menu, settings, where saves and logs live
  TEST-CHECKLIST.txt  what to try on the console, how to report, the NRO sha256 and size
  MANIFEST.json       sizes and SHA-256 of every file, toolkit commit, toolchain image (no game data)
  switch-sd/          copy its CONTENTS to the SD card root: switch/ngb-switch/{ngb-switch.nro, settings.toml,
                      game/, saves/, cache/, logs/}
```

Check it before copying: `tools/ngb package --verify --package-dir ~/ngb-switch-package` (add `--dry-run` to also read
files through the loader on this computer; [FINAL_BUILD.md](FINAL_BUILD.md) section 6 lists what is checked).

The game files are stored compressed (zpack, about 17 % smaller, [ADR 0020](adr/0020-install-size.md)); pass
`--no-compress` for plain copies. An `.nro` without the zpack reader always gets plain copies. `ngb package
--package-dir <dir>` writes the same folder from an existing build without running any stage. `NGB_PACKAGE_DIR`
can stand in for `--package-dir`. The folder must be outside every git repository; other files in it (your disc
image, for example) are left alone. Keep it to yourself, like everything built from your disc.

Handy extras:

```sh
tools/ngb extract ~/ngb-local/disc/NGB.iso --list    # list the files inside your image (or extracted folder)
tools/ngb xbe-info ~/ngb-local/disc/NGB.iso          # title ID, regions, sections of default.xbe
tools/ngb fetch-recompiler                           # fetch the recompiler on its own (e.g. before going offline)
tools/ngb build ... --offline                        # never use the network
tools/ngb build ... --game-files link                # hard-link your disc files into the SD folder (saves space)
tools/ngb build ... --force                          # start over
```

**Updating:** pull the new `ngb-switch`, run the same `ngb build` command (only what changed is redone), and copy
the new `ngb-switch.nro` over the old one. Your `saves/` folder on the SD card is not touched.

## Controls layouts, quality presets and the frame-time readout

Open the in-game menu with **Minus + R** (it is never passed to the game and no layout can remap it away).

**Controls layout** (Input page, applies at once, saved with Save):
| Layout | What it does |
|---|---|
| Switch | Nintendo labels: Switch A, B, X, Y act as the same-named Xbox buttons. |
| Xbox (default) | Original Xbox positions: Switch B is Xbox A (bottom), A is B (right), Y is X (left), X is Y (top). |
| Classic | Xbox positions, triggers on L/R and Black/White on ZL/ZR. |
| Custom | You pick, for each Xbox input (A, B, X, Y, Black, White, Start, Back, LT, RT, stick clicks), the Switch button that drives it. |
Black and White sit on L and R in Switch and Xbox. A text diagram under the layout row shows what each Switch button does, for example
`X=Y Y=X A=B B=A`. In Custom every button is used exactly once: picking a button that another input uses swaps the two, so the
pad cannot end up without Start or A. "Reset custom layout" brings back the Xbox table. A lone Joy-Con keeps its own reduced mapping.

**Quality presets** (Graphics page, for the profile you are editing, docked or handheld). Each is just a bundle of the individual
settings, and you can still change any of them; the row then reads "Custom".
| Preset | Idea |
|---|---|
| Performance | lower resolution, no anisotropic filtering or anti-aliasing, locked 30 fps |
| Balanced | the defaults |
| Quality | higher resolution, 8x anisotropic filtering, 2x MSAA |
| Enhanced (experimental) | the heaviest bundle; selectable only after the frame-time readout has shown stable headroom for about 10 seconds. Check the readout. |
All costs are estimates until measured on a console. The port never switches presets by itself.

**Frame-time readout** (Performance page, "Frame-time readout"): a small panel at the top right with the average frame time, P95 and P99,
a graph against the budget (16.7 ms for 60 fps, 33.3 ms for 30 fps) and a warning, "! OVER BUDGET" or "! SPIKES", when the budget is missed.

**Effective values** (Minus+R, Info page): what your choices really turned into, so you can tell whether an option did anything: render
scale and internal resolution (the size the game draws at, for example 1080x720 at 720p), output / swapchain size (1280x720 handheld,
1920x1080 docked), where the picture sits (full 16:9 or a 4:3 box with black bars), frame-rate lock, preset, anti-aliasing,
anisotropy, then the live numbers: game fps (how often the game finishes a frame), game speed, presenter fps, CPU and GPU ms, and
the CPU / GPU / EMC clocks read back from the console. The game is paused while the menu is open, so the live numbers are the last
ones measured while it ran. Widescreen is read when the game starts: change it, save, and restart. Sound since rc12: volume changes glide instead of jumping, the correction that keeps the sound and console clocks together moves slowly and does not overshoot after a hitch, and a sound break is a short fade to silence instead of a replay. All three are on by default; a line in `ngb-env.txt` (in `switch/ngb-switch/` on the SD card; these three are not on the Settings > Lab page) gives the rc11 behaviour back: `NGB_APU_DECLICK=0`, `NGB_APU_DRIFT=v1`, `NGB_APU_CONCEAL=replay`. Every option in the menu does something: master volume scales the sound live, camera sensitivity and Invert Y change the right stick (the
camera) before the game sees it. Shadows (Graphics) turns the game's real shadows on or off at once (on by default). V-Sync, Bloom, Post-processing, Lower detail and the game's HUD switch are not in the menu because this
build cannot honour them; their keys stay in `settings.toml` so older files still load ([SETTINGS.md section 11](architecture/SETTINGS.md)).

**Even 30 pacing (EXPERIMENTAL)** (Graphics page, per profile, off by default). In heavy scenes the game runs at 30
frames per second even with the frame rate set to 60, and the frames can reach the screen unevenly (one refresh, then
three). With this on, one scheduler decides at every screen refresh whether to show a new frame, and while the game
runs at 30 each frame should stay for exactly two refreshes. It does not change the picture or the game's speed. It has
not been tested on a console yet: if it stutters more or the controls feel later, turn it off. `NGB_PRESENT_SCHED=0` in
`ngb-env.txt` forces it off, `=1` on.

## The start-up screen

The game starts on a plain black screen for a few seconds, like other ports. That is normal. After the black screen come
the game's own notice screens and the intro movie (about a minute), then the title. If the black screen lasts more than
8 seconds, one small line at the bottom says it is still loading. Hold Y while the game starts to see the full details
(steps, progress, elapsed time), or set `show_boot_details = true` in `settings.toml` (`boot_text_after_s` changes the
8 seconds). The full screen also shows by itself if start-up stalls. + is the game's Start button and never quits the program by itself.
Only while the boot is stuck or the details screen is showing, and before the game has drawn its first picture, holding + for 2 seconds
stops the boot (a countdown shows).

To go straight to the title, set `skip_intro = true` in `[general]` of `settings.toml` (off by default). The game then gets
two Start presses from us, at about 10.5 s and 11.5 s after it starts, which is what you would press to skip its notice
screens and the intro movie: the title comes in about 13 s instead of about a minute. It only sends controller input; nothing
in the game is changed. Pressing Start yourself in the first 10 seconds does nothing, the game ignores it that early.

## Button combinations (every chord)

| Buttons | What it does | Guard against accidents |
|---|---|---|
| + (Plus) alone | The game's Start. Never quits. | none needed |
| Minus + R, held 0.5 s | Opens the settings menu (pauses the game); the same combo closes it at once | In the default layouts this is Back + White (Black/White on L/R). A brief press is plain game input, only a 0.5 s hold opens the menu. Change it with `overlay_chord` (never + and - together). |
| L + R + Minus held while the game starts | Skips the remembered overclock profile once | only read at start-up |
| Hold Y while the game starts | Shows the boot details | start-up only |
| + and - together, held 3 s | Leaves to the homebrew menu; a countdown shows, letting go cancels it | needs both buttons for 3 s |
| + alone, held 2 s | Stops a boot that is stuck or showing the details screen, before the game has drawn its first picture; a countdown shows | does nothing once a game picture was shown, and nothing on a normal black boot |
| Menu > Save page > "Exit to homebrew menu", A, A | Leaves to the homebrew menu | confirm: a second A, any other button cancels |
| HOME / system menu | Pauses or closes the program cleanly, as for any application | system behaviour |

The in-menu buttons (A, B, X, Y, ZL, ZR, d-pad) only act while the menu is open and are never sent to the game then.

## Overclock (optional)

Off by default, and the game never changes your Switch's clocks unless you chose a profile and ticked Remember (see below). If a busy scene cannot hold its frame rate at stock
clocks, you can ask for a small boost: open the menu (**Minus + R**), go to the **Performance** page and set **Overclock (optional)**.

| Profile | What it is |
|---|---|
| Off (default) | Stock clocks. |
| Mild | A third of the way up the console's own list of clock steps (CPU, GPU), memory unchanged. |
| Boosted | Two thirds of the way up the list; memory half way up. |
| Max | The top rung of every list the console reports (CPU, GPU and memory): hottest, may crash. Typically GPU 922 MHz in handheld and docked. |

The Performance page shows what the chosen profile does. The console may undo the clocks by itself; the game then puts them back, slowly (never more than once a second, every 10 s if the console keeps fighting) and the menu says so. It also puts stock back when the console is hot (48 C) or the battery is under 20 % in handheld, and after two crashes in a row with a profile on it offers Mild only ("Overclock failed: Mild only after 2 crashes") until you quit cleanly once with a profile. Closing the game from the HOME menu is not a crash and never counts. A failure reason that does not fit the bottom line wraps onto a second line, and the full reason is in Export logs (the `OC_FAIL` line).

The menu tells you what the console really runs ("overclock active: CPU 1428 MHz, GPU 614 MHz", also on the Info page), or "failed rc=..." if the console refuses. While it is on, the game re-checks the clocks every few seconds and puts the boost back if the console reset them. It applies the moment you pick it and not before. **Warning:** more heat, shorter battery life, and the console may become unstable (a crash
or a freeze). Start with Mild, play in a ventilated spot (not on a bed or in a case), and go back to Off if the game freezes, shows corrupted graphics or the console gets hot to the touch. Clocks go back to stock when you quit, press HOME, put the console to sleep or the game crashes. After sleep or HOME the setting
shows Off again; pick it again if you want it. 
**Remember my overclock choice:** if you pick Mild or Boosted and tick this, the same profile is applied automatically the next time you
start the game, once the title is up, and the bottom of the screen says "Overclock: Mild (remembered)" for a few seconds. Nothing is ever
applied if you left Overclock Off, or picked a profile without ticking Remember.
- **Skip it once:** hold **L + R + Minus** while the game starts. That launch runs at stock clocks and your choice stays remembered.
- **Safe mode:** if the game did not close cleanly (a crash, a freeze you had to power off) while an overclock was on, the next start does
  not apply it, forgets the remembered choice and tells you so. Pick and remember it again if you still want it.
- It still goes back to stock on quit, HOME, sleep and crash; after sleep or HOME it stays off until you pick it again. Untick Remember to
  stop it for good.

**sys-clk and other clock tools:** if sys-clk is installed and has a clock set for this game (or a global one), it decides the clocks, not this menu. On a Switch OLED or other Mariko console, sys-clk caps the GPU at 614 MHz in handheld on battery and 768 MHz on a USB or unofficial charger, with no cap on the official charger or docked. That cap protects the battery and the power chip from too much draw. The game detects sys-clk and says so ("sys-clk caps the GPU at 614 MHz: use the official charger or change sys-clk settings", also in Export logs as `OC_EXTCAP`), and never overrides it. To go higher, use the official charger or dock the console, or change the sys-clk settings yourself, at your own risk.

Stock clocks stay the target: the quality presets are tuned for them. Not tested on a console yet.

## Renderer: Vulkan or deko3d (RC13)

Settings > Graphics has a **Renderer** row (tagged EXP). The game renders with **Vulkan (NXVK) by default**: it is the
proven renderer. **deko3d (experimental)** is a second, Switch-native renderer. **It has never run on a console**: expect
it to be slow, to draw some things wrong, or not to start. Nothing about it is a measured improvement
(`docs/research/DEKO3D_PARITY.md` (arriving with PR #491) lists what is done and what is untested).

- **A change needs a restart.** The renderer opens once, at launch. Pick it, save, and restart the game (the menu offers
  "Restart" when the choice differs from the one the game started with; otherwise close the game and open it again).
- **It is only in packages built with it.** If the package was built without deko3d, the row has nothing to offer and the
  game stays on Vulkan.
- **Automatic fallback.** If deko3d cannot start, the game opens on Vulkan as usual, writes Vulkan back into
  `settings.toml` (the previous file is kept as `settings.toml.bak`) and shows a notice in the menu: "deko3d did not start
  last time: using Vulkan". The diagnostics log has a `GFX_BACKEND` line with the reason.
- **Crash-loop guard.** While deko3d is open, a marker file (`settings.toml.renderer-active`, next to `settings.toml`)
  exists from just before it opens until the first game picture is on screen. If the next launch finds the marker still
  there, the last deko3d launch ended early (crash, kill, power loss): that launch uses Vulkan and puts Vulkan in the
  settings, so the game cannot crash on every start. Choose deko3d again if you want to retry.
- **Test override.** A line `NGB_GFX_BACKEND=deko3d` (or `vulkan`) in `ngb-env.txt` beats the setting and does not rewrite
  `settings.toml`. The crash-loop guard still covers it, but a stale marker is not cleared by an override: while the line
  is there, every launch after an early end ignores it and uses Vulkan, until you remove the line (or set Lab > Renderer
  to Default).

The Vulkan default has not changed for RC13. Making deko3d the default is a separate decision, gated on console results
(draft PR #490); nothing in this guide assumes it.

## Cheats tab (RC13)

The **Cheats** page (after General) lets you apply patches to the running game, for your own use. The port ships the
mechanism and an empty example only: no cheat is included. Every patch in a real table is yours, found on your own copy
of the game ([architecture/CHEATS.md](architecture/CHEATS.md)).

- **Your table: `cheats.toml`**, next to `settings.toml`. The format is in
  [examples/cheats.example.toml](examples/cheats.example.toml): one `[cheat_<disc hash>_<row id>]` table per row with a
  `label`, a `help` line and `patchN = "ADDRESS=bytes"` entries. The page lists only the rows made for the disc version it
  detected ("No cheats for this disc version" otherwise).
- **First open:** a one-time notice. Cheats change the running game only, are never written to your saves by the port, and
  are **off every time the game starts**: "Enable cheats" is a master switch that is always off at launch. Each row has its
  own switch; the rows you last used are remembered, but only apply once the master is on.
- **The CHEAT ON badge:** a yellow "CHEAT ON" plate in the top-right corner while at least one cheat is applied.
- **Saves are blocked while cheats are active.** "Block game saves while cheats are on" is on by default. Once any cheat
  has been applied in a session, the game's save folders become read-only until you quit the game: the game gets the same
  refusal it would get from a full or removed memory card, so a save attempt shows its error screen and writes nothing.
  Turning the cheats off again does not lift the block for that session. Untick the option to allow saving (your risk).
- **Kill chord: ZL + ZR + Minus held for 1 second** turns every cheat off at once, with the menu open or not. It is armed
  only while the master switch is on, and the game and the menu do not see those buttons while you hold them.
- **A row that cannot be applied** (address not mapped, or not all patches fit) stays off and changes nothing. A crash or a
  safe start also leaves everything off.

Not tested on a console yet.

## Lab: test switches (RC13)

Settings > **Lab** holds A/B switches for test runs; most write a line in `ngb-env.txt` and apply at the next start.
New in RC13:

- **Renderer (test override).** Default / Vulkan / deko3d, written as `NGB_GFX_BACKEND` in `ngb-env.txt`. "Default" removes
  the line, so the Renderer setting in Graphics decides again. See the override rules above.
- **Ryu A/B row** (Off / Guard clip / CPU path control). Coming: the row is a separate change that has not merged yet.
  It drives `NGB_PGRAPH_GUARD_CLIP` for the console A/B of the Ryu broken-look investigation; its effect on a console is
  untested.
- **Capture next frame** (developer): writes a capture of the next game frame to the SD card. Since RC13 it also writes
  two files next to it: `<capture>.ref.png`, the captured frame as the renderer drew it, and `<capture>.settings.txt`, a
  text record of the renderer and present path, the requested quality (scale, MSAA, anisotropy, LOD bias, shadows), the
  surface and flip count, the wall clock and, when the front end supplies it, the preset, dock state and clocks.
  **These files are like the capture: they hold game pictures, stay on the SD card, and must never be shared publicly or
  committed.** Share the `.settings.txt` only after reading it.

## Faster push-buffer reading: NGB_PUSHER_FAST (RC13)

The part of the port that reads the game's graphics command stream can take runs of plain commands in one go instead of
word by word. It uses less CPU on the console's CPU thread and is meant to give the same picture and sound bit for bit
(checked on the Mac harness by comparing frames and audio). **It is on by default in RC13.** If you suspect it (a visual
glitch or a hang that older builds did not have), switch it off with the line `NGB_PUSHER_FAST=0` in `ngb-env.txt`
(`switch/ngb-switch/` on the SD card); `=1` forces it on. Its CPU benefit on a console has not been measured yet.

## Troubleshooting

| You see | What it means | What to do |
|---|---|---|
| `UNVERIFIED` / exit 3 from `verify-input` | The list of known dumps is still empty (it is filled from the founder's own disc). | Continue with `--accept-unknown` if you are sure it is your NG Black disc. |
| `UNKNOWN INPUT` / exit 1, "not in docs/known-hashes.md" | Your `default.xbe` is not a release the port was written for: another region or version, or a modified or damaged dump. | Check the region it prints. Re-dump if it should match. To try anyway: `--accept-unknown` (at your own risk; it may fail to build or misbehave). |
| "header looks like PAL …" | The header names a known release but the bytes differ. | Probably a modified or damaged dump of that release; re-dump. |
| "not an Xbox executable" / "neither an Xbox executable nor an Xbox disc image" | Wrong file, or a compressed image. | Point `--input` at the `.iso` or the folder with `default.xbe`; unpack `.7z`/`.zip` first. |
| "no XDVDFS volume descriptor … at any known offset" | The image is not a plain Xbox disc image. | Re-create it as a plain `.iso`, or extract it with your own tool and pass the folder. |
| "only MODE1/2048 single-track" / "only a single-track data .cue" | Your `.cue` has several tracks or raw sectors. | Convert it to a plain `.iso`. |
| "names a WAVE file; only BINARY" | The `.cue` points at an audio or other non-plain file. | Convert it to a plain `.iso`. |
| "… (named by …cue) is not a plain Xbox disc image" | The `.bin` next to your `.cue` is not a plain 2048-byte-sector Xbox image. | Convert it to a plain `.iso`, or pass the `.iso` itself. |
| "the image looks truncated (an incomplete copy or download)" | The file is shorter than its own directory says: a copy or download that stopped early. Variants: "ends before byte 0x18300000" (a full disc image cut before its game partition), "ends before byte 0x10800", "not a whole number of 2048-byte sectors", "runs past the end of the image", "is outside the image". | Copy or dump it again and compare the size with the original. |
| "input not usable: …" (exit 1) from `build --dry-run` | The dry run could not read your input (wrong path, not an Xbox image, no `default.xbe` in it). The rest of the line says which. | Fix the path or the file as that message says, then run the dry run again. |
| "refusing --out … inside the ngb-switch repository" (exit 5) | The build folder would be inside a git repository. | Use `--out ~/ngb-local/build` or another folder outside any repository. |
| "another `ngb build` (pid N) is using …" | Two builds share a folder. | Wait for the other one, or use another `--out`. |
| "offline mode: … not in the cache" | You are offline and have not fetched the recompiler yet. | Run `tools/ngb fetch-recompiler` once online, or `--archive <tarball>` with the file from the URL it prints. |
| "SHA-256 mismatch … the download was discarded" | The download was corrupted, or the host changed the file. | Run again. If it keeps failing, open an issue with the message; do not edit `deps/recompiler.lock`. |
| `doctor` FAIL for `DEVKITPRO` | No devkitPro and no Docker. | Install one of them (`doctor` prints the link). |
| `doctor` warns about memory | Little RAM for the compile. | Close programs; set `NGB_BUILD_JOBS=1` (or the number `doctor` suggests). |
| "not implemented yet: …" or "not wired yet: …" (exit 6) | You reached the part of the port that is not finished. | Nothing to fix on your side. Everything before it is saved; re-run after updating `ngb-switch`. |
| "TOOLCHAIN MISSING: no Switch toolchain found" (exit 7) | Neither devkitPro, `NGB_SWITCH_BUILD_WRAPPER`, nor a running Docker was found. | Install devkitPro or Docker as the message says (`tools/ngb doctor` shows which), then run the same command again. |
| "contains ':' … FAT32/exFAT reject" / "differ only by case" | A file name in your disc folder cannot live on the SD card. | Re-extract from the image with `ngb build` instead of using a hand-renamed folder. |
| "larger than 4 GiB" warning | FAT32 cannot hold that file. | Format the SD card as exFAT. |

Every build writes a log to `~/ngb-local/build/logs/`. When asking for help, share the error lines and the hashes
`verify-input` prints, **never** the dump, the `game_files/` folder, `gen/`, or the `.nro`.
