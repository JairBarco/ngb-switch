"""`tools/ngb bind-imports`: bind an XBE's kernel imports against the shim's export table.

Reads the kernel thunk table from the XBE header (xbe.py), looks every ordinal up in src/kshim/exports.def (the
same table the C++ shim compiles) and prints, per thunk slot, what the runtime binder (src/kshim/binding.cpp) will
put there: a call token for a function, the kernel-data address for a data export. It also lists the imports the
shim does not implement yet, so they are known before anything runs. Docs: docs/architecture/KERNEL_SHIM.md s8.

The output holds ordinals, export names and the thunk-table address only: no bytes of the XBE.
"""
from __future__ import annotations

import json
import os
import re
import sys
from dataclasses import dataclass
from typing import Dict, List, Optional

from . import inputs, paths, xbe, xiso

DEF_PATH = os.path.join(paths.REPO_ROOT, "src", "kshim", "exports.def")
FN_TOKEN_BASE = 0x0000E000  # must match kFnTokenBase in src/kshim/binding.hpp
FIRST_ORDINAL, LAST_ORDINAL = 1, 366
EXIT_OK, EXIT_UNIMPLEMENTED, EXIT_ERROR = 0, 1, 2

_ROW = re.compile(r"^KX\(\s*(\d+),\s*(\w+),\s*(FN|DATA),\s*(STD|FAST|CDECL|NONE),\s*(\d+),\s*(\w+),\s*(CORE|COMMON|RARE),"
                  r"\s*(IMPL|STUB|FWD|DATA|TRACE)\)\s*$")


class ExportTableError(ValueError):
    pass


@dataclass(frozen=True)
class Export:
    ordinal: int
    name: str
    kind: str
    cc: str
    argbytes: int
    category: str
    tier: str
    status: str

    @property
    def callable(self) -> bool:
        return self.kind == "FN" and self.status != "TRACE"


def load_exports(path: str = DEF_PATH) -> Dict[int, Export]:
    """Parses exports.def. Rejects malformed rows, duplicate ordinals or names, and gaps in 1..366."""
    table: Dict[int, Export] = {}
    names = set()
    with open(path, encoding="utf-8") as fh:
        for n, line in enumerate(fh, 1):
            if not line.startswith("KX("):
                continue
            m = _ROW.match(line.strip())
            if not m:
                raise ExportTableError("%s:%d: malformed row: %s" % (path, n, line.strip()))
            e = Export(int(m.group(1)), m.group(2), m.group(3), m.group(4), int(m.group(5)), m.group(6),
                       m.group(7), m.group(8))
            if e.ordinal in table:
                raise ExportTableError("%s:%d: duplicate ordinal %d" % (path, n, e.ordinal))
            if e.name in names:
                raise ExportTableError("%s:%d: duplicate name %s" % (path, n, e.name))
            table[e.ordinal] = e
            names.add(e.name)
    missing = [o for o in range(FIRST_ORDINAL, LAST_ORDINAL + 1) if o not in table]
    if missing:
        raise ExportTableError("%s: ordinals missing from the table: %s" % (path, missing[:10]))
    return table


def fn_token(ordinal: int) -> int:
    return FN_TOKEN_BASE + 4 * ordinal


