# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/stall-trace on a synthetic raw profiler trace: stall frames, the cause chain (record thread, then the decoding
thread, then the guest), events, and system-library pcs in the hot list. Synthetic samples only."""
import os
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.path.join(ROOT, "scripts", "stall-trace")


def trace():
    """1 kHz. 0-1 s: 60 fps, guest pacing. 1.0-1.3 s: one 300 ms frame, 100 ms record thread in pipewait (9), 100 ms
    decoding thread in texdecode (8) with the record thread idle, 100 ms guest in a file read (10). Then 60 fps again, and
    at 5 s one 200 ms frame of lifted code (inside a function, then in a system library)."""
    out = ["# t_us guest render record io_worker prefetch compile compile_urgent guest_flips presents pc"]
    presents = 0
    for ms in range(0, 6000):
        g, r, rec, comp, pc = 3, 0, 0, 0, 0x1000
        if 1000 <= ms < 1300:
            if ms < 1100:
                g, r, rec, comp = 2, 7, 9, 1
            elif ms < 1200:
                g, r, rec = 2, 8, 0
            else:
                g, r, rec = 10, 0, 0
        elif 5000 <= ms < 5200:
            g, pc = 0, (0x2010 if ms < 5150 else 0x8000000)
        elif ms % 16 == 0:
            presents += 1
        if ms in (1300, 5200):
            presents += 1
        out.append("%d %d %d %d 0 0 %d 0 %d %d %x" % (ms * 1000, g, r, rec, comp, presents, presents, pc))
    return "\n".join(out) + "\n"


NM = """0000000100000000 T __mh_execute_header
0000000100001000 T _pacing
0000000100002000 T _loader
0000000100003000 T _last
"""


def main():
    fails = 0

    def check(ok, what):
        nonlocal fails
        if not ok:
            fails += 1
            print("FAIL: " + what)

    with tempfile.TemporaryDirectory() as d:
        t, nm = os.path.join(d, "trace.txt"), os.path.join(d, "nm.txt")
        open(t, "w").write(trace())
        open(nm, "w").write(NM)
        r = subprocess.run([sys.executable, "-I", SCRIPT, "--event-min-ms", "150", "--symbols", nm, "--frames", t],
                           capture_output=True, text=True)
        o = r.stdout
        check(r.returncode == 0, "exit code: " + r.stderr)
        check("2 stall frames >= 50 ms" in o, "two stall frames")
        check("causes over 2 events" in o, "two events")
        check("record: pipeline compile (draw wait) 100" in o, "record thread first")
        check("decode: texture hash/decode (CPU) 100" in o, "decoding thread when the record thread is idle")
        check("guest: file read (blocked) 100" in o, "guest when both render threads are idle")
        check("meanwhile: compile worker busy 100" in o, "helper threads")
        check("guest: lifted code 200" in o, "lifted frame")
        check("_loader" in o and "150 ms" in o, "hot function")
        check("(system libraries)" in o and "50 ms" in o, "system library pcs")
        r = subprocess.run([sys.executable, "-I", SCRIPT, "--from-s", "2", "--to-s", "4", t], capture_output=True, text=True)
        check(r.returncode == 0 and "0 stall frames" in r.stdout, "window without stalls")
    print("stall_trace: %s" % ("ok" if not fails else "%d failed" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
