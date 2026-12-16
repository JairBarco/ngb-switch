"""`ngb icall-sites`: record indirect-call target sets from your own harness run (ADR 0030 item d).

The player builds the host boot harness from a lift that went through the `ngb build` stage `devirtualise` (every
indirect-call site then carries the recording hook, NGB_ICALL_SITE) and runs it on scripted gameplay through this
command. It sets NGB_ICALL_SITES_OUT for the harness, which writes one row per (call site, target) with its count at
the end of the run (src/recomp_rt/rt_runtime.cpp), checks the file, merges it into earlier recordings when asked,
and prints a summary in counts only. Feed the file to the next build:

    NGB_ICALL_SITES=<file> tools/ngb build --input <disc> --out <work dir> --from devirtualise

The file names game code addresses (call sites and their targets): it is game-derived, so it is refused inside this
repository or any git work tree and defaults to $NGB_LOCAL/icall/icall_sites.txt; the no-game-data guard blocks it
by name and by its first line. Nothing here reads game bytes; the tests use synthetic tables.
"""
from __future__ import annotations

import argparse
import os
import subprocess
import sys
from typing import Callable, List, Optional, Sequence

from . import devirt, paths

EXIT_OK, EXIT_ERROR, EXIT_USAGE, EXIT_REFUSED = 0, 1, 2, 5
DEFAULT_NAME = "icall_sites.txt"


def default_out(env=None) -> str:
    return os.path.join(paths.ngb_local(env), "icall", DEFAULT_NAME)


def record(cmd: Sequence[str], out: str, merge: bool = False, env=None,
           run: Callable = subprocess.run, log: Callable[[str], None] = print) -> devirt.Summary:
    """Run the harness with NGB_ICALL_SITES_OUT pointing next to `out`, then check, merge and write `out`."""
    out = paths.require_outside_repo(out, "target-set file")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    fresh = out + ".run"
    if os.path.exists(fresh):
        os.remove(fresh)
    e = dict(os.environ if env is None else env)
    e["NGB_ICALL_SITES_OUT"] = fresh
    rc = run(list(cmd), env=e).returncode
    log("icall-sites: harness exited with %d" % rc)
    if not os.path.isfile(fresh):
        raise devirt.DevirtError("the harness wrote no target sets (%s). Was it built from a lift that went through "
                                 "the devirtualise stage, and did it reach the end of its run?" % fresh)
    sites = devirt.load_sites(fresh)
    if merge and os.path.isfile(out):
        sites = devirt.merge_sites(devirt.load_sites(out), sites)
    with open(out + ".tmp", "w", encoding="utf-8") as fh:
        fh.write(devirt.format_sites(sites))
    os.replace(out + ".tmp", out)
    os.remove(fresh)
    return devirt.summarise(sites)


def describe(s: devirt.Summary, max_arity: int = devirt.MAX_ARITY) -> str:
    def pct(n):
        return "%.1f %%" % (100.0 * n / s.calls) if s.calls else "n/a"
    return ("icall-sites: %d site(s), %d call(s); monomorphic %d sites (%s of calls), 2-%d targets %d sites (%s), more "
            "%d sites (%s); kernel-thunk targets %s of calls" % (s.sites, s.calls, s.mono_sites, pct(s.mono_calls),
                                                                 max_arity, s.low_arity_sites, pct(s.low_arity_calls),
                                                                 s.poly_sites, pct(s.poly_calls), pct(s.kernel_calls)))


def cmd_icall_sites(a) -> int:
    cmd: List[str] = list(a.harness or [])
    if cmd and cmd[0] == "--":
        cmd = cmd[1:]
    out = a.out or default_out()
    try:
        if cmd:
            s = record(cmd, out, merge=a.merge)
        else:
            if not a.summary:
                print("ngb icall-sites: give your harness command after `--` (or --summary to read %s)" % out,
                      file=sys.stderr)
                return EXIT_USAGE
            out = paths.require_outside_repo(out, "target-set file")
            s = devirt.summarise(devirt.load_sites(out))
    except paths.OutsideRepoError as e:
        print("refused: %s" % e, file=sys.stderr)
        return EXIT_REFUSED
    except (OSError, devirt.DevirtError, subprocess.SubprocessError) as e:
        print("error: %s" % e, file=sys.stderr)
        return EXIT_ERROR
    print(describe(s))
    print("icall-sites: written to %s; next: NGB_ICALL_SITES=%s tools/ngb build --input <disc> --out <work dir> "
          "--from devirtualise" % (out, out))
    return EXIT_OK


def register(sub) -> None:
    s = sub.add_parser(
        "icall-sites", help="record indirect-call target sets from your own harness run (local output)",
        description="Runs your harness (the host boot harness built from a lift after the devirtualise stage) with "
                    "NGB_ICALL_SITES_OUT set, and keeps the indirect-call target sets it records for the next "
                    "build (NGB_ICALL_SITES, ADR 0030 item d). The file names your game's code addresses: it is "
                    "written outside any repository (default $NGB_LOCAL/icall/%s). Exit codes: 0 ok, 1 error, "
                    "2 usage, 5 refused (output inside a repository)." % DEFAULT_NAME,
        epilog="example: ngb icall-sites -- ~/ngb-local/run-gameplay.sh")
    s.add_argument("--out", help="target-set file outside any repository (default: $NGB_LOCAL/icall/%s)"
                   % DEFAULT_NAME)
    s.add_argument("--merge", action="store_true", help="add this run's counts to the existing file")
    s.add_argument("--summary", action="store_true", help="print the summary of an existing file and exit")
    s.add_argument("harness", nargs=argparse.REMAINDER,
                   help="-- <your harness command> (runs the host boot harness on your own lift)")
    s.set_defaults(func=cmd_icall_sites)
