"""Map the harness's MMIO fault sites to lifted functions (lifter feedback loop of ADR 0018; ADR 0021 PERF-11).

Input: the file a host run writes with NGB_MMIO_SITES_OUT=<file> (src/recomp_rt/rt_boot.cpp): one line per faulting
host pc, `<offset from the executable's load address, hex> <count> <guest address> <write>`, and the binary of that
run. Output: the lifted functions holding those pcs, which apply-annotations rewrites with guarded accessors
(mmioclassify.py).

Library only, no command line (MMIO-CLI, standing policy, same rule as ZPACK-1): the only caller is the `ngb build`
stage apply-annotations (build.py `_mmio_options`, NGB_MMIO_SITES + NGB_MMIO_SITES_BINARY), which refuses paths
inside this repository or any git work tree before it calls in here.

Attribution is by the binary's symbol table (`nm -n`): the function is the nearest lifted symbol (`sub_<VA>`,
`ngb_orig_<VA>`) at or below the pc. Build the profiling run with GEN_OPT="-O2 -fno-inline" so a fault inside a small
function the compiler inlined into its caller is not charged to the caller. Sites that land in runtime code (not a
lifted symbol) are counted and dropped.

Both files name game code locations: keep them in the local build folder, never in the repository.
"""
from __future__ import annotations

import os
import re
import subprocess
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
        try:
            if len(f) < 2:
                raise ValueError("expected `<offset> <count> ...`")
            out.append((int(f[0], 16), int(f[1])))
        except ValueError as e:
            raise ValueError("fault-site line %r: %s" % (ln[:80], e)) from None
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


def read_symbols(binary: str) -> str:
    """`nm -n` of a binary the caller has already validated (an absolute path outside the repository)."""
    if not os.path.isabs(binary) or not os.path.isfile(binary):
        raise ValueError("%s is not an absolute path to a file" % binary)
    # "--" ends the options: the path is never read as an nm option.
    return subprocess.run(["nm", "-n", "--", binary], check=True, capture_output=True, text=True).stdout


def function_vas(sites_text: str, nm_text: str) -> Dict:
    """resolve() over the text of an NGB_MMIO_SITES_OUT file and the binary's `nm -n` output."""
    return resolve(parse_sites(sites_text), *parse_nm(nm_text))
