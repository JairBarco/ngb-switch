#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every export the shim claims (IMPL, FWD, STUB, DATA in src/kshim/exports.def) must be exercised by name in a
test under tests/kshim/ (a DATA export may instead be referenced as data_address(<ordinal>)). STUB exports are
additionally all called by test_dispatch.cpp::every_stub_returns_without_failing, and TRACE exports by
every_unimplemented_export_fails_loudly_with_name_and_ordinal. Exit 1 and list the gaps otherwise."""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEF = os.path.join(HERE, "..", "..", "src", "kshim", "exports.def")
ROW = re.compile(r"^KX\(\s*(\d+),\s*(\w+),\s*(\w+),\s*(\w+),\s*(\d+),\s*(\w+),\s*(\w+),\s*(\w+)\)")


def main() -> int:
    rows = [ROW.match(line) for line in open(DEF, encoding="utf-8")]
    rows = [m.groups() for m in rows if m]
    text = "\n".join(open(p, encoding="utf-8").read() for p in sorted(glob.glob(os.path.join(HERE, "test_*.cpp"))))
    missing = []
    counts = {}
    for ordinal, name, _kind, _cc, _args, _cat, _tier, status in rows:
        counts[status] = counts.get(status, 0) + 1
        if status == "TRACE":
            continue
        named = re.search(r"\b%s\b" % re.escape(name), text) is not None
        by_ordinal = status == "DATA" and ("data_address(%s)" % ordinal in text or re.search(r"\b%su\b" % ordinal, text))
        if not (named or by_ordinal):
            missing.append("%s (%s, %s)" % (name, ordinal, status))
    summary = ", ".join("%d %s" % (counts[k], k) for k in sorted(counts))
    if missing:
        print("check_coverage: %d export(s) without a named test: %s" % (len(missing), "; ".join(missing)))
        return 1
    print("check_coverage: every claimed export has a test (%d exports: %s)" % (len(rows), summary))
    return 0


if __name__ == "__main__":
    sys.exit(main())
