"""`ngb profile --order`: a hot-function link order from host samples (ADR 0030 item 7, host half; ADR 0026).

The player runs their own harness (the host boot harness on their own lift, with a scripted gameplay input); this
command samples it (macOS `sample`, 1 ms) or reads sample files they already have, counts the samples that land in
each function of the harness binary (top of stack: where the instruction fetches happen), and writes, hottest first:

- `func_order.ld`   GNU ld `--section-ordering-file` for the Switch link: `make ... NGB_FUNC_ORDER=<this file>`. The
                    Makefile pins libnx's crt0 (`_start`, the NRO header) ahead of it, so `_start` stays first.
- `func_order.ld64` Apple ld64 `-order_file` for a host A/B of the same order (`NGB_HOST_LDFLAGS=-Wl,-order_file,...`).
- `func_order.tsv`  rank, samples, cumulative share, name.

Every output names functions of the player's game (lifted `sub_<VA>`), so it is game-derived: the output folder is
refused inside this repository or any git work tree, and defaults to $NGB_LOCAL/profile. Nothing here reads game
bytes; the tests use synthetic sample files.

Input formats (several files are summed):
- macOS `sample` output: the "Sort by top of stack" section; only frames `(in <binary>)` count.
- counts: one `<count> <name>` per line (`#` comments), e.g. per-function entry counts from another profiler.
Plain C identifiers (lifted functions, the C runtime) are kept as they are. `sample` prints C++ functions demangled;
with --symbols <harness binary> they are mapped back to their mangled names (nm + c++filt), which are the same
Itanium names the Switch link's sections carry (`.text._ZN...`). Names that still cannot be mapped are reported as
skipped.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, Iterable, List, Optional, Sequence, Tuple

from . import paths

EXIT_OK, EXIT_ERROR, EXIT_USAGE, EXIT_REFUSED = 0, 1, 2, 5
DEFAULT_BINARY = "ngb-host-boot"

_TOP_HEADER = "Sort by top of stack"
# NOSONAR S8786: the input is one line of a local profiler report (under 200 characters); the lazy name must stop at "(in"
_SAMPLE_ROW = re.compile(r"^\s+(?P<name>\S.*?)\s+\(in (?P<bin>[^)]+)\)\s+(?:\[[^\]]*\]\s+)?(?P<n>\d+)\s*$")
_COUNT_ROW = re.compile(r"^\s*(?P<n>\d+)\s+(?P<name>\S+)\s*$")
_C_IDENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


class ProfileError(Exception):
    pass


@dataclass
class Counts:
    by_name: Dict[str, int] = field(default_factory=dict)
    other_binaries: int = 0   # samples in other images (libc, the kernel, drivers)
    skipped_names: int = 0    # samples in functions whose name is not a C identifier (C++, `???`)

    def add(self, name: str, n: int) -> None:
        self.by_name[name] = self.by_name.get(name, 0) + n


SymbolMap = Dict[str, List[str]]



def _strip_plus_offset(name):
    """Drop a trailing " + <digits>" (a symbol offset) from a profiler row's name; linear, no regex."""
    head, sep, tail = name.rpartition("+")
    if sep and head[-1:].isspace() and tail[:1].isspace() and tail.lstrip().isdigit():
        return head.rstrip()
    return name

def demangle_map(mangled: Iterable[str], demangle: Callable[[List[str]], List[str]]) -> SymbolMap:
    """Demangled name -> mangled names (several for constructor/destructor variants), Itanium `_Z` names only."""
    names = [m for m in mangled if m.startswith("_Z")]
    out: SymbolMap = {}
    for m, d in zip(names, demangle(names)):
        if d != m:
            out.setdefault(d, []).append(m)
    return out


def binary_symbol_map(path: str, run=subprocess.run) -> SymbolMap:
    """From the harness binary's symbol table (nm; Mach-O names lose their leading underscore) through c++filt."""
    nm = run(["nm", "-U", "-j", path], capture_output=True, text=True, check=True).stdout.split()
    names = [n[1:] if n.startswith("__Z") else n for n in nm]

    def demangle(ms: List[str]) -> List[str]:
        res = run(["c++filt"], input="\n".join(ms) + "\n", capture_output=True, text=True, check=True).stdout
        return res.splitlines()
    return demangle_map(names, demangle)


