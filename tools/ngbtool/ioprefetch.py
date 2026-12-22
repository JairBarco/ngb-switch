# SPDX-License-Identifier: GPL-3.0-or-later
"""`ngb io-prefetch-list`: turn a local I/O trace into the recorded prefetch list (ADR 0030 item (m)).

The runtime writes the trace when NGB_IO_TRACE=<file> is set (src/kshim/file_io.cpp): "F <id> <path below the SD
root>" names a file, "R <guest_ns> <id> <offset> <length> <got> <blocked_ns> <S|A>" is one guest read. Both the
trace and the list hold game file names and the game's access order: they are game-derived, stay on your machine (or
your SD card, next to the game folder as ngb-io-prefetch.txt) and are never committed, shipped or uploaded.

The list is the first-touch order of (file, block) pairs below the game folder, one "<path>\\t<block>" per line, the
format src/kshim/io_prefetch.hpp (PatternList) reads. A "#scene" line starts a new segment (rc11 scene prefetch): a
first-touch read that comes --scene-gap-ms of guest time after the previous one, usually the next scene or zone load.
"""
import os
from typing import Iterable, List, Tuple

from . import paths

EXIT_OK, EXIT_ERROR = 0, 2
DEFAULT_SHIFT = 17  # zpack block size, 128 KiB (ADR 0020)
DEFAULT_SCENE_GAP_MS = 1000  # the runtime learner's default (KernelConfig::io_scene_gap_ms)
SCENE = ("#scene", -1)  # a segment mark in build_list's output


class TraceError(Exception):
    pass


def build_list(lines: Iterable[str], block_shift: int = DEFAULT_SHIFT, game_dir: str = "game",
               scene_gap_ms: int = 0) -> List[Tuple[str, int]]:
    """First-touch (path relative to the game folder, block) pairs, in trace order. With scene_gap_ms, a SCENE entry
    goes before a first-touch pair that comes at least that long (guest time) after the previous one."""
    names = {}
    seen = set()
    out: List[Tuple[str, int]] = []
    last_ns = None
    gap_ns = scene_gap_ms * 1000000
    prefix = game_dir.rstrip("/") + "/"
    for n, raw in enumerate(lines, 1):
        line = raw.rstrip("\n")
        if not line or line.startswith("#"):
            continue
        f = line.split(" ")
        if f[0] == "F":
            if len(f) < 3:
                raise TraceError("line %d: expected F <id> <path>" % n)
            names[f[1]] = line.split(" ", 2)[2]
        elif f[0] == "R":
            if len(f) < 6:
                raise TraceError("line %d: expected R <guest_ns> <id> <offset> <length> <got> ..." % n)
            path = names.get(f[2])
            if path is None:
                raise TraceError("line %d: file id %s was never named" % (n, f[2]))
            if not path.startswith(prefix):
                continue  # saves, caches: not game files
            try:
                t_ns, off, got = int(f[1]), int(f[3]), int(f[5])
            except ValueError:
                raise TraceError("line %d: bad number" % n)
            if got <= 0:
                continue
            rel = path[len(prefix):]
            for b in range(off >> block_shift, ((off + got - 1) >> block_shift) + 1):
                if (rel, b) not in seen:
                    if gap_ns and last_ns is not None and t_ns - last_ns >= gap_ns and out and out[-1] != SCENE:
                        out.append(SCENE)
                    last_ns = t_ns
                    seen.add((rel, b))
                    out.append((rel, b))
        elif f[0] == "C":
            continue  # overlapped completion timing
        else:
            raise TraceError("line %d: unknown record %r" % (n, f[0]))
    return out


def format_list(items: List[Tuple[str, int]]) -> str:
    head = "# ngb io prefetch list v1: game-derived, local only (never commit or share). <path>\\t<block>\n"
    return head + "".join("#scene\n" if (p, b) == SCENE else "%s\t%d\n" % (p, b) for p, b in items)


def cmd_io_prefetch_list(a) -> int:
    try:
        out = paths.require_outside_repo(a.out, "the prefetch list")
        paths.require_outside_repo(a.trace, "the trace")
    except paths.OutsideRepoError as e:
        print("io-prefetch-list: %s" % e)
        return EXIT_ERROR
    try:
        with open(a.trace, "r", encoding="utf-8", errors="replace") as fh:
            items = build_list(fh, a.block_shift, scene_gap_ms=a.scene_gap_ms)
    except (OSError, TraceError) as e:
        print("io-prefetch-list: %s" % e)
        return EXIT_ERROR
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    with open(out, "w", encoding="utf-8") as fh:
        fh.write(format_list(items))
    pairs = [i for i in items if i != SCENE]
    print("io-prefetch-list: %d blocks from %d files, %d scenes -> %s"
          % (len(pairs), len({p for p, _ in pairs}), len(items) - len(pairs) + 1, out))
    return EXIT_OK


def register(sub) -> None:
    """Adds the `io-prefetch-list` sub-command to the `ngb` parser."""
    s = sub.add_parser("io-prefetch-list", help="make the recorded zpack prefetch list from your own I/O trace",
                       description="Reads a trace written with NGB_IO_TRACE during your own scripted run and writes "
                                   "the first-touch (file, block) order. Both files are game-derived: keep them "
                                   "outside any repository (the list goes next to the game folder on the SD card as "
                                   "ngb-io-prefetch.txt). Exit codes: 0 written, 2 error.")
    s.add_argument("--trace", required=True, help="trace file (outside the repository)")
    s.add_argument("--out", required=True, help="list to write (outside the repository)")
    s.add_argument("--block-shift", type=int, default=DEFAULT_SHIFT, help="zpack block shift (default: %(default)s)")
    s.add_argument("--scene-gap-ms", type=int, default=DEFAULT_SCENE_GAP_MS,
                   help="start a scene segment after this much guest time without a first-touch read "
                        "(0 = no segments; default: %(default)s)")
    s.set_defaults(func=cmd_io_prefetch_list)
