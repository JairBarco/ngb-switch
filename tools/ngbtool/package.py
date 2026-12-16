"""`package`: assemble the folder the player copies to the SD card.

Layout (docs/architecture/PLATFORM_LAYER.md section 4), built under `<work>/dist/`:

    dist/
      MANIFEST.json            what was packaged: sizes, SHA-256 of the .nro, input hash, toolkit commit
      README.txt               where to copy it, and the legal reminder
      sd/                      copy the *contents* of this folder to the root of the SD card
        switch/ngb-switch/
          ngb-switch.nro
          game/                the player's own extracted disc files
          saves/               empty; the game writes UDATA and TDATA here
          cache/               empty; shader cache and Z: data, safe to delete
          logs/                empty; ngb-switch.log
    (ngb-switch.toml, the settings file, is created by the game on first run.)

The SD card is FAT32 or exFAT, so names are checked for characters those filesystems reject, length, trailing dots
or spaces, and case-insensitive collisions; a file over 4 GiB is flagged because FAT32 cannot hold it.
Everything here works without the disc; only the .nro itself comes from the stubbed Switch build.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import time
from dataclasses import dataclass, field
from typing import Dict, List, Optional

from . import paths, zpack

APP_DIR = ("switch", "ngb-switch")
NRO_NAME = "ngb-switch.nro"
EMPTY_DIRS = ("saves", "cache", "logs")
NRO_MAGIC_OFFSET = 0x10
NRO_MAGIC = b"NRO0"
FAT32_MAX_FILE = (4 << 30) - 1
BAD_CHARS = set('<>:"|?*\\') | {chr(c) for c in range(32)}
# copy (default), link (hard links), skip, compress (opt-in: one zpack container per file, ADR 0020; the default
# stays copy until the decoder is measured on the console).
GAME_MODES = ("copy", "link", "skip", "compress")


class PackageError(RuntimeError):
    pass


@dataclass
class Report:
    dist: str
    sd_root: str
    files: int = 0
    bytes: int = 0
    warnings: List[str] = field(default_factory=list)


def check_sd_name(name: str) -> Optional[str]:
    if not name or name in (".", ".."):
        return "empty or dot name"
    if len(name.encode("utf-16-le")) // 2 > 255:
        return "longer than 255 characters"
    bad = sorted(set(name) & BAD_CHARS)
    if bad:
        return "contains %s, which FAT32/exFAT reject" % "".join(repr(c) for c in bad)
    if name[-1] in ". ":
        return "ends with a dot or space"
    return None


def check_tree(root: str) -> List[str]:
    """Problems that would stop the tree from being copied to a FAT32/exFAT SD card (errors first)."""
    errors: List[str] = []
    warnings: List[str] = []
    for dirpath, dirnames, filenames in os.walk(root):
        seen: Dict[str, str] = {}
        for n in dirnames + filenames:
            rel = os.path.relpath(os.path.join(dirpath, n), root)
            why = check_sd_name(n)
            if why:
                errors.append("error: %s: %s" % (rel, why))
            low = n.lower()
            if low in seen:
                errors.append("error: %s and %s differ only by case; the SD card cannot hold both" % (seen[low], rel))
            seen[low] = rel
        for n in filenames:
            p = os.path.join(dirpath, n)
            if os.path.getsize(p) > FAT32_MAX_FILE:
                warnings.append("warning: %s is larger than 4 GiB: format the SD card as exFAT, FAT32 cannot "
                                "hold it" % os.path.relpath(p, root))
    return errors + warnings


def check_nro(path: str) -> None:
    try:
        with open(path, "rb") as fh:
            head = fh.read(NRO_MAGIC_OFFSET + 4)
    except OSError as e:
        raise PackageError("cannot read %s: %s" % (path, e))
    if head[NRO_MAGIC_OFFSET:NRO_MAGIC_OFFSET + 4] != NRO_MAGIC:
        raise PackageError("%s is not a Switch homebrew executable (no NRO0 magic at 0x10)" % path)


def _sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for b in iter(lambda: fh.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def _place(src: str, dst: str, mode: str) -> None:
    if mode == "link":
        try:
            os.link(src, dst)
            return
        except OSError:
            pass    # different filesystem, or not supported: fall back to a copy
    shutil.copyfile(src, dst)


README = """ngb-switch: your own build, for your own console