def parse_sample_text(text: str, binary: str, into: Optional[Counts] = None,
                      symbols: Optional[SymbolMap] = None) -> Counts:
    """Top-of-stack counts from macOS `sample` output, for frames in `binary` only."""
    c = into or Counts()
    in_top = False
    seen = False
    for line in text.splitlines():
        if line.startswith(_TOP_HEADER):
            in_top, seen = True, True
            continue
        if not in_top:
            continue
        if not line.strip():
            if c.by_name or c.other_binaries or c.skipped_names:
                in_top = False
            continue
        m = _SAMPLE_ROW.match(line)
        if not m:
            in_top = False
            continue
        name = _strip_plus_offset(m.group("name").strip())
        n = int(m.group("n"))
        if m.group("bin") != binary:
            c.other_binaries += n
        elif _C_IDENT.match(name):
            c.add(name, n)
        elif symbols and name in symbols:
            for m in symbols[name]:
                c.add(m, n)
        else:
            c.skipped_names += n
    if not seen:
        raise ProfileError("no '%s' section: not a macOS `sample` output file" % _TOP_HEADER)
    return c


def parse_counts_text(text: str, into: Optional[Counts] = None) -> Counts:
    c = into or Counts()
    for i, line in enumerate(text.splitlines(), 1):
        s = line.split("#", 1)[0].strip()
        if not s:
            continue
        m = _COUNT_ROW.match(s)
        if not m:
            raise ProfileError("line %d: expected '<count> <name>'" % i)
        if _C_IDENT.match(m.group("name")):
            c.add(m.group("name"), int(m.group("n")))
        else:
            c.skipped_names += int(m.group("n"))
    return c


