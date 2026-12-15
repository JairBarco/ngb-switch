"""Command line: `tools/ngb <command>` (or `PYTHONPATH=tools python3 -m ngbtool`)."""
from __future__ import annotations

import argparse
import json
import os
import sys
from typing import List, Optional

from . import doctor, known_hashes, xbe

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DEFAULT_HASHES = os.path.join(REPO_ROOT, "docs", "known-hashes.md")


def cmd_xbe_info(a) -> int:
    try:
        path = known_hashes.resolve_input(a.path)
        with open(path, "rb") as fh:
            data = fh.read()
        info = xbe.summary(xbe.parse(data))
    except (OSError, xbe.XbeError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2
    if a.json:
        print(json.dumps(info, indent=2))
        return 0
    c = info["certificate"]
    print("title     %s  %r  regions=%s  version=%d  disc=%d"
          % (c["title_id"], c["title_name"], ",".join(c["regions"]) or "-", c["version"], c["disc_number"]))
    print("build     %s  base=%s  entry=%s  kernel thunks=%s"
          % (info["build"], info["base_address"], info["entry_point"], info["kernel_thunk_addr"]))
    print("sections  %d" % len(info["sections"]))
    for s in info["sections"]:
        print("  %-10s va=%s vsize=%-9d raw=%-8s rsize=%-9d %s"
              % (s["name"], s["va"], s["virtual_size"], s["raw_offset"], s["raw_size"],
                 "code" if s["executable"] else "data"))
    print("libraries %s" % (", ".join(info["libraries"]) or "-"))
    print("kernel    %d ordinal import(s)" % len(info["kernel_imports"]))
    return 0


def cmd_verify_input(a) -> int:
    try:
        entries = known_hashes.load(a.hashes)
    except (OSError, ValueError) as e:
        print("error: cannot read the known-hashes list %s: %s" % (a.hashes, e), file=sys.stderr)
        return known_hashes.ERROR
    try:
        r = known_hashes.verify(a.path, entries)
    except OSError as e:
        print("error: %s" % e, file=sys.stderr)
        return known_hashes.ERROR
    verdict = {
        known_hashes.MATCH: "MATCH",
        known_hashes.SECTIONS_MATCH: "MATCH (sections only)",
        known_hashes.MISMATCH: "UNKNOWN INPUT",
        known_hashes.UNVERIFIABLE: "UNVERIFIED",
    }[r.code]
    if a.json:
        print(json.dumps({
            "verdict": verdict, "code": r.code, "path": r.path, "size": r.size, "sha256": r.sha256,
            "sections_sha256": r.sections_sha256, "title_id": r.title_id, "title_name": r.title_name,
            "regions": r.regions,
            "matched": None if not r.matched else {"region": r.matched.region, "version": r.matched.version,
                                                   "line": r.matched.line},
            "messages": r.messages}, indent=2))
        return r.code
    print("file      %s (%d bytes)" % (r.path, r.size))
    print("sha256    %s" % r.sha256)
    if r.sections_sha256:
        print("sections  %s" % r.sections_sha256)
    if r.title_id:
        print("title     %s %r regions=%s" % (r.title_id, r.title_name, ",".join(r.regions) or "-"))
    for m in r.messages:
        print(m)
    if r.matched:
        print("verdict   %s: %s %s (%s line %d)" % (verdict, r.matched.region, r.matched.version,
                                                     os.path.basename(a.hashes), r.matched.line))
    else:
        print("verdict   %s" % verdict)
    return r.code


def cmd_doctor(a) -> int:
    stages = a.stage or list(doctor.STAGES)
    checks = doctor.run_checks(doctor.Probe(), stages=stages)
    if a.json:
        print(json.dumps([c.__dict__ for c in checks], indent=2))
    else:
        print(doctor.format_report(checks))
    return doctor.exit_code(checks)


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="ngb", description="ngb-switch user-side build tools (no game data inside)")
    sub = p.add_subparsers(dest="cmd")
    s = sub.add_parser("xbe-info", help="print an XBE's header, sections and kernel imports")
    s.add_argument("path", help="default.xbe or a folder containing it")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_xbe_info)
    s = sub.add_parser("verify-input", help="hash your default.xbe and compare it with docs/known-hashes.md",
                       description="Exit codes: 0 match, 1 unknown input, 2 error, 3 list not populated, "
                                   "4 sections match but header differs.")
    s.add_argument("path", help="default.xbe or a folder containing it")
    s.add_argument("--hashes", default=DEFAULT_HASHES, help="known-hashes Markdown table (default: %(default)s)")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_verify_input)
    s = sub.add_parser("doctor", help="check the local toolchain")
    s.add_argument("--stage", action="append", choices=doctor.STAGES, help="limit to a stage (repeatable)")
    s.add_argument("--json", action="store_true")
    s.set_defaults(func=cmd_doctor)
    return p


def main(argv: Optional[List[str]] = None) -> int:
    p = build_parser()
    a = p.parse_args(argv)
    if not getattr(a, "func", None):
        p.print_help()
        return 2
    return a.func(a)
