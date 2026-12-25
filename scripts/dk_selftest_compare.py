#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compares the self-test chain's modes against the Vulkan reference mode (RC13 deko3d plan, Phase 0 P6).

Input: the founder's "Export logs" file (ngb-logs-<stamp>.txt) or the SD card's selftest/selftest.log, one or more.
The console's self-test (src/platform/selftest_session.cpp) writes, per checkpoint, a SELFTEST line (64-bit average hash
of an 8x8 luma thumbnail, FNV of the 16x16 tile means) and a SELFTEST_TILES line (32x32 tile luma means, decimal), plus
start/end/backend lines per mode and a chain=done summary. All numbers; no frame leaves the console.

Each mode is compared with the reference mode (default M1, the Vulkan route on the same console; the Mac is never the
reference: driver and compiler differ) checkpoint by checkpoint: the share of tiles whose mean differs by more than
--mean-tol, and the Hamming distance of the hashes. A checkpoint passes "tight" (--tight tiles share, --tight-hash
bits) or "loose"; a mode passes when its run ended with result=pass and every shared checkpoint is within the chosen
level. M0 (forced deko3d failure) has no frames to compare: it passes on its own result (the Vulkan fallback).

Usage: dk_selftest_compare.py <file> [<file> ...] [--ref M1] [--level loose|tight] [--mean-tol 8]
                              [--loose 0.10] [--loose-hash 12] [--tight 0.02] [--tight-hash 4] [--json out.json]