Copy everything inside the sd/ folder to the root of your SD card, so that you get
  sdmc:/switch/ngb-switch/ngb-switch.nro
  sdmc:/switch/ngb-switch/game/default.xbe   (and the rest of your disc files)

Launch it from the homebrew menu started through a game title (application mode), not from the Album:
applet mode does not leave enough memory.

This folder was built from YOUR OWN disc on YOUR computer. It contains the game's files and code generated from
them. Do not share, upload or distribute it. The ngb-switch project distributes no game data.
See docs/USER_GUIDE.md in the ngb-switch repository for troubleshooting.
"""


def assemble(work_dir: str, nro: Optional[str] = None, game_files: Optional[str] = None,
             game_mode: str = "copy", provenance: Optional[dict] = None, cache_dir: Optional[str] = None,
             offline: bool = False, log=None) -> Report:
    """Build `<work_dir>/dist/` atomically from stage outputs. game_mode: one of GAME_MODES.

    compress writes each game file as a zpack container under the same name (tools/ngbtool/zpack.py); cache_dir and
    offline only matter when no zstd encoder is installed and zpack has to make its hash-locked virtualenv."""
    if game_mode not in GAME_MODES:
        raise PackageError("game_mode must be one of %s" % ", ".join(GAME_MODES))
    work_dir = paths.require_outside_repo(work_dir, "the package output")
    if game_mode == "compress":  # the zpack virtualenv, if one is needed, must not land in a git work tree
        cache_dir = paths.require_outside_repo(cache_dir or paths.default_cache_dir(), "the zpack cache")
    nro = nro or os.path.join(work_dir, "build", NRO_NAME)
    game_files = game_files or os.path.join(work_dir, "game_files")
    if not os.path.isfile(nro):
        raise PackageError("no %s at %s: the Switch build (stage switch-build) has not produced it yet" % (NRO_NAME, nro))
    check_nro(nro)
    if game_mode != "skip":
        if not os.path.isfile(os.path.join(game_files, "default.xbe")):
            raise PackageError("no default.xbe in %s: run the extract stage first, or pass --game-files skip and "
                               "copy your disc files into switch/ngb-switch/game/ yourself" % game_files)
        problems = [p for p in check_tree(game_files) if p.startswith("error")]
        if problems:
            raise PackageError("the game files cannot be copied to an SD card as they are:\n  " + "\n  ".join(problems))

    dist = os.path.join(work_dir, "dist")
    tmp = dist + ".tmp-%d" % os.getpid()
    shutil.rmtree(tmp, ignore_errors=True)
    app = os.path.join(tmp, "sd", *APP_DIR)
    rep = Report(dist=dist, sd_root=os.path.join(dist, "sd"))
    try:
        os.makedirs(app)
        shutil.copyfile(nro, os.path.join(app, NRO_NAME))
        rep.files += 1
        rep.bytes += os.path.getsize(nro)
        for d in EMPTY_DIRS:
            os.makedirs(os.path.join(app, d))
        game_dst = os.path.join(app, "game")
        os.makedirs(game_dst)
        packed = None
        if game_mode == "compress":
            try:
                packed = zpack.pack_tree_any(game_files, game_dst, cache_dir,
                                             offline=offline, log=log or (lambda m: None))
            except zpack.ZpackError as e:
                raise PackageError("compressing the game files failed: %s" % e)
            rep.files += packed["files"]
            rep.bytes += packed["stored_bytes"]
        elif game_mode != "skip":
            src_root = os.path.realpath(game_files)
            for dirpath, dirnames, filenames in os.walk(src_root):
                rel = os.path.relpath(dirpath, src_root)
                out = game_dst if rel == "." else os.path.join(game_dst, rel)
                os.makedirs(out, exist_ok=True)
                for f in filenames:
                    sp = os.path.join(dirpath, f)
                    if os.path.islink(sp):
                        continue
                    _place(sp, os.path.join(out, f), game_mode)
                    rep.files += 1
                    rep.bytes += os.path.getsize(sp)
        rep.warnings = [p for p in check_tree(os.path.join(tmp, "sd")) if p.startswith("warning")]
        manifest = {
            "layout": "sd/switch/ngb-switch (docs/architecture/PLATFORM_LAYER.md section 4)",
            "created_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "nro_sha256": _sha256(nro),
            "nro_bytes": os.path.getsize(nro),
            "game_files": game_mode,
            "game_compression": packed,
            "files": rep.files,
            "bytes": rep.bytes,
            "provenance": provenance or {},
            "warnings": rep.warnings,
        }
        with open(os.path.join(tmp, "MANIFEST.json"), "w", encoding="utf-8") as fh:
            json.dump(manifest, fh, indent=2)
        with open(os.path.join(tmp, "README.txt"), "w", encoding="utf-8") as fh:
            fh.write(README)
        if os.path.exists(dist):
            shutil.rmtree(dist)
        os.replace(tmp, dist)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return rep


# ---- console package: a folder for one person's console, outside any repository ----------------------------------
#
#     <package-dir>/
#       ngb-switch.nro         the same NRO as on the card (handy for updates: copy just this one)
#       INSTALL.txt            step by step: SD copy, launch, menu, settings, logs
#       MANIFEST.json          sizes, counts, SHA-256 of the NRO; no game bytes
#       switch-sd/             copy its CONTENTS to the root of the SD card
#         switch/ngb-switch/
#           ngb-switch.nro
#           settings.toml      the defaults (src/settings/default_settings.toml)
#           game/              your disc files; zpack containers by default (ADR 0020), default.xbe kept as it is
#           saves/ cache/ logs/  empty; filled on the console
#
# Only the four names above are ever replaced in <package-dir>; anything else there (your disc image, for example)
# is left alone. An existing switch-sd/ is replaced only when the MANIFEST.json beside it says this tool wrote it.

CONSOLE_KIND = "ngb-console-package"
CONSOLE_SD = "switch-sd"
CONSOLE_OWNED = (CONSOLE_SD, NRO_NAME, "INSTALL.txt", "MANIFEST.json")
ZPACK_MARKER = b"NGB-ZPACK-READER v1"   # src/recomp_rt/rt_boot.cpp, game NRO built with NGB_HAVE_ZPACK=1
DEFAULT_SETTINGS = os.path.join(paths.REPO_ROOT, "src", "settings", "default_settings.toml")
RAW_GAME_FILES = ("default.xbe",)        # read outside the VFS on the console: never packed


def nro_reads_zpack(path: str) -> bool:
    """True when the .nro carries the zpack reader (the marker string), so a compressed game/ will load."""
    tail = b""
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            if ZPACK_MARKER in tail + chunk:
                return True
            tail = chunk[-(len(ZPACK_MARKER) - 1):]
    return False


INSTALL = """ngb-switch: install on your Switch
==================================

