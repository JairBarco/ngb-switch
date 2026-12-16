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
