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
import re
import shutil
import subprocess
import time
from dataclasses import dataclass, field
from typing import Dict, List, Optional

from . import paths, switchbuild, zpack
from . import recipes as recipes_mod
from . import version as version_mod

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
# zpack container version `--game-files compress` writes (ADR 0034 step 8, decision ZPACK-2b): 2 (reference blocks,
# lossless, about 11 % smaller). `--zpack-version 1` is the off switch. An NRO without the v2 reader gets v1 when the
# version was not asked for explicitly.
ZPACK_DEFAULT_VERSION = 2
ZPACK_VERSIONS = (1, 2)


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
             offline: bool = False, log=None, zpack_version: Optional[int] = None) -> Report:
    """Build `<work_dir>/dist/` atomically from stage outputs. game_mode: one of GAME_MODES.

    compress writes each game file as a zpack container under the same name (tools/ngbtool/zpack.py); cache_dir and
    offline only matter when no zstd encoder is installed and zpack has to make its hash-locked virtualenv."""
    if game_mode not in GAME_MODES:
        raise PackageError("game_mode must be one of %s" % ", ".join(GAME_MODES))
    implicit_zpack = zpack_version is None
    zpack_version = check_zpack_version(zpack_version)
    work_dir = paths.require_outside_repo(work_dir, "the package output")
    if game_mode == "compress":  # the zpack virtualenv, if one is needed, must not land in a git work tree
        cache_dir = paths.require_outside_repo(cache_dir or paths.default_cache_dir(), "the zpack cache")
    nro = nro or os.path.join(work_dir, "build", NRO_NAME)
    game_files = game_files or os.path.join(work_dir, "game_files")
    if not os.path.isfile(nro):
        raise PackageError("no %s at %s: the Switch build (stage switch-build) has not produced it yet" % (NRO_NAME, nro))
    check_nro(nro)
    if implicit_zpack and zpack_version > 1 and not nro_reads_zpack(nro, zpack_version):
        zpack_version = 1  # the default only; an explicit --zpack-version 2 still fails below
    if game_mode == "compress" and zpack_version > 1 and not nro_reads_zpack(nro, zpack_version):
        raise PackageError("this %s has no %s marker: its reader cannot read zpack version %d; rebuild it"
                           % (NRO_NAME, ZPACK_MARKERS[zpack_version].decode(), zpack_version))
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
                                             offline=offline, log=log or (lambda m: None), version=zpack_version)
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
            "zpack_version": zpack_version if game_mode == "compress" else None,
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
#       INSTALL.txt            step by step: SD copy, launch, menu, settings, logs (tools/ngbtool/templates/)
#       TEST-CHECKLIST.txt     what to try on the console, how to report, NRO sha256 and size
#       MANIFEST.json          sizes, SHA-256 of every file, toolkit commit, toolchain image; no game bytes
#       switch-sd/             copy its CONTENTS to the root of the SD card
#         switch/ngb-switch/
#           ngb-switch.nro     the only copy of the NRO in the package (updates: copy just this file)
#           settings.toml      the defaults (src/settings/default_settings.toml)
#           game/              your disc files; zpack containers by default (ADR 0020), default.xbe kept as it is
#           saves/ cache/ logs/  empty; filled on the console
#
# Only the names above (plus the optional ngb-switch.nsp) are ever replaced in <package-dir>; anything else there (your disc image, for example)
# is left alone. An existing switch-sd/ is replaced only when the MANIFEST.json beside it says this tool wrote it.

CONSOLE_KIND = "ngb-console-package"
CONSOLE_SD = "switch-sd"
NSP_NAME = "ngb-switch.nsp"      # optional home-menu forwarder (forwarder.py); owned, so a stale one is never left behind
# NRO_NAME stays owned so a top-level NRO left by an older package is removed (the NRO now lives only in switch-sd/).
CONSOLE_OWNED = (CONSOLE_SD, NRO_NAME, NSP_NAME, "INSTALL.txt", "TEST-CHECKLIST.txt", "MANIFEST.json")
MANIFEST_VERSION = 2
TEMPLATE_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "templates")
SETTINGS_NAME = "settings.toml"
# Paths below switch-sd/switch/ngb-switch that the NRO resolves (src/platform/path_map.cpp: D: -> game, E: -> saves,
# X/Y/Z/C and P0 -> cache; src/switch/main.cpp and boot: settings.toml and logs/ next to the NRO). tools/tests pins them.
REQUIRED_DIRS = ("game", "saves", "cache", "logs")
# src/recomp_rt/rt_boot.cpp, game NRO built with NGB_HAVE_ZSTD. A v2 reader reads v1 containers too, so a v1 package
# accepts either marker; a v2 package needs the v2 one (ADR 0034 section 4).
ZPACK_MARKERS = {1: b"NGB-ZPACK-READER v1", 2: b"NGB-ZPACK-READER v2"}
ZPACK_MARKER = ZPACK_MARKERS[2]         # what the current rt_boot.cpp carries
DEFAULT_SETTINGS = os.path.join(paths.REPO_ROOT, "src", "settings", "default_settings.toml")
RAW_GAME_FILES = ("default.xbe",)        # read outside the VFS on the console: never packed