This folder was built on YOUR computer from YOUR OWN disc. It contains the game's files and code generated from
them. Keep it to yourself: do not share, upload or post any of it, not even the .nro. The ngb-switch project
distributes no game data. This is not legal advice.

Built {created} | NRO {nro_bytes} bytes, sha256 {nro_sha} | game files: {game_mode}

What is here
------------
  ngb-switch.nro   the game program (the same file as switch-sd/switch/ngb-switch/ngb-switch.nro)
  switch-sd/       everything that goes on the SD card, laid out like the card's root
  MANIFEST.json    sizes and hashes (no game data)

1. Copy to the SD card (first install)
--------------------------------------
  a. Put the SD card in your computer (exFAT is recommended: FAT32 cannot hold files over 4 GiB).
  b. Copy the CONTENTS of switch-sd/ to the ROOT of the card, merging with what is there, so that you get
       sdmc:/switch/ngb-switch/ngb-switch.nro
       sdmc:/switch/ngb-switch/settings.toml
       sdmc:/switch/ngb-switch/game/default.xbe      (and the rest of your game files)
       sdmc:/switch/ngb-switch/saves/  cache/  logs/
     macOS: do NOT drag the switch folder onto the card in Finder (Finder replaces the whole folder, removing your
     other homebrew). Use, with the card mounted as /Volumes/<CARD>:
       rsync -rtv --exclude '.DS_Store' "<this folder>/switch-sd/" /Volumes/<CARD>/
       dot_clean /Volumes/<CARD> ; sync ; diskutil eject /Volumes/<CARD>
     Windows: copy the switch folder from switch-sd onto the card's root and choose to merge/replace files.
  c. Eject the card safely and put it back in the Switch.

