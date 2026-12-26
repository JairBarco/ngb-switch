#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""Cut an NGB_HOST_IO_TRACE file (tools/host-boot/io_model_vfs.hpp) into scene segments and report each one.

A scene switch shows up as a burst of writes (the game copies the level's packs to Z:). By default a segment starts at
the first write of each burst; bursts are separated by more than --gap guest seconds without a write. Everything before
the first burst after --gap seconds is segment 0 (the boot). --at G1,G2,... cuts at explicit guest seconds instead.
Per segment: guest range, wall range and span (the load wall time), call counts, time inside the calls (including
the modelled latency), opens (count, average, max ms), bytes read and written, and the files written.
The trace names game files: keep it and the output under ~/ngb-local.   usage: io-trace-cut.py <trace> [--gap S] [--at G,..]
"""
import os
import sys
import tempfile

_ALLOWED_ROOTS = tuple(os.path.realpath(r) for r in (os.path.expanduser("~"), tempfile.gettempdir(), "/tmp"))  # NOSONAR read-only allow-list of roots


def checked_path(p):
    """The one place the CLI path is validated (as tools/stability/stability.py): real path, no NUL, under the home or temp folder."""
    if not isinstance(p, str) or not p.strip() or "\0" in p:
        raise SystemExit("io-trace-cut: empty or invalid path")
    rp = os.path.realpath(os.path.expanduser(p))
    if not any(rp == r or rp.startswith(r + os.sep) for r in _ALLOWED_ROOTS):
        raise SystemExit("io-trace-cut: %s is outside the home and temp folders" % rp)
    return rp


def parse(path):
    rows = []
    with open(checked_path(path), encoding="utf-8", errors="replace") as f:  # NOSONAR validated by checked_path
        for line in f:
            if line.startswith("#") or not line.strip():
                continue
            p = line.rstrip("\n").split(" ", 9)
            if len(p) < 10:
                continue
            try:
                rows.append({"g": int(p[0]) / 1e9, "w": float(p[1]) / 1e3, "op": p[2], "tid": p[3], "dur": float(p[4]) / 1e6,
                             "off": int(p[5]), "len": int(p[6]), "got": int(p[7]), "err": p[8], "path": p[9]})
            except ValueError:
                continue
    return rows


def cuts_from_writes(rows, gap):
    """Guest time of each burst: the first call on the file the burst writes first (its stat or open precedes the write)."""
    first_seen = {}
    for r in rows:
        first_seen.setdefault(r["path"], r["g"])
    cuts, last = [], None
    for r in rows:
        if r["op"] != "write":
            continue
        if last is None or r["g"] - last > gap:
            cuts.append(min(first_seen[r["path"]], r["g"]))
        last = r["g"]
    return [c for c in cuts if c > gap]  # a burst in the first --gap seconds (title meta, save image) is boot, not a scene


def cut(rows, bounds):
    segs = [[] for _ in range(len(bounds) + 1)]
    for r in rows:
        i = 0
        while i < len(bounds) and r["g"] >= bounds[i]:
            i += 1
        segs[i].append(r)
    return segs


def summarize(i, rs):
    if not rs:
        return None
    opens = [r["dur"] for r in rs if r["op"] == "open"]
    written = []
    for r in rs:
        if r["op"] == "write" and r["path"] not in written:
            written.append(r["path"])
    return {
        "seg": i, "g0": rs[0]["g"], "g1": rs[-1]["g"], "w0": rs[0]["w"], "w1": rs[-1]["w"] + rs[-1]["dur"],
        "ops": len(rs), "io_s": sum(r["dur"] for r in rs), "opens": len(opens),
        "open_avg_ms": 1e3 * sum(opens) / len(opens) if opens else 0, "open_max_ms": 1e3 * max(opens) if opens else 0,
        "stat": sum(r["op"] == "stat" for r in rs), "dir": sum(r["op"] == "dir" for r in rs),
        "read_mb": sum(r["got"] for r in rs if r["op"] == "read") / 1e6,
        "write_mb": sum(r["got"] for r in rs if r["op"] == "write") / 1e6,
        "files": [p.rsplit("/", 1)[-1] for p in written],
    }


def main(argv):
    if not argv or argv[0] in ("-h", "--help"):
        print(__doc__)
        return 2
    path, gap, at = argv[0], 5.0, None
    i = 1
    while i < len(argv):
        if argv[i] == "--gap" and i + 1 < len(argv):
            gap = float(argv[i + 1]); i += 2
        elif argv[i] == "--at" and i + 1 < len(argv):
            at = sorted(float(x) for x in argv[i + 1].split(",") if x); i += 2
        else:
            print("unknown argument", argv[i]); return 2
    rows = parse(path)
    if not rows:
        print("no trace lines"); return 1
    bounds = at if at is not None else cuts_from_writes(rows, gap)
    print("seg  guest_s            wall_s             wall_span_s  ops   io_s   opens avg_ms  max_ms  stat  dir  readMB writeMB  written")
    for i, rs in enumerate(cut(rows, bounds)):
        s = summarize(i, rs)
        if not s:
            continue
        files = ",".join(s["files"][:3]) + ("..(%d)" % len(s["files"]) if len(s["files"]) > 3 else "")
        print("%3d  %7.1f-%-8.1f  %7.1f-%-8.1f  %9.1f  %5d  %5.1f  %5d %6.1f %7.0f  %4d %4d  %6.1f %6.1f  %s" % (
            s["seg"], s["g0"], s["g1"], s["w0"], s["w1"], s["w1"] - s["w0"], s["ops"], s["io_s"], s["opens"],
            s["open_avg_ms"], s["open_max_ms"], s["stat"], s["dir"], s["read_mb"], s["write_mb"], files))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