def bind(ordinals: List[int], thunk_addr: int, exports: Dict[int, Export]) -> dict:
    """Same rules as bind_imports() in src/kshim/binding.cpp, offline (data addresses are assigned at run time)."""
    entries = []
    problems = []
    seen = set()
    counts = {"functions": 0, "data": 0, "unimplemented": 0, "unknown": 0, "duplicates": 0}
    for slot, ordinal in enumerate(ordinals):
        e: Optional[Export] = exports.get(ordinal)
        row = {"slot": slot, "slot_va": "0x%08X" % (thunk_addr + 4 * slot), "ordinal": ordinal}
        if ordinal in seen:
            counts["duplicates"] += 1
            problems.append("slot %d: ordinal %d imported twice" % (slot, ordinal))
        seen.add(ordinal)
        if e is None:
            counts["unknown"] += 1
            problems.append("slot %d: unknown kernel ordinal %d" % (slot, ordinal))
            row.update(name=None, kind=None, value=None, callable=False)
            entries.append(row)
            continue
        row.update(name=e.name, kind=e.kind, cc=e.cc, argbytes=e.argbytes, category=e.category, tier=e.tier,
                   status=e.status)
        if e.kind == "DATA":
            counts["data"] += 1
            row.update(value="kernel-data", callable=False)
        else:
            counts["functions"] += 1
            row.update(value="0x%08X" % fn_token(ordinal), callable=e.callable)
            if not e.callable:
                counts["unimplemented"] += 1
                problems.append("slot %d: %s (ordinal %d, %s) is not implemented and will fail loudly if called"
                                % (slot, e.name, ordinal, e.tier))
        entries.append(row)
    by_status: Dict[str, int] = {}
    for r in entries:
        if r.get("status"):
            by_status[r["status"]] = by_status.get(r["status"], 0) + 1
    return {"thunk_table": "0x%08X" % thunk_addr, "imports": len(ordinals), "counts": counts,
            "by_status": by_status, "entries": entries, "problems": problems,
            "ok": counts["unknown"] == 0 and counts["duplicates"] == 0}


def format_text(t: dict) -> str:
    lines = ["thunk table %s, %d kernel import(s)" % (t["thunk_table"], t["imports"])]
    lines.append("%-5s %-11s %4s  %-34s %-4s %-5s %-6s %-6s %s"
                 % ("slot", "slot va", "ord", "name", "kind", "cc", "tier", "status", "binds to"))
    for r in t["entries"]:
        if r["name"] is None:
            lines.append("%-5d %-11s %4d  %-34s UNKNOWN" % (r["slot"], r["slot_va"], r["ordinal"], "?"))
            continue
        lines.append("%-5d %-11s %4d  %-34s %-4s %-5s %-6s %-6s %s"
                     % (r["slot"], r["slot_va"], r["ordinal"], r["name"], r["kind"], r["cc"], r["tier"],
                        r["status"], r["value"]))
    c = t["counts"]
    lines.append("%d function(s), %d data export(s); %d not implemented, %d unknown, %d duplicate(s)"
                 % (c["functions"], c["data"], c["unimplemented"], c["unknown"], c["duplicates"]))
    lines.append("by status: " + ", ".join("%s %d" % kv for kv in sorted(t["by_status"].items())))
    lines.extend(t["problems"])
    return "\n".join(lines)


def cmd_bind_imports(a) -> int:
    try:
        exports = load_exports(a.exports)
        x = xbe.parse(inputs.classify(a.input).read_xbe())
    except (OSError, ExportTableError, xbe.XbeError, xiso.XisoError, inputs.InputError) as e:
        print("error: %s" % e, file=sys.stderr)
        return EXIT_ERROR
    t = bind(x.kernel_imports, x.kernel_thunk_addr, exports)
    if a.out:
        try:
            out = paths.require_outside_repo(a.out, "the binding table")
        except paths.OutsideRepoError as e:
            print("refused: %s" % e, file=sys.stderr)
            return EXIT_ERROR
        with open(out, "w", encoding="utf-8") as fh:
            json.dump(t, fh, indent=2)
            fh.write("\n")
    print(json.dumps(t, indent=2) if a.json else format_text(t))
    if not t["ok"]:
        return EXIT_ERROR
    if a.strict and t["counts"]["unimplemented"]:
        return EXIT_UNIMPLEMENTED
    return EXIT_OK


def register(sub) -> None:
    """Adds the `bind-imports` sub-command to the `ngb` parser (the one line in cli.py calls this)."""
    s = sub.add_parser("bind-imports", help="bind an XBE's kernel imports against the kernel shim export table",
                       description="Exit codes: 0 bound, 1 unimplemented imports with --strict, 2 error (unreadable "
                                   "input, unknown or duplicate ordinals).")
    s.add_argument("input", help="default.xbe, a folder containing it, or a disc image")
    s.add_argument("--json", action="store_true", help="print the binding table as JSON")
    s.add_argument("--out", help="also write the JSON table to this file (outside the repository)")
    s.add_argument("--strict", action="store_true", help="exit 1 if any import is not implemented by the shim")
    s.add_argument("--exports", default=DEF_PATH, help="export table (default: %(default)s)")
    s.set_defaults(func=cmd_bind_imports)
