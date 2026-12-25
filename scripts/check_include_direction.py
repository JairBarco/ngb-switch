#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Include-direction check for the Lex layers (ADR 0048, audit R01). Standard library only, read-only.

Maps every file under src/ to a layer (LAYER_RULES, longest prefix wins) and reports includes that point the wrong
way:  lex-core -> core only | xbox-hw -> core, xbox-hw | platform-switch -> core, xbox-hw, platform-switch |
game-ngb -> any;  libnx/deko3d headers only in platform-switch;  Vulkan headers only in platform-switch (today's
violations are in the baseline until the inversions of ADR 0048 steps 6/10 land).

  scripts/check_include_direction.py                 report mode (default): print a summary, exit 0
  scripts/check_include_direction.py --enforce       exit 1 when an edge is not in the baseline
  scripts/check_include_direction.py --write-baseline  rewrite scripts/include_direction_baseline.txt from the tree
Baseline lines are "<from file> -> <to file or header>"; it only ever shrinks.
"""
import argparse
import os
import re
import sys

ROOT = os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
BASELINE = os.path.join(ROOT, "scripts", "include_direction_baseline.txt")

CORE, PLAT, XBOX, GAME = "lex-core", "platform-switch", "xbox-hw", "game-ngb"
# Longest matching prefix wins. Directory-level mapping with the per-file splits ADR 0048 names ("What moves where").
LAYER_RULES = [
    ("src/sched/", CORE), ("src/kshim/", CORE), ("src/core/", CORE), ("src/settings/", CORE), ("src/glue/", CORE),
    ("src/perf/", CORE), ("src/recomp_rt/", CORE), ("src/platform/", CORE), ("src/devices/", CORE),
    ("src/switch/", PLAT), ("src/present/", PLAT), ("src/overlay/", PLAT),
    ("src/pgraph/", XBOX), ("src/gfx/", XBOX),
    ("src/platform/perf_config.", PLAT), ("src/platform/overclock.", PLAT), ("src/platform/applet_state.", PLAT),
    ("src/platform/quit_policy.", PLAT), ("src/platform/thread_cores.", PLAT),
    ("src/platform/audio_", XBOX), ("src/platform/adpcm_xbox.", XBOX), ("src/platform/xbox_pad_bridge.", XBOX),
    ("src/devices/nv2a.", XBOX), ("src/devices/apu", XBOX), ("src/devices/ac97.", XBOX),
    ("src/devices/usb_ohci.", XBOX), ("src/devices/xid_gamepad.", XBOX), ("src/devices/pusher_guard.", XBOX),
    ("src/devices/xbox_devices.", XBOX),
    ("src/platform/skip_intro.", GAME), ("src/switch/boot/game_ngb.", GAME), ("src/recomp_rt/game_speed.", GAME), ("src/recomp_rt/ngb_mv", GAME),
    ("src/recomp_rt/ngb_hk.", GAME),
]
ALLOWED = {
    CORE: {CORE},
    XBOX: {CORE, XBOX},
    PLAT: {CORE, XBOX, PLAT},
    GAME: {CORE, XBOX, PLAT, GAME},
}
EXTERNAL = [(re.compile(r"^(switch\.h|switch/|deko3d\.h)"), "libnx/deko3d header"),
            (re.compile(r"^vulkan/"), "Vulkan header")]
INC = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)
EXT = (".c", ".cc", ".cpp", ".h", ".hpp")


def layer_of(rel):
    best, best_len = None, -1
    for prefix, layer in LAYER_RULES:
        if rel.startswith(prefix) and len(prefix) > best_len:
            best, best_len = layer, len(prefix)
    return best


def source_files(root=ROOT):
    out = []
    for d, _, names in os.walk(os.path.join(root, "src")):
        for n in names:
            if n.endswith(EXT):
                out.append(os.path.relpath(os.path.join(d, n), root).replace(os.sep, "/"))
    return sorted(out)


def resolve(root, files, frm, name):
    """Repo-relative file an include refers to, or None (system header, or not under src/)."""
    cand = os.path.normpath(os.path.join(os.path.dirname(frm), name)).replace(os.sep, "/")
    if cand in files:
        return cand
    hits = [f for f in files if f == "src/" + name or f.endswith("/include/" + name)]
    return hits[0] if len(hits) == 1 else None


def violations(root=ROOT):
    """Sorted list of (from_file, target, reason) for every wrong-way include."""
    files = set(source_files(root))
    bad = []
    for frm in sorted(files):
        fl = layer_of(frm)
        if fl is None:
            continue
        with open(os.path.join(root, frm), encoding="utf-8", errors="replace") as fh:
            text = fh.read()
        for kind, name in INC.findall(text):
            tgt = resolve(root, files, frm, name) if kind == '"' or "/" in name else None
            if tgt is None:
                if fl != PLAT:
                    for rx, what in EXTERNAL:
                        if rx.match(name):
                            bad.append((frm, name, "%s in %s (only platform-switch)" % (what, fl)))
                continue
            tl = layer_of(tgt)
            if tl is not None and tl not in ALLOWED[fl]:
                bad.append((frm, tgt, "%s includes %s (%s)" % (fl, tl, "no layer includes game-ngb" if tl == GAME
                                                              else "wrong direction")))
    return bad


def read_baseline(path=BASELINE):
    if not os.path.isfile(path):
        return set()
    with open(path, encoding="utf-8") as fh:
        return {l.rstrip("\n") for l in fh if l.strip() and not l.startswith("#")}


def edge(v):
    return "%s -> %s" % (v[0], v[1])


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--enforce", action="store_true", help="exit 1 on an edge that is not in the baseline")
    ap.add_argument("--write-baseline", action="store_true")
    a = ap.parse_args(argv)
    bad = violations()
    if a.write_baseline:
        with open(BASELINE, "w", encoding="utf-8") as fh:
            fh.write("# Existing wrong-direction includes (ADR 0048). Only ever shrinks; regenerate with --write-baseline.\n")
            for v in bad:
                fh.write(edge(v) + "\n")
        print("wrote %d edges to %s" % (len(bad), os.path.relpath(BASELINE, ROOT)))
        return 0
    base = read_baseline()
    new = [v for v in bad if edge(v) not in base]
    gone = sorted(base - {edge(v) for v in bad})
    print("include-direction: %d wrong-direction includes, %d in baseline, %d new, %d baseline edges now fixed"
          % (len(bad), len(bad) - len(new), len(new), len(gone)))
    for v in new:
        print("NEW  %s  [%s]" % (edge(v), v[2]))
    for g in gone:
        print("FIXED (remove from baseline) %s" % g)
    return 1 if (a.enforce and new) else 0


if __name__ == "__main__":
    sys.exit(main())