def check_zpack_version(version: Optional[int]) -> int:
    v = ZPACK_DEFAULT_VERSION if version is None else version
    if v not in ZPACK_VERSIONS:
        raise PackageError("zpack version must be one of %s, not %r" % (", ".join(map(str, ZPACK_VERSIONS)), version))
    return v


def nro_reads_zpack(path: str, version: int = 1) -> bool:
    """True when the .nro carries a zpack reader that reads containers of `version` (the marker string), so a
    compressed game/ will load."""
    wanted = [m for v, m in ZPACK_MARKERS.items() if v >= version]
    keep = max(len(m) for m in wanted) - 1
    tail = b""
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            window = tail + chunk
            if any(m in window for m in wanted):
                return True
            tail = chunk[-keep:]
    return False


def renderer_check(prov: Optional[dict], nro: str) -> Optional[str]:
    """None when a Vulkan build really has the GPU renderer, else why not. `prov` is the build's provenance (vulkan,
    renderer, spv_sha256); `nro` the file, whose marker string is the second witness. Used by assemble_console and
    `ngb package --verify`."""
    prov = prov or {}
    marker = switchbuild.nro_renderer(nro) if os.path.isfile(nro) else None
    if prov.get("vulkan") and prov.get("renderer") != "vulkan":
        return ("this NRO was built with --vulkan but the Vulkan renderer was off (renderer=%r): it would render on the "
                "CPU reference renderer. Rebuild after fixing the shader build (`ngb build` prints why), or set "
                "NGB_ALLOW_CPU_RENDERER=1 to package it anyway" % prov.get("renderer"))
    if prov.get("renderer") == "vulkan" and marker != "vulkan":
        return "the manifest says the Vulkan renderer but the NRO carries marker %r" % marker
    if prov.get("vulkan") and prov.get("renderer") == "vulkan" and not prov.get("spv_sha256"):
        return "a Vulkan renderer build must record the SPIR-V hash (spv_sha256); rebuild it"
    return None


LEGAL_DIR = "licenses"                    # switch-sd/switch/ngb-switch/licenses/: notices that travel with the program
LEGAL_FILES = ("NOTICES.txt", "LICENSE-GPL-3.0.txt")


def legal_texts() -> Dict[str, str]:
    """NOTICES.txt (tools/ngbtool/templates/) and the project's GPL-3.0 text (LICENSE at the repo root)."""
    with open(os.path.join(paths.REPO_ROOT, "LICENSE"), "r", encoding="utf-8") as fh:
        return {"NOTICES.txt": read_template("NOTICES.txt"), "LICENSE-GPL-3.0.txt": fh.read()}


def write_legal_files(dest: str) -> None:
    os.makedirs(dest, exist_ok=True)  # NOSONAR dest is a folder the packager just made (or the NSP's own folder)
    for name, text in legal_texts().items():
        with open(os.path.join(dest, name), "w", encoding="utf-8", newline="\r\n") as fh:  # NOSONAR fixed names under dest
            fh.write(text)


def read_template(name: str) -> str:
    with open(os.path.join(TEMPLATE_DIR, name), "r", encoding="utf-8") as fh:
        return fh.read()


def overclock_in_build(settings_dir: Optional[str] = None) -> bool:
    """True when src/settings has an overclock option (the checklist then asks to check it is Off by default)."""
    d = settings_dir or os.path.join(paths.REPO_ROOT, "src", "settings")
    try:
        for n in sorted(os.listdir(d)):
            if n.endswith((".cpp", ".hpp", ".toml")):
                with open(os.path.join(d, n), "r", encoding="utf-8", errors="replace") as fh:
                    if "overclock" in fh.read().lower():
                        return True
    except OSError:
        pass
    return False


