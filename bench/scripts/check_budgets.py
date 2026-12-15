#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Gate G0 budget check (ADR 0021). Stdlib only.

Reads bench CSVs with the columns bench,variant,unit,median,min,p99,samples (ngb-rt-bench and ngb-sched-bench) and a
budgets JSON, then checks:
  absolute  median of a row <= max                          (regression guard on the proxy runner)
  ratios    median(num) / median(den) <= max                (relative claims, robust to the runner's speed)
  frame     per-frame cost projected to a stock Switch (proxy ms x factor, an estimate) <= the subsystem's
            allocation of the 33.3 ms frame; the 16.7 ms column is reported, not enforced (stretch goal)
Writes a Markdown report (--out) and exits 1 if any enforced check fails. Every number is proxy (P) or an estimate
(E) derived from one; none is a Switch measurement.
"""
import argparse
import json
import os
import sys


# Same rule as analyze.py: read and write only *.csv / *.json / *.md files under the current directory or this
# repository (resolved, containment-checked).
ALLOWED_ROOTS = [os.path.realpath(os.getcwd()),
                 os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))]


def checked_path(p, suffix, must_exist=True):
    real = os.path.realpath(p)
    inside = any(real.startswith(root + os.sep) for root in ALLOWED_ROOTS)
    if not inside or not real.endswith(suffix) or (must_exist and not os.path.isfile(real)):
        raise SystemExit(f"refusing path {p!r}: expected {'an existing ' if must_exist else ''}*{suffix} file under "
                         f"the current directory or the repository")
    return real


def load_rows(paths):
    # ngb-sched-bench writes bench names with unquoted commas ("B4 checkpoint, host clock"), so split from the right:
    # the last six fields are variant,unit,median,min,p99,samples and the bench name is everything before them.
    rows = {}
    for p in paths:
        p = checked_path(p, ".csv")
        with open(p) as f:
            lines = f.read().splitlines()
        for ln in lines[1:]:
            if not ln.strip():
                continue
            parts = ln.split(",")
            if len(parts) < 7:
                raise ValueError(f"{p}: bad row {ln!r}")
            bench = ",".join(parts[:-6])
            variant, unit, median = parts[-6], parts[-5], parts[-4]
            rows[f"{bench}|{variant}"] = {"unit": unit, "median": float(median)}
    return rows


def value(rows, key, minus=None):
    if key not in rows:
        raise KeyError(key)
    v = rows[key]["median"]
    if minus:
        v -= rows[minus]["median"]
    return max(v, 0.0)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--budgets", required=True)
    ap.add_argument("--out", help="Markdown report path")
    ap.add_argument("--label", default=os.environ.get("NGB_PROXY_LABEL", "proxy (P)"))
    ap.add_argument("csv", nargs="+")
    a = ap.parse_args()

    with open(checked_path(a.budgets, ".json")) as f:
        b = json.load(f)
    rows = load_rows(a.csv)
    out, failed = [], []

    def line(s=""):
        out.append(s)

    line(f"## Gate G0 budget check ({a.label})")
    line()
    line("Every number is proxy (P) from this host, or an estimate (E) derived from it. None is a Switch number.")
    line()

    line("### Absolute budgets (regression guard)")
    line()
    line("| Row | Unit | Median | Budget | Status |")
    line("|---|---|---|---|---|")
    for key, mx in b["absolute"].items():
        if key not in rows:
            failed.append(f"missing row {key}")
            line(f"| {key} | - | missing | {mx} | **FAIL** |")
            continue
        v = rows[key]["median"]
        ok = v <= mx
        if not ok:
            failed.append(f"{key}: {v:.3f} > {mx}")
        line(f"| {key} | {rows[key]['unit']} | {v:.3f} | {mx} | {'pass' if ok else '**FAIL**'} |")
    line()

    line("### Ratio budgets")
    line()
    line("| Claim | Ratio | Budget | Status |")
    line("|---|---|---|---|")
    for r in b["ratios"]:
        try:
            num = value(rows, r["num"], r.get("num_minus"))
            den = value(rows, r["den"], r.get("den_minus"))
        except KeyError as e:
            failed.append(f"missing row {e}")
            line(f"| {r['why']} | missing {e} | {r['max']} | **FAIL** |")
            continue
        ratio = num / den if den > 0 else float("inf")
        ok = ratio <= r["max"]
        if not ok:
            failed.append(f"ratio {r['why']}: {ratio:.3f} > {r['max']}")
        line(f"| {r['why']} | {ratio:.3f} | <= {r['max']} | {'pass' if ok else '**FAIL**'} |")
    line()

    fr = b["frame"]
    k = fr["factor"]
    line(f"### Per-frame budget (projection factor x{k} from this proxy to a stock 1020 MHz A57, (E))")
    line()
    line("| Subsystem | Thread | Per 33.3 ms frame (E) | Proxy ms/frame (P) | Projected stock ms (E) | "
         "Budget @33.3 | Budget @16.7 (per tick) | 30 fps | 60 fps |")
    line("|---|---|---|---|---|---|---|---|---|")
    totals = {}
    for it in fr["items"]:
        try:
            per_op = value(rows, it["key"], it.get("minus"))
        except KeyError as e:
            failed.append(f"missing row {e}")
            line(f"| {it['name']} | {it['thread']} | | missing {e} | | | | **FAIL** | |")
            continue
        ms_proxy = per_op * it["per_frame"] * it.get("unit_to_ms", 1e-6)
        ms_stock = ms_proxy * k
        b30, b60 = it["budget_30"], it["budget_60"]
        ms60 = ms_stock * it.get("share_60", 0.5)
        ok30, ok60 = ms_stock <= b30, ms60 <= b60
        if not ok30 and it.get("enforce", True):
            failed.append(f"frame {it['name']}: {ms_stock:.2f} ms > {b30} ms")
        t = totals.setdefault(it["thread"], [0.0, 0.0, 0.0, 0.0])
        t[0] += ms_stock; t[1] += b30; t[2] += ms60; t[3] += b60
        line(f"| {it['name']} | {it['thread']} | {it['per_frame']:,} {it.get('per', 'ops')} | {ms_proxy:.3f} | "
             f"{ms_stock:.2f} | {b30} | {b60} | {'pass' if ok30 else '**over**'} | {'pass' if ok60 else 'over'} |")
    for th, (s, bb, s60, b60) in totals.items():
        line(f"| **Sum, {th}** | {th} | | | **{s:.2f}** | **{bb:.2f}** | **{b60:.2f}** (proj. {s60:.2f}) | "
             f"{'pass' if s <= bb else '**over**'} | {'pass' if s60 <= b60 else 'over'} |")
    line()
    for note in fr.get("notes", []):
        line(f"- {note}")
    line()
    line(f"**G0 proxy result: {'PASS' if not failed else 'FAIL'}**")
    if failed:
        line()
        for f_ in failed:
            line(f"- {f_}")

    text = "\n".join(out) + "\n"
    if a.out:
        with open(checked_path(a.out, ".md", must_exist=False), "w") as f:
            f.write(text)
    sys.stdout.write(text)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