Prints a Markdown table; exit 0 when every mode passes, 1 when one fails, 2 on bad input.
"""
import argparse
import json
import os
import re
import sys
from typing import Dict, List, NamedTuple, Optional, Tuple

CHECK = re.compile(r"\bSELFTEST mode=(\S+) flip=(\d+) size=(\d+)x(\d+) tiles=(\d+)x(\d+) ahash=([0-9a-f]{16}) means=([0-9a-f]{16})")
TILES = re.compile(r"\bSELFTEST_TILES mode=(\S+) flip=(\d+) tile=(\d+) tiles=(\d+)x(\d+) means=([\d,]+)")
START = re.compile(r"\bSELFTEST mode=(\S+) start ")
END = re.compile(r"\bSELFTEST mode=(\S+) end result=(\S+)")
BACKEND = re.compile(r'\bSELFTEST mode=(\S+) gfx_backend="(.*)"\s*$')   # the line itself holds quotes
READFAIL = re.compile(r"\bSELFTEST mode=(\S+) flip=(\d+) read=fail")
DONE = re.compile(r"\bSELFTEST chain=done results=(\S*)")


class Checkpoint(NamedTuple):
    size: Tuple[int, int]
    ahash: int
    means_fnv: str
    tile: int = 0
    tiles: Tuple[int, int] = (0, 0)
    means: Tuple[int, ...] = ()


class Mode:
    def __init__(self, mid: str):
        self.id = mid
        self.result = ""
        self.backend = ""
        self.read_fail = 0
        self.checkpoints: Dict[int, Checkpoint] = {}


class CompareError(Exception):
    pass


def parse(texts: List[str]) -> Tuple[Dict[str, Mode], str]:
    """Modes by id; a later run of a mode (a newer chain in a later file or further down) replaces the earlier one."""
    modes: Dict[str, Mode] = {}
    done = ""
    for text in texts:
        for line in text.splitlines():
            m = START.search(line)
            if m:
                modes[m.group(1)] = Mode(m.group(1))
                continue
            m = CHECK.search(line)
            if m:
                md = modes.setdefault(m.group(1), Mode(m.group(1)))
                md.checkpoints[int(m.group(2))] = Checkpoint((int(m.group(3)), int(m.group(4))), int(m.group(7), 16), m.group(8))
                continue
            m = TILES.search(line)
            if m:
                md = modes.setdefault(m.group(1), Mode(m.group(1)))
                f = int(m.group(2))
                tx, ty = int(m.group(4)), int(m.group(5))
                means = tuple(int(v) for v in m.group(6).split(",") if v)
                if len(means) != tx * ty:
                    raise CompareError(f"SELFTEST_TILES mode={md.id} flip={f}: {len(means)} means for {tx}x{ty} tiles")
                base = md.checkpoints.get(f, Checkpoint((0, 0), 0, ""))
                md.checkpoints[f] = base._replace(tile=int(m.group(3)), tiles=(tx, ty), means=means)
                continue
            m = END.search(line)
            if m:
                modes.setdefault(m.group(1), Mode(m.group(1))).result = m.group(2)
                continue
            m = BACKEND.search(line)
            if m:
                modes.setdefault(m.group(1), Mode(m.group(1))).backend = m.group(2)
                continue
            m = READFAIL.search(line)
            if m:
                modes.setdefault(m.group(1), Mode(m.group(1))).read_fail += 1
                continue
            m = DONE.search(line)
            if m:
                done = m.group(1)
    # A mode with a start line but no end line crashed or hung (the chain's own state says fail:crash-or-hang).
    for kv in done.split(","):
        if "=" in kv:
            mid, res = kv.split("=", 1)
            if mid in modes and not modes[mid].result:
                modes[mid].result = res
    return modes, done


class CheckResult(NamedTuple):
    flip: int
    tiles_over: float
    hash_distance: int
    level: str   # tight / loose / fail / size


def compare_checkpoint(a: Checkpoint, b: Checkpoint, mean_tol: int, lim: Dict[str, float]) -> Tuple[float, int, str]:
    dist = bin(a.ahash ^ b.ahash).count("1")
    if a.size != b.size or (a.means and b.means and a.tiles != b.tiles):
        return 1.0, dist, "size"
    if a.means and b.means:
        over = sum(1 for x, y in zip(a.means, b.means) if abs(x - y) > mean_tol) / float(len(a.means))
    else:   # no tile line: the hashes only (identical means FNV = identical 16x16 tile means)
        over = 0.0 if a.means_fnv == b.means_fnv else 1.0 if dist > lim["loose_hash"] else lim["loose"]
    if over <= lim["tight"] and dist <= lim["tight_hash"]:
        level = "tight"
    elif over <= lim["loose"] and dist <= lim["loose_hash"]:
        level = "loose"
    else:
        level = "fail"
    return round(over, 4), dist, level


def compare(modes: Dict[str, Mode], ref: str, level: str, mean_tol: int, lim: Dict[str, float]) -> List[Dict[str, object]]:
    if ref not in modes or not modes[ref].checkpoints:
        raise CompareError(f"reference mode {ref} has no checkpoints in the input")
    r = modes[ref]
    rows = []
    for mid in sorted(modes):
        md = modes[mid]
        row: Dict[str, object] = {"mode": mid, "result": md.result or "missing", "backend": md.backend, "read_fail": md.read_fail}
        checks: List[CheckResult] = []
        if mid != ref:
            for f in sorted(set(md.checkpoints) & set(r.checkpoints)):
                over, dist, lv = compare_checkpoint(md.checkpoints[f], r.checkpoints[f], mean_tol, lim)
                checks.append(CheckResult(f, over, dist, lv))
        row["checkpoints"] = [c._asdict() for c in checks]
        row["missing"] = sorted(set(r.checkpoints) - set(md.checkpoints)) if mid not in (ref, "M0") else []
        ok_levels = ("tight",) if level == "tight" else ("tight", "loose")
        frames_ok = all(c.level in ok_levels for c in checks) and not row["missing"]
        if mid == ref:
            verdict = md.result == "pass"
        elif mid == "M0":
            verdict = md.result == "pass" and "active=vulkan" in md.backend
        else:
            verdict = md.result == "pass" and frames_ok and bool(checks)
        row["verdict"] = "PASS" if verdict else "FAIL"
        row["worst_tiles_over"] = max((c.tiles_over for c in checks), default=0.0)
        row["worst_hash"] = max((c.hash_distance for c in checks), default=0)
        rows.append(row)
    return rows


def table(rows: List[Dict[str, object]], ref: str, level: str) -> str:
    out = [f"Reference {ref}, level {level}.", "", "| Mode | Verdict | Run result | Checkpoints | Worst tiles over | Worst hash bits | Notes |",
           "|---|---|---|---|---|---|---|"]
    for r in rows:
        cps = r["checkpoints"]
        lv = ",".join(sorted({c["level"] for c in cps})) if cps else ("reference" if r["mode"] == ref else "-")
        notes = []
        if r["missing"]:
            notes.append("missing flips " + ",".join(str(f) for f in r["missing"]))
        if r["read_fail"]:
            notes.append(f"{r['read_fail']} read failures")
        if r["mode"] == "M0":
            notes.append("fallback " + ("seen" if "active=vulkan" in str(r["backend"]) else "NOT seen"))
        out.append(f"| {r['mode']} | {r['verdict']} | {r['result']} | {len(cps)} ({lv}) | {r['worst_tiles_over']:.3f} | "
                   f"{r['worst_hash']} | {'; '.join(notes)} |")
    return "\n".join(out)


def read_inputs(paths: List[str]) -> List[str]:
    texts = []
    for p in paths:
        rp = os.path.realpath(p) if isinstance(p, str) and p and "\0" not in p else ""
        if not rp or not os.path.isfile(rp):
            raise CompareError(f"not a file: {p}")
        with open(rp, encoding="utf-8", errors="replace") as f:  # NOSONAR checked above; read only
            texts.append(f.read())
    return texts


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("files", nargs="+")
    ap.add_argument("--ref", default="M1")
    ap.add_argument("--level", choices=("loose", "tight"), default="loose")
    ap.add_argument("--mean-tol", type=int, default=8)
    ap.add_argument("--loose", type=float, default=0.10)
    ap.add_argument("--loose-hash", type=int, default=12)
    ap.add_argument("--tight", type=float, default=0.02)
    ap.add_argument("--tight-hash", type=int, default=4)
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    lim = {"loose": a.loose, "loose_hash": a.loose_hash, "tight": a.tight, "tight_hash": a.tight_hash}
    try:
        modes, done = parse(read_inputs(a.files))
        rows = compare(modes, a.ref, a.level, a.mean_tol, lim)
        if a.json:
            out = os.path.realpath(a.json)
            if not os.path.isdir(os.path.dirname(out)):
                raise CompareError(f"folder missing: {out}")
            with open(out, "w", encoding="utf-8") as f:  # NOSONAR folder checked above
                json.dump({"ref": a.ref, "level": a.level, "chain": done, "modes": rows}, f, indent=1)
    except CompareError as e:
        print(f"dk-selftest-compare: {e}", file=sys.stderr)
        return 2
    print(table(rows, a.ref, a.level))
    failed = [r["mode"] for r in rows if r["verdict"] != "PASS"]
    print(f"\ndk-selftest-compare: {'FAIL' if failed else 'PASS'} modes={len(rows)} failed={','.join(failed) or '-'} chain={done or 'not done'}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
