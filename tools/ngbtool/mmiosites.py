"""Map the harness's MMIO fault sites to lifted functions (lifter feedback loop of ADR 0018; ADR 0021 PERF-11).

Input: the file a host run writes with NGB_MMIO_SITES_OUT=<file> (src/recomp_rt/rt_boot.cpp): one line per faulting
host pc, `<offset from the executable's load address, hex> <count> <guest address> <write>`, and the binary of that
run. Output: a JSON list of the lifted functions holding those pcs, as `"0x<VA>"` strings, which apply-annotations
reads through NGB_MMIO_SITES and rewrites with guarded accessors (mmioclassify.py).

Attribution is by the binary's symbol table (`nm -n`): the function is the nearest lifted symbol (`sub_<VA>`,
`ngb_orig_<VA>`) at or below the pc. Build the profiling run with GEN_OPT="-O2 -fno-inline" so a fault inside a small
function the compiler inlined into its caller is not charged to the caller. Sites that land in runtime code (not a
lifted symbol) are counted and dropped.

Both files name game code locations: keep them in the local build folder, never in the repository.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import sys
from bisect import bisect_right
from typing import Dict, List, Sequence, Tuple

LIFTED_RE = re.compile(r"^_?(?:sub|ngb_orig)_([0-9A-Fa-f]{8})$")


def parse_sites(text: str) -> List[Tuple[int, int]]:
    """(offset, count) per line of an NGB_MMIO_SITES_OUT file."""
    out = []
    for ln in text.splitlines():
        ln = ln.strip()
        if not ln or ln.startswith("#"):
            continue
        f = ln.split()
        out.append((int(f[0], 16), int(f[1])))
    return out


def parse_nm(text: str) -> Tuple[int, List[Tuple[int, str]]]:
    """(load base the offsets are relative to, sorted text symbols) from `nm -n` output. On macOS the offsets are
    from the Mach-O header, whose address `__mh_execute_header` gives; on Linux PIE they are link addresses (base 0)."""
    base, syms = 0, []
    for ln in text.splitlines():
        f = ln.split()
        if len(f) != 3:
            continue
        try:
            addr = int(f[0], 16)
        except ValueError:
            continue
        if f[2] in ("__mh_execute_header", "_mh_execute_header"):
            base = addr
        if f[1] in "tT":
            syms.append((addr, f[2]))
    syms.sort()
    return base, syms


def resolve(sites: Sequence[Tuple[int, int]], base: int, syms: Sequence[Tuple[int, str]]) -> Dict:
    """Lifted function VAs for the sites, and counts of what was attributed (faults, not addresses)."""
    addrs = [a for a, _ in syms]
    vas: Dict[int, int] = {}
    lifted_faults = other_faults = 0
    for off, n in sites:
        i = bisect_right(addrs, base + off) - 1
        m = LIFTED_RE.match(syms[i][1]) if i >= 0 else None
        if m:
            va = int(m.group(1), 16)
            vas[va] = vas.get(va, 0) + n
            lifted_faults += n
        else:
            other_faults += n
    return {"functions": sorted(vas), "faults_in_lifted": lifted_faults, "faults_elsewhere": other_faults}


def main(argv: Sequence[str]) -> int:
    if len(argv) != 3:
        sys.stderr.write("usage: python3 -m ngbtool.mmiosites <sites file> <binary> <out.json>\n")
        return 2
    sites_path, binary, out_path = (os.path.realpath(a) for a in argv)
    for p in (sites_path, binary):
        if not os.path.isfile(p):
            sys.stderr.write("mmiosites: %s is not a file\n" % p)
            return 2
    if not os.path.isdir(os.path.dirname(out_path)):
        sys.stderr.write("mmiosites: the folder of %s does not exist\n" % out_path)
        return 2
    with open(sites_path, "r", encoding="utf-8") as fh:
        sites = parse_sites(fh.read())
    # An absolute path after "--": never read as an nm option.
    nm = subprocess.run(["nm", "-n", "--", binary], check=True, capture_output=True, text=True).stdout
    r = resolve(sites, *parse_nm(nm))
    with open(out_path, "w", encoding="utf-8") as fh:
        json.dump(["0x%08X" % v for v in r["functions"]], fh, indent=1)
    print("%d site(s), %d lifted function(s); faults in lifted code %d, elsewhere %d"
          % (len(sites), len(r["functions"]), r["faults_in_lifted"], r["faults_elsewhere"]))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