PROFILE_OFF_LINE = b"profile = false"
PROFILE_ON_LINE = b"profile = true"
PROFILE_NOTE = ("Profiling is ON in this test build (profile = true in settings.toml): the PROF/HOT/WORST lines in\n"
                "logs/diag-NNN.txt are what we need. It adds a small sampling cost; send the whole diag file.\n"
                "If you copied only the .nro, your old settings.toml is kept and may say profile = false: turn on\n"
                "Settings > General > Profiler in logs, save, and restart the game.")
PROFILE_NOTE_OFF = "Profiling is off in this build (profile = false in settings.toml)."


def settings_bytes(template: str, profile: bool) -> bytes:
    """The settings file for the package: the defaults, with `profile = true` for console test builds (docs/perf/PROFILER.md)."""
    with open(template, "rb") as fh:
        data = fh.read()
    if profile:
        if PROFILE_OFF_LINE not in data:
            raise PackageError("the default settings file has no 'profile = false' line to switch on")
        data = data.replace(PROFILE_OFF_LINE, PROFILE_ON_LINE, 1)
    return data


def render_texts(created: str, nro_bytes: int, nro_sha: str, compressed: bool, overclock: bool,
                 profile: bool = False) -> Dict[str, str]:
    """INSTALL.txt and TEST-CHECKLIST.txt from tools/ngbtool/templates/ (placeholders @NAME@)."""
    sub = {
        "@VERSION@": version_mod.read_version(), "@BUILD_ID@": version_mod.build_id(),
        "@CREATED@": created, "@NRO_BYTES@": str(nro_bytes), "@NRO_SHA@": nro_sha,
        "@PROFILE_NOTE@": PROFILE_NOTE if profile else PROFILE_NOTE_OFF,
        "@GAME_MODE@": "zpack containers (ADR 0020)" if compressed else "plain copies",
        "@OVERCLOCK_LINE@": (
            "[ ] 10. Overclock Off by default; test Mild then Boosted; confirm restore after exit. Leave it Off for every\n"
            "                   other step, test it last and on its own, and say so in the report. The menu shows a heat,\n"
            "                   battery and stability warning; clocks must be stock again after quitting, HOME and sleep."
            if overclock else
            "[ ] 10. Overclock not in this build (there is no overclock setting). Skip."),
    }
    out = {}
    for name in ("INSTALL.txt", "TEST-CHECKLIST.txt"):
        t = read_template(name)
        for k, v in sub.items():
            t = t.replace(k, v)
        if re.search(r"@[A-Z_]+@", t):
            raise PackageError("unfilled placeholder in template %s" % name)
        out[name] = t
    return out


def file_entries(root: str, rel_files: List[str]) -> List[dict]:
    """size + sha256 per file (and for zpack containers the original size and sha256 from the header). No content."""
    out = []
    for rel in rel_files:
        p = os.path.join(root, *rel.split("/"))
        e = {"path": rel, "size": os.path.getsize(p), "sha256": _sha256(p)}
        if rel.startswith("switch-sd/switch/ngb-switch/game/") and zpack.is_container(p):
            try:
                h = zpack.read_header(p)
                e["original_size"] = h.size
                e["original_sha256"] = h.sha256.hex()
            except zpack.ZpackError:
                pass       # verify reports it; the package is still written so the problem can be looked at
        out.append(e)
    return out


def _repo_commit() -> Optional[str]:
    try:
        r = subprocess.run(["git", "-C", paths.REPO_ROOT, "rev-parse", "HEAD"], capture_output=True, text=True,
                           timeout=20)
        return r.stdout.strip() or None if r.returncode == 0 else None
    except (OSError, subprocess.SubprocessError):
        return None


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
    shader_recipes: int = 0   # recipes in cache/shader-recipes.bin (0: none shipped)
    pipeline_seed: int = 0    # bytes of cache/pipeline-seed.bin (0: none shipped)
    combiner_programs: int = 0   # programs in cache/combiner-pack-dk.bin (0: none shipped; deko3d uses the uber combiner)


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


def recipe_list(recipes) -> List[str]:
    """--recipes as given: None, one path, several paths (repeated option), or one string of paths joined by os.pathsep
    ($NGB_SHADER_RECIPES)."""
    if not recipes:
        return []
    items = [recipes] if isinstance(recipes, str) else list(recipes)
    out: List[str] = []
    for it in items:
        out.extend(p for p in str(it).split(os.pathsep) if p)
    return out