def load(files: Iterable[str], binary: str = DEFAULT_BINARY, symbols: Optional[SymbolMap] = None) -> Counts:
    c = Counts()
    for f in files:
        with open(f, "r", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
        if _TOP_HEADER in text:
            parse_sample_text(text, binary, c, symbols)
        else:
            parse_counts_text(text, c)
    return c


def rank(c: Counts, coverage: float = 1.0, min_samples: int = 1, max_functions: int = 0) -> List[Tuple[str, int]]:
    """Hottest first (ties by name, so the output is deterministic), cut at `coverage` of the binary's samples."""
    rows = sorted(((n, k) for k, n in c.by_name.items() if n >= min_samples), key=lambda t: (-t[0], t[1]))
    total = sum(c.by_name.values())
    out: List[Tuple[str, int]] = []
    acc = 0
    for n, k in rows:
        if out and total and acc / total >= coverage:
            break
        if max_functions and len(out) >= max_functions:
            break
        out.append((k, n))
        acc += n
    return out


def gnu_ld_order(ranked: Sequence[Tuple[str, int]]) -> str:
    """GNU ld --section-ordering-file text. Each function's own section (-ffunction-sections), its LTO-privatised
    copies (`<name>.lto_priv.<n>` and similar suffixes) and the `.text.hot.` variant a PGO build emits."""
    lines = ["/* Hot-function order from host samples (ngb profile --order). Game-derived: keep it local, never commit.",
             "   Use: make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_FUNC_ORDER=<this file> (crt0 is pinned ahead). */",
             ".text : {"]
    for k, _ in ranked:
        lines.append("  *(.text.%s .text.%s.* .text.hot.%s)" % (k, k, k))
    lines.append("}")
    return "\n".join(lines) + "\n"


def ld64_order(ranked: Sequence[Tuple[str, int]]) -> str:
    """Apple ld64 -order_file: Mach-O symbol names (leading underscore), one per line."""
    return "".join("_%s\n" % k for k, _ in ranked)


def tsv(ranked: Sequence[Tuple[str, int]], total: int) -> str:
    out = ["rank\tsamples\tcumulative\tname"]
    acc = 0
    for i, (k, n) in enumerate(ranked, 1):
        acc += n
        out.append("%d\t%d\t%.4f\t%s" % (i, n, acc / total if total else 0.0, k))
    return "\n".join(out) + "\n"


def write_outputs(out_dir: str, ranked: Sequence[Tuple[str, int]], total: int) -> Dict[str, str]:
    out_dir = paths.require_outside_repo(out_dir, "profile output folder")
    os.makedirs(out_dir, exist_ok=True)
    files = {"ld": os.path.join(out_dir, "func_order.ld"), "ld64": os.path.join(out_dir, "func_order.ld64"),
             "tsv": os.path.join(out_dir, "func_order.tsv")}
    for key, text in (("ld", gnu_ld_order(ranked)), ("ld64", ld64_order(ranked)), ("tsv", tsv(ranked, total))):
        with open(files[key], "w", encoding="utf-8") as fh:
            fh.write(text)
    return files


# ---- running the player's harness and sampling it (macOS) ----

def _process_table() -> List[Tuple[int, int, str]]:
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,comm="], capture_output=True, text=True, check=True).stdout
    rows = []
    for line in out.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[0].isdigit() and parts[1].isdigit():
            rows.append((int(parts[0]), int(parts[1]), parts[2]))
    return rows


def find_descendant(root_pid: int, binary: str, table: Sequence[Tuple[int, int, str]]) -> Optional[int]:
    """The newest process named `binary` in the tree under root_pid (root included), so a harness script that runs
    the binary is followed and other people's runs of the same binary are never sampled."""
    children: Dict[int, List[int]] = {}
    comm = {}
    for pid, ppid, c in table:
        children.setdefault(ppid, []).append(pid)
        comm[pid] = c
    found: List[int] = []
    stack = [root_pid]
    while stack:
        p = stack.pop()
        if os.path.basename(comm.get(p, "")) == binary:
            found.append(p)
        stack.extend(children.get(p, []))
    return max(found) if found else None


@dataclass
class Runner:
    """Process plumbing, replaceable in tests."""
    popen: Callable = subprocess.Popen
    table: Callable[[], List[Tuple[int, int, str]]] = _process_table
    run: Callable = subprocess.run
    sleep: Callable[[float], None] = time.sleep
    which: Callable[[str], Optional[str]] = shutil.which


def sample_harness(cmd: Sequence[str], out_file: str, binary: str, delay: float, duration: int, interval_ms: int,
                   find_timeout: float = 60.0, runner: Optional[Runner] = None, log=print) -> int:
    """Start the harness, wait `delay` s, sample the first `binary` process under it for `duration` s, then wait for
    the harness to finish. Returns the harness's exit code."""
    r = runner or Runner()
    sampler = r.which("sample")
    if not sampler:
        raise ProfileError("macOS `sample` not found; on another host, pass --samples with '<count> <name>' files")
    proc = r.popen(list(cmd))
    try:
        r.sleep(delay)
        pid = None
        waited = 0.0
        while pid is None:
            pid = find_descendant(proc.pid, binary, r.table())
            if pid is None:
                if proc.poll() is not None:
                    raise ProfileError("the harness exited before a '%s' process appeared" % binary)
                if waited >= find_timeout:
                    raise ProfileError("no '%s' process under the harness after %.0f s" % (binary, find_timeout))
                r.sleep(1.0)
                waited += 1.0
        log("profile: sampling %s (pid %d) for %d s every %d ms" % (binary, pid, duration, interval_ms))
        res = r.run([sampler, str(pid), str(duration), str(interval_ms), "-mayDie", "-file", out_file],
                    capture_output=True, text=True)
        if res.returncode != 0 or not os.path.exists(out_file):
            raise ProfileError("sample failed (exit %d): %s" % (res.returncode, (res.stderr or "").strip()[:200]))
    except BaseException:
        if proc.poll() is None:
            proc.terminate()
        raise
    return proc.wait()


def cmd_profile(a) -> int:
    if not a.order:
        print("ngb profile: nothing to do; pass --order (the only profile output so far)", file=sys.stderr)
        return EXIT_USAGE
    cmd = list(a.harness or [])
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    if not cmd and not a.samples:
        print("ngb profile --order: give your harness command after `--`, or --samples <file>...", file=sys.stderr)
        return EXIT_USAGE
    out_dir = a.out_dir or os.path.join(paths.ngb_local(), "profile")
    try:
        out_dir = paths.require_outside_repo(out_dir, "profile output folder")
        os.makedirs(out_dir, exist_ok=True)
        samples = list(a.samples or [])
        if cmd:
            sf = os.path.join(out_dir, "samples-%s.txt" % time.strftime("%Y%m%d-%H%M%S"))
            rc = sample_harness(cmd, sf, a.binary, a.delay, a.duration, a.interval)
            print("profile: harness exited with %d; samples in %s" % (rc, sf))
            samples.append(sf)
        symbols = binary_symbol_map(a.symbols) if a.symbols else None
        c = load(samples, a.binary, symbols)
        total = sum(c.by_name.values())
        if not total:
            raise ProfileError("no samples in '%s' functions" % a.binary)
        ranked = rank(c, a.coverage, a.min_samples, a.max_functions)
        files = write_outputs(out_dir, ranked, total)
    except paths.OutsideRepoError as e:
        print("refused: %s" % e, file=sys.stderr)
        return EXIT_REFUSED
    except (OSError, ProfileError, subprocess.SubprocessError) as e:
        print("error: %s" % e, file=sys.stderr)
        return EXIT_ERROR
    kept = sum(n for _, n in ranked)
    print("profile: %d function(s) ordered, %.1f %% of %d samples in %s (other images %d, non-C names %d)"
          % (len(ranked), 100.0 * kept / total, total, a.binary, c.other_binaries, c.skipped_names))
    print("profile: Switch link: make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_FUNC_ORDER=%s" % files["ld"])
    print("profile: host A/B:    NGB_HOST_LDFLAGS=-Wl,-order_file,%s" % files["ld64"])
    return EXIT_OK


def register(sub) -> None:
    s = sub.add_parser(
        "profile", help="hot-function link order from host samples of your own harness run (local output)",
        description="Samples your harness (macOS `sample`) or reads sample files, and writes a function order for "
                    "the Switch link (NGB_FUNC_ORDER, ADR 0026) and for a host A/B. The files name your game's "
                    "functions: they are written outside any repository (default $NGB_LOCAL/profile). Exit codes: "
                    "0 ok, 1 error, 2 usage, 5 refused (output inside a repository).",
        epilog="example: ngb profile --order --symbols ~/ngb-local/host-boot/ngb-host-boot --delay 50 "
               "--duration 20 -- ~/ngb-local/run-gameplay.sh")
    s.add_argument("--order", action="store_true", help="write func_order.ld / .ld64 / .tsv")
    s.add_argument("--out-dir", help="output folder outside any repository (default: $NGB_LOCAL/profile)")
    s.add_argument("--samples", action="append", metavar="FILE",
                   help="existing `sample` output or '<count> <name>' file (repeatable; summed)")
    s.add_argument("--symbols", metavar="BINARY",
                   help="the harness binary: map C++ functions back to their mangled (section) names via nm + c++filt")
    s.add_argument("--binary", default=DEFAULT_BINARY, help="process and image name to count (default: %(default)s)")
    s.add_argument("--delay", type=float, default=30.0, help="seconds after starting the harness before sampling")
    s.add_argument("--duration", type=int, default=20, help="sampling seconds (default: %(default)s)")
    s.add_argument("--interval", type=int, default=1, help="sampling interval in ms (default: %(default)s)")
    s.add_argument("--coverage", type=float, default=1.0,
                   help="keep the hottest functions up to this share of samples (default: all)")
    s.add_argument("--min-samples", type=int, default=1, help="drop functions with fewer samples")
    s.add_argument("--max-functions", type=int, default=0, help="cap the list (0: no cap)")
    s.add_argument("harness", nargs=argparse.REMAINDER,
                   help="-- <your harness command> (runs the host boot harness on your own lift)")
    s.set_defaults(func=cmd_profile)
