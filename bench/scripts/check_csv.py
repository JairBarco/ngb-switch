#!/usr/bin/env python3
"""Smoke check for an ngb-bench CSV: every kernel ran, and every variant that must be exact
matched its kernel baseline's checksum in every repetition. Standard library only.
SPDX-License-Identifier: GPL-3.0-or-later"""
import csv
import os
import sys

ALLOWED_ROOTS = [os.path.realpath(os.getcwd()),
                 os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))]
EXPECTED_KERNELS = {"K1", "K2", "K3", "K4", "K5", "K6", "K6S", "K7", "K8", "MIX"}


def main(paths):
    total_bad = 0
    for path in paths:
        bad = 0
        real = os.path.realpath(path)
        inside = any(real.startswith(root + os.sep) for root in ALLOWED_ROOTS)
        if not inside or not real.endswith(".csv") or not os.path.isfile(real):
            print(f"{path}: not a .csv file under the current directory or the repository")
            bad += 1
            continue
        with open(real, newline="") as f:
            rows = list(csv.DictReader(line for line in f if not line.startswith("#")))
        if not rows:
            print(f"{path}: no rows")
            bad += 1
            continue
        kernels = {r["kernel"] for r in rows}
        missing = EXPECTED_KERNELS - kernels
        if missing and len(kernels) > 1:
            print(f"{path}: missing kernels {sorted(missing)}")
            bad += 1
        for r in rows:
            if r["exact_required"] == "1" and r["checksum_ok"] != "1":
                print(f"{path}: checksum mismatch {r['kernel']}/{r['variant']} rep {r['rep']}")
                bad += 1
            if int(r["thread_cpu_ns"]) < 0 or int(r["wall_ns"]) <= 0:
                print(f"{path}: bad timing {r['kernel']}/{r['variant']}")
                bad += 1
        n_var = len({(r["kernel"], r["variant"]) for r in rows})
        print(f"{path}: {len(rows)} rows, {len(kernels)} kernels, {n_var} variants, "
              f"{'OK' if not bad else 'FAIL'}")
        total_bad += bad
    return 1 if total_bad else 0


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("usage: check_csv.py file.csv [...]")
        sys.exit(2)
    sys.exit(main(sys.argv[1:]))
