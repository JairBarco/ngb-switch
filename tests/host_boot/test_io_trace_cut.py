#!/usr/bin/env python3 -I
# SPDX-License-Identifier: GPL-3.0-or-later
"""tools/host-boot/io-trace-cut.py on a synthetic trace: scene cuts at write bursts, per-segment sums, --at."""
import importlib.machinery, importlib.util, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "..", "tools", "host-boot", "io-trace-cut.py")
loader = importlib.machinery.SourceFileLoader("cut", TOOL)
spec = importlib.util.spec_from_loader("cut", loader)
cut = importlib.util.module_from_spec(spec)
loader.exec_module(cut)

LINES = """# header
500000000 100.0 open t0 38000.0 0 0 10 ok r/game/a.afs
600000000 200.0 read t0 5000.0 0 100 100 ok r/game/a.afs
1000000000 300.0 write t0 1000.0 0 50 50 ok r/cache/Z/first.ins
20000000000 1000.0 stat t0 10000.0 0 0 0 ok r/cache/Z
20000000000 1100.0 open t0 80000.0 0 0 0 ok r/cache/Z/lvl.afs
20100000000 1200.0 write t0 1000.0 0 0 2000000 ok r/cache/Z/lvl.afs
20200000000 1300.0 write t0 1000.0 2000000 0 2000000 ok r/cache/Z/lvl.afs
30000000000 5000.0 read t0 1000.0 0 10 10 ok r/game/b.afs
"""
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL", what)


with tempfile.TemporaryDirectory() as d:
    p = os.path.join(d, "t.txt")
    open(p, "w").write(LINES)
    rows = cut.parse(p)
    check(len(rows) == 8, "parse rows")
    bounds = cut.cuts_from_writes(rows, 5.0)
    check(bounds == [20.0], "bounds %r" % bounds)  # the burst at 1.0 s is boot
    segs = cut.cut(rows, bounds)
    a, b = cut.summarize(0, segs[0]), cut.summarize(1, segs[1])
    check(a["ops"] == 3 and a["opens"] == 1 and a["open_max_ms"] == 38.0, "seg0 %r" % a)
    check(b["ops"] == 5 and abs(b["write_mb"] - 4.0) < 1e-9 and b["files"] == ["lvl.afs"], "seg1 %r" % b)
    check(abs((b["w1"] - b["w0"]) - 4.001) < 1e-6, "wall span %r" % (b["w1"] - b["w0"]))
    check(len(cut.cut(rows, [0.9, 25.0])) == 3, "--at")
    out = subprocess.run([sys.executable, "-I", TOOL, p], capture_output=True, text=True)
    check(out.returncode == 0 and "lvl.afs" in out.stdout, "cli")
print("io_trace_cut: %d failed" % fails)
sys.exit(1 if fails else 0)
