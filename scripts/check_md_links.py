#!/usr/bin/env python3
"""Offline markdown link check: every relative link/image target in tracked *.md files must exist.
External (http/https/mailto) links and pure #anchors are skipped (no network in CI for this job). Exit 1 on broken links."""
import os
import re
import subprocess
import sys

LINK = re.compile(r"!?\[[^\]]*\]\(\s*<?([^)\s>]+)>?(?:\s+\"[^\"]*\")?\s*\)")
FENCE = re.compile(r"^\s*(```|~~~)")


def main():
    root = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True, check=True).stdout.strip()
    files = subprocess.run(["git", "ls-files", "*.md"], cwd=root, capture_output=True, text=True, check=True).stdout.split()
    bad = 0
    for rel in files:
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        infence = False
        for n, line in enumerate(open(path, encoding="utf-8"), 1):
            if FENCE.match(line):
                infence = not infence
                continue
            if infence:
                continue
            line = re.sub(r"`[^`]*`", "", line)
            for m in LINK.finditer(line):
                t = m.group(1)
                if re.match(r"^[a-zA-Z][a-zA-Z0-9+.-]*:", t) or t.startswith("#"):
                    continue
                t = t.split("#", 1)[0].split("?", 1)[0]
                if not t:
                    continue
                dest = os.path.join(root, t.lstrip("/")) if t.startswith("/") else os.path.join(os.path.dirname(path), t)
                if not os.path.exists(dest):
                    print("%s:%d: broken link -> %s" % (rel, n, m.group(1)))
                    bad += 1
    print("markdown links: %s" % ("%d broken" % bad if bad else "ok (%d files)" % len(files)))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