Updating later: copy only the new ngb-switch.nro (the one at the top of this folder) to sdmc:/switch/ngb-switch/.
Copying all of switch-sd/ again also works, but it puts settings.toml back to the defaults; your saves are kept
(nothing in switch-sd/ deletes files on the card).

2. Launch (application mode, not applet mode)
---------------------------------------------
Hold R while you start any game from the HOME menu: the homebrew menu then opens in application mode (full memory).
Do not open it from the Album: that starts homebrew in applet mode, which does not leave enough memory for this port
(the boot screen says so). Then pick "ngb-switch".
How your Switch runs homebrew is your own responsibility and is not covered here.

3. In-game menu and settings
----------------------------
  Minus + R (hold both)  opens and closes the settings menu; the game pauses while it is open. The combo can be
                         changed (overlay_chord in settings.toml) but is read before any button mapping, so it can
                         never be remapped away.
  Settings live in sdmc:/switch/ngb-switch/settings.toml (a commented text file; the menu rewrites it).

  Language: one build for every language. game_language = auto follows the Switch system language; or pick
    english, japanese, german, french, spanish, italian, korean, chinese_trad, portuguese (applies after a restart;
    a language your disc lacks falls back to the game's own default). language = auto sets the menu language.

  Controls (layout_preset):
    xbox     default: original Xbox positions (Switch B = Xbox A at the bottom, A = B, Y = X, X = Y)
    switch   Nintendo labels (Switch A/B/X/Y act as the same-named Xbox buttons)
    classic  Xbox positions, triggers on L/R and Black/White on ZL/ZR
    custom   your own swap table ([controls] in settings.toml)
    Plus: stick dead zones, rumble strength, camera sensitivity and Y inversion.

  Graphics, separate for docked (TV) and handheld:
    Quality preset   Performance, Balanced (default), Quality, Enhanced; Custom when you change single options
    Frame rate       60 (default) or a 30 lock (each frame held two refreshes, even pacing; fps_mode 30_present
                     or 30_2tick in the file, both run as the 30 lock in this build)
    Single options   resolution (auto = 720p handheld / 1080p docked, 480p, 720p, 1080p, scale), anisotropic
                     filtering, shadow quality, bloom, post-processing, widescreen (16:9 or the original 4:3),
                     vsync, MSAA (off, 2x, 4x), lower detail under load
  Also: performance overlay, frame-time graph, HUD on/off, menu text size and contrast, master volume.
  This is a bring-up build: not every graphics option changes the picture yet.

4. Where things live on the card
--------------------------------
  sdmc:/switch/ngb-switch/settings.toml     settings
  sdmc:/switch/ngb-switch/saves/            game saves (E:\\); TDATA/<title id> and UDATA/<title id> are made at start
  sdmc:/switch/ngb-switch/cache/            shader and scratch cache (X: Y: Z:), safe to delete
  sdmc:/switch/ngb-switch/boot-ui.log       start-up milestones (shareable)
  sdmc:/switch/ngb-switch/boot.log          detailed log (local only: it can name game files)
  sdmc:/switch/ngb-switch/logs/             other logs

5. Reporting a problem
----------------------
Share only: boot-ui.log, a photo of the screen, your console mode (docked/handheld), and the NRO sha256 above.
Never share boot.log, the .nro, anything from game/, or this folder. The console test steps are in
docs/CONSOLE_TEST_CHECKLIST.md in the ngb-switch repository.
"""


@dataclass
class ConsoleReport:
    package_dir: str
    sd_root: str
    compressed: bool
    files: int = 0               # files written under switch-sd/
    sd_bytes: int = 0            # bytes under switch-sd/
    game_files: int = 0
    game_original_bytes: int = 0
    game_stored_bytes: int = 0
    nro_bytes: int = 0
    warnings: List[str] = field(default_factory=list)


def _tree_totals(root: str):
    n = b = 0
    for dirpath, _, files in os.walk(root):
        for f in files:
            n += 1
            b += os.path.getsize(os.path.join(dirpath, f))
    return n, b


def _check_owned(package_dir: str) -> None:
    """Refuse to replace any of the four owned names unless a MANIFEST.json this tool wrote vouches for them (the folder
    is the player's own: a stray INSTALL.txt or MANIFEST.json there is theirs too)."""
    present = [n for n in CONSOLE_OWNED if os.path.lexists(os.path.join(package_dir, n))]
    if not present:
        return
    try:
        with open(os.path.join(package_dir, "MANIFEST.json"), "r", encoding="utf-8") as fh:
            ok = json.load(fh).get("kind") == CONSOLE_KIND
    except (OSError, ValueError, AttributeError):
        ok = False
    if not ok:
        raise PackageError("%s exists but was not written by `ngb package` (no matching MANIFEST.json beside it); "
                           "move it away or pick another --package-dir"
                           % ", ".join(os.path.join(package_dir, n) for n in present))


def assemble_console(package_dir: str, nro: str, game_files: str, compress: bool = True,
                     provenance: Optional[dict] = None, cache_dir: Optional[str] = None, offline: bool = False,
                     settings_template: str = DEFAULT_SETTINGS, log=None) -> ConsoleReport:
    """Write the console package into package_dir (outside any git work tree). compress=True packs game/ with zpack
    when the NRO can read it; an NRO without the zpack reader gets plain copies and a warning."""
    log = log or (lambda m: None)
    package_dir = paths.require_outside_repo(package_dir, "--package-dir")
    if not os.path.isfile(nro):
        raise PackageError("no %s at %s: build it first (`ngb build`, stage switch-build)" % (NRO_NAME, nro))
    check_nro(nro)
    if not os.path.isfile(os.path.join(game_files, "default.xbe")):
        raise PackageError("no default.xbe in %s: run the extract stage first" % game_files)
    problems = [p for p in check_tree(game_files) if p.startswith("error")]
    if problems:
        raise PackageError("the game files cannot be copied to an SD card as they are:\n  " + "\n  ".join(problems))
    src_real = os.path.realpath(game_files)
    if paths.is_within(package_dir, src_real) or paths.is_within(src_real, os.path.join(package_dir, CONSOLE_SD)):
        raise PackageError("--package-dir %s and the game files %s overlap; pick a separate folder"
                           % (package_dir, game_files))
    if not os.path.isfile(settings_template):
        raise PackageError("the default settings file %s is missing from this checkout" % settings_template)
    warnings: List[str] = []
    if compress and not nro_reads_zpack(nro):
        warnings.append("warning: this ngb-switch.nro has no zpack reader (built before it, or not a game build), so "
                        "game/ is copied uncompressed; rebuild with `ngb build --from switch-build` to compress")
        compress = False
    if compress:
        cache_dir = paths.require_outside_repo(cache_dir or paths.default_cache_dir(), "the zpack cache")
    os.makedirs(package_dir, exist_ok=True)
    _check_owned(package_dir)

    tmp = os.path.join(package_dir, ".ngb-package.tmp-%d" % os.getpid())
    shutil.rmtree(tmp, ignore_errors=True)
    app = os.path.join(tmp, CONSOLE_SD, *APP_DIR)
    rep = ConsoleReport(package_dir=package_dir, sd_root=os.path.join(package_dir, CONSOLE_SD), compressed=compress)
    try:
        os.makedirs(app)
        shutil.copyfile(nro, os.path.join(app, NRO_NAME))
        shutil.copyfile(nro, os.path.join(tmp, NRO_NAME))
        shutil.copyfile(settings_template, os.path.join(app, "settings.toml"))
        for d in EMPTY_DIRS:
            os.makedirs(os.path.join(app, d))
        game_dst = os.path.join(app, "game")
        os.makedirs(game_dst)
        if compress:
            try:
                packed = zpack.pack_tree_any(game_files, game_dst, cache_dir, offline=offline, log=log,
                                             keep_raw=RAW_GAME_FILES)
            except zpack.ZpackError as e:
                raise PackageError("compressing the game files failed: %s" % e)
            rep.game_files = packed["files"]
            rep.game_original_bytes = packed["original_bytes"]
            rep.game_stored_bytes = packed["stored_bytes"]
        else:
            packed = None
            src_root = os.path.realpath(game_files)
            for dirpath, _, filenames in os.walk(src_root):
                rel = os.path.relpath(dirpath, src_root)
                out = game_dst if rel == "." else os.path.join(game_dst, rel)
                os.makedirs(out, exist_ok=True)
                for f in filenames:
                    sp = os.path.join(dirpath, f)
                    if os.path.islink(sp):
                        continue
                    shutil.copyfile(sp, os.path.join(out, f))
                    rep.game_files += 1
                    rep.game_original_bytes += os.path.getsize(sp)
            rep.game_stored_bytes = rep.game_original_bytes
        warnings += [p for p in check_tree(os.path.join(tmp, CONSOLE_SD)) if p.startswith("warning")]
        rep.warnings = warnings
        rep.files, rep.sd_bytes = _tree_totals(os.path.join(tmp, CONSOLE_SD))
        rep.nro_bytes = os.path.getsize(nro)
        nro_sha = _sha256(nro)
        created = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        manifest = {
            "kind": CONSOLE_KIND,
            "layout": "switch-sd/switch/ngb-switch (copy the contents of switch-sd/ to the SD card root)",
            "created_at": created,
            "nro_sha256": nro_sha,
            "nro_bytes": rep.nro_bytes,
            "game_files": "zpack" if compress else "copy",
            "game_compression": packed,
            "game_file_count": rep.game_files,
            "game_original_bytes": rep.game_original_bytes,
            "game_stored_bytes": rep.game_stored_bytes,
            "sd_files": rep.files,
            "sd_bytes": rep.sd_bytes,
            "provenance": provenance or {},
            "warnings": warnings,
        }
        with open(os.path.join(tmp, "MANIFEST.json"), "w", encoding="utf-8") as fh:
            json.dump(manifest, fh, indent=2)
        with open(os.path.join(tmp, "INSTALL.txt"), "w", encoding="utf-8", newline="\r\n") as fh:
            fh.write(INSTALL.format(created=created, nro_bytes=rep.nro_bytes, nro_sha=nro_sha,
                                    game_mode="zpack containers (ADR 0020)" if compress else "plain copies"))
        # Swap in: only the names this tool owns are replaced, the manifest last, so the old manifest still vouches
        # for switch-sd/ if the swap is interrupted.
        for name in CONSOLE_OWNED:
            dst = os.path.join(package_dir, name)
            if os.path.isdir(dst) and not os.path.islink(dst):
                shutil.rmtree(dst)
            elif os.path.lexists(dst):
                os.unlink(dst)
            os.replace(os.path.join(tmp, name), dst)
        os.rmdir(tmp)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return rep