def assemble_console(package_dir: str, nro: str, game_files: str, compress: bool = True,
                     provenance: Optional[dict] = None, cache_dir: Optional[str] = None, offline: bool = False,
                     settings_template: str = DEFAULT_SETTINGS, log=None, forwarder=None,
                     zpack_version: Optional[int] = None, profile: bool = True,
                     recipes=None, pipeline_seed: Optional[str] = None,
                     combiner_pack: Optional[str] = None) -> ConsoleReport:
    """Write the console package into package_dir (outside any git work tree). compress=True packs game/ with zpack
    when the NRO can read it; an NRO without the zpack reader gets plain copies and a warning."""
    log = log or (lambda m: None)
    implicit_zpack = zpack_version is None
    zpack_version = check_zpack_version(zpack_version)
    package_dir = paths.require_outside_repo(package_dir, "--package-dir")
    if not os.path.isfile(nro):
        raise PackageError("no %s at %s: build it first (`ngb build`, stage switch-build)" % (NRO_NAME, nro))
    check_nro(nro)
    renderer_problem = renderer_check(provenance, nro)
    if renderer_problem and os.environ.get("NGB_ALLOW_CPU_RENDERER") != "1":
        raise PackageError(renderer_problem)
    if not os.path.isfile(os.path.join(game_files, "default.xbe")):
        raise PackageError("no default.xbe in %s: run the extract stage first" % game_files)
    problems = [p for p in check_tree(game_files) if p.startswith("error")]
    if problems:
        raise PackageError("the game files cannot be copied to an SD card as they are:\n  " + "\n  ".join(problems))
    src_real = os.path.realpath(game_files)
    if paths.is_within(package_dir, src_real) or paths.is_within(src_real, os.path.join(package_dir, CONSOLE_SD)):
        raise PackageError("--package-dir %s and the game files %s overlap; pick a separate folder"
                           % (package_dir, game_files))
    shipped = 0
    recipe_bytes = b""
    recipe_paths = recipe_list(recipes)
    if recipe_paths:   # rc10: shader recipe lists (Mac harness, rc10.1: also a console's recipes.bin), merged at 1x, deduped
        try:
            for rp in recipe_paths:
                recipes_mod.check(rp)
            merged, _st = recipes_mod.merge(recipe_paths)
            recipe_bytes = recipes_mod.encode(merged)
            shipped = len(merged)
        except (OSError, recipes_mod.RecipeError) as e:
            raise PackageError("bad shader recipe list: %s" % e)
    seed_bytes = 0
    if pipeline_seed:   # rc10.1: a console's VkPipelineCache blob (pipelines.bin) as the first launch's seed
        try:
            seed_bytes = recipes_mod.check_seed(pipeline_seed)
        except (OSError, recipes_mod.RecipeError) as e:
            raise PackageError("bad pipeline cache seed: %s" % e)
    if not os.path.isfile(settings_template):
        raise PackageError("the default settings file %s is missing from this checkout" % settings_template)
    warnings: List[str] = []
    if compress and implicit_zpack and zpack_version > 1 and not nro_reads_zpack(nro, zpack_version):
        zpack_version = 1
        if nro_reads_zpack(nro):
            warnings.append("warning: this ngb-switch.nro reads zpack v1 only, so game/ is written as v1 (about 11 % "
                            "larger); rebuild with `ngb build --from switch-build` for v2")
    if compress and zpack_version > 1 and not nro_reads_zpack(nro, zpack_version):
        raise PackageError("this %s has no %s marker: its reader cannot read zpack version %d; rebuild it with "
                           "`ngb build --from switch-build`" % (NRO_NAME, ZPACK_MARKERS[zpack_version].decode(), zpack_version))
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
        with open(os.path.join(app, "settings.toml"), "wb") as sf:
            sf.write(settings_bytes(settings_template, profile))
        has_nsp = bool(forwarder and forwarder.nsp)
        if has_nsp:
            shutil.copyfile(forwarder.nsp, os.path.join(tmp, NSP_NAME))
        for d in EMPTY_DIRS:
            os.makedirs(os.path.join(app, d))
        write_legal_files(os.path.join(app, "licenses"))
        if recipe_bytes:   # cache/shader-recipes.bin: read-only for the game, merged into the first-launch prewarm
            with open(os.path.join(app, "cache", recipes_mod.SHIPPED_NAME), "wb") as fh:
                fh.write(recipe_bytes)
            rep.shader_recipes = shipped
        if combiner_pack:   # cache/combiner-pack-dk.bin: the deko3d backend's specialised combiners (dkpack.py)
            from . import dkpack
            n = dkpack.pack_programs(combiner_pack)
            if n <= 0:
                raise PackageError("%s is not a combiner pack" % combiner_pack)
            shutil.copyfile(combiner_pack, os.path.join(app, "cache", dkpack.PACK_NAME))
            rep.combiner_programs = n
        if seed_bytes:   # cache/pipeline-seed.bin: loaded only when the card has no pipeline cache of this driver yet
            shutil.copyfile(pipeline_seed, os.path.join(app, "cache", recipes_mod.SEED_NAME))
            rep.pipeline_seed = seed_bytes
        game_dst = os.path.join(app, "game")
        os.makedirs(game_dst)
        if compress:
            try:
                packed = zpack.pack_tree_any(game_files, game_dst, cache_dir, offline=offline, log=log,
                                             keep_raw=RAW_GAME_FILES, version=zpack_version)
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
        texts = render_texts(created, rep.nro_bytes, nro_sha, compress, overclock_in_build(), profile)
        for name, text in texts.items():
            with open(os.path.join(tmp, name), "w", encoding="utf-8", newline="\r\n") as fh:
                fh.write(text)
        listing = ["INSTALL.txt", "TEST-CHECKLIST.txt"] + ([NSP_NAME] if has_nsp else [])
        if forwarder:
            warnings += forwarder.warnings
            rep.warnings = warnings
        for dirpath, _, files in os.walk(os.path.join(tmp, CONSOLE_SD)):
            for f in files:
                listing.append(os.path.relpath(os.path.join(dirpath, f), tmp).replace(os.sep, "/"))
        prov = dict(provenance or {})
        manifest = {
            "kind": CONSOLE_KIND,
            "name": "ngb-switch",
            "version": version_mod.read_version(),
            "git_hash": version_mod.git_short_hash(),
            "manifest_version": MANIFEST_VERSION,
            "layout": "switch-sd/switch/ngb-switch (copy the contents of switch-sd/ to the SD card root)",
            "created_at": created,
            "nro_sha256": nro_sha,
            "nro_bytes": rep.nro_bytes,
            "game_files": "zpack" if compress else "copy",
            "zpack_version": zpack_version if compress else None,
            "game_compression": packed,
            "game_file_count": rep.game_files,
            "game_original_bytes": rep.game_original_bytes,
            "game_stored_bytes": rep.game_stored_bytes,
            "sd_files": rep.files,
            "sd_bytes": rep.sd_bytes,
            "raw_game_files": list(RAW_GAME_FILES),
            "reproducibility": {
                "nro_sha256": nro_sha,
                "repo_commit": _repo_commit(),
                "toolkit_commit": prov.get("toolkit_commit"),
                "toolchain": prov.get("toolchain"),
                "toolchain_image": prov.get("toolchain_image"),
                "toolchain_image_id": prov.get("toolchain_image_id"),
                "renderer": prov.get("renderer"),
                "spv_sha256": prov.get("spv_sha256"),
                # ADR 0042: the training profile the lifted C was compiled with (its hash; None = no PGO).
                "pgo_sha256": (prov.get("pgo") or {}).get("sha256"),
            },
            "provenance": prov,
            "forwarder": ({k: v for k, v in forwarder.info.items()} if forwarder else None),
            "warnings": warnings,
            "shader_recipes": rep.shader_recipes,   # count only (the list itself is game-derived)
            "pipeline_seed": rep.pipeline_seed,     # size only (the blob is game-derived)
            "combiner_programs": rep.combiner_programs,   # count only (the pack is game-derived)
            # Hashes and sizes only (no game content); `ngb package --verify` checks every entry.
            "file_list": file_entries(tmp, sorted(listing)),
        }
        with open(os.path.join(tmp, "MANIFEST.json"), "w", encoding="utf-8") as fh:
            json.dump(manifest, fh, indent=2)
        # Swap in: only the names this tool owns are replaced, the manifest last, so the old manifest still vouches
        # for switch-sd/ if the swap is interrupted.
        for name in CONSOLE_OWNED:
            dst = os.path.join(package_dir, name)
            if os.path.isdir(dst) and not os.path.islink(dst):
                shutil.rmtree(dst)
            elif os.path.lexists(dst):
                os.unlink(dst)
            if os.path.lexists(os.path.join(tmp, name)):
                os.replace(os.path.join(tmp, name), dst)
        os.rmdir(tmp)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return rep
