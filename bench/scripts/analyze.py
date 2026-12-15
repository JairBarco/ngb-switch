#!/usr/bin/env python3
"""Analyse ngb-bench CSVs: paired A/B ratios with block-bootstrap 95 % intervals, noise control,
variance, cross-flag-set ratios and checksum consistency. Standard library only.

Input files are named <flagset>.r<round>.csv (as written by run_host.sh) or anything else (then
each file is its own round). Every number printed is relative and proxy-measured on the machine
that produced the CSV: never read it as a Switch number.

usage: analyze.py [--ref ref_nx] [--within ref_nx] [--json out.json] files...
SPDX-License-Identifier: GPL-3.0-or-later"""
import argparse
import collections
import csv
import json
import math
import os
import random
import re
import statistics as st

MIN_EFFECT = 0.01  # effects under 1 % are reported as "no detectable change" even if outside the band
BLOCK = 4          # repetitions per bootstrap block (serial correlation from ABBA ordering)
BOOT = 2000
rng = random.Random(12345)


rejected = [0]


ALLOWED_ROOTS = [os.path.realpath(os.getcwd()),
                 os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))]


def checked_path(p, suffix, must_exist=True):
    """Accept only *.csv inputs (and *.json/*.csv outputs) under the current directory or this
    repository: resolve the path, check containment and suffix, and for inputs that the file exists."""
    real = os.path.realpath(p)
    inside = any(real.startswith(root + os.sep) for root in ALLOWED_ROOTS)
    if not inside or not real.endswith(suffix) or (must_exist and not os.path.isfile(real)):
        raise SystemExit(f"refusing path {p!r}: expected an existing *{suffix} file under the current "
                         f"directory or the repository")
    return real


def load(paths):
    rows = []
    for p in paths:
        p = checked_path(p, ".csv")
        m = re.match(r"(.+)\.r(\d+)\.csv$", os.path.basename(p))
        rnd = int(m.group(2)) if m else 0
        with open(p, newline="") as f:
            for r in csv.DictReader(line for line in f if not line.startswith("#")):
                if r["warmup"] != "0":
                    continue
                if r["clock_ok"] != "1":  # stock-clock validator (Switch): boosted runs never count
                    rejected[0] += 1
                    continue
                r["_round"] = rnd
                r["_file"] = p
                iters = max(1, int(r["iters"]))
                probe = r["kernel"] == "K8"
                # Wall time for blocking probes, and on the Switch, where the thread is pinned and
                # ThreadTickCount granularity is unverified; thread CPU time elsewhere.
                use_wall = r["platform"] == "nx" or (probe and ("pingpong" in r["variant"] or r["variant"] == "yield"))
                t = int(r["wall_ns"]) if use_wall else int(r["thread_cpu_ns"])
                r["_ns"] = t / iters
                rows.append(r)
    return rows


def block_boot_ci(logs_by_run):
    """logs_by_run: list of lists of paired log-ratios (one list per run, in rep order).
    Resample blocks of BLOCK consecutive reps (within runs) with replacement."""
    blocks = []
    for logs in logs_by_run:
        for i in range(0, len(logs), BLOCK):
            b = logs[i:i + BLOCK]
            if b:
                blocks.append(b)
    if not blocks:
        return (float("nan"),) * 3
    flat = [x for b in blocks for x in b]
    point = math.exp(st.mean(flat))
    if len(blocks) < 2:
        return point, point, point
    means = []
    for _ in range(BOOT):
        s = []
        for _ in range(len(blocks)):
            s.extend(blocks[rng.randrange(len(blocks))])
        means.append(st.mean(s))
    means.sort()
    lo = math.exp(means[int(0.025 * BOOT)])
    hi = math.exp(means[int(0.975 * BOOT) - 1])
    return point, lo, hi


def cv(xs):
    return 100.0 * st.pstdev(xs) / st.mean(xs) if len(xs) > 1 and st.mean(xs) > 0 else 0.0


def within(rows, flagset):
    """Variant vs kernel baseline, paired by (file, rep) inside one binary."""
    sel = [r for r in rows if r["flagset"] == flagset and r["kernel"] != "K8"]
    by = collections.defaultdict(dict)  # (kernel) -> (file, rep) -> variant -> ns
    meta = {}
    for r in sel:
        by[r["kernel"]].setdefault((r["_file"], int(r["rep"])), {})[r["variant"]] = r["_ns"]
        meta[(r["kernel"], r["variant"])] = r
    out = []
    for k in sorted(by, key=kernel_order):
        reps = by[k]
        variants = []
        for r in sel:
            if r["kernel"] == k and r["variant"] not in variants:
                variants.append(r["variant"])
        base = next((v for v in variants if base_name(sel, k) == v), variants[0])
        res = {}
        for v in variants:
            runs = collections.defaultdict(list)
            for (f, rep), d in sorted(reps.items()):
                if v in d and base in d:
                    runs[f].append(math.log(d[v] / d[base]))
            ns = [d[v] for d in reps.values() if v in d]
            ratio, lo, hi = block_boot_ci(list(runs.values()))
            ok = all(x["checksum_ok"] == "1" for x in sel if x["kernel"] == k and x["variant"] == v)
            m = meta[(k, v)]
            res[v] = dict(kernel=k, variant=v, lever=m["lever"], n=len(ns), median_ns=st.median(ns),
                          cv=cv(ns), ratio=ratio, lo=lo, hi=hi, speedup=1.0 / ratio if ratio else 0,
                          checksum_ok=ok, exact_required=m["exact_required"] == "1",
                          is_base=(v == base), is_ctl=(m["lever"] == "control"))
        ctl = next((x for x in res.values() if x["is_ctl"]), None)
        # Noise band: the A' control's largest deviation from 1 (its whole interval). A variant
        # counts only if its interval lies entirely outside the band. When the control includes 1
        # this is at least as strict as "interval excludes 1"; when it does not, it still works.
        noise = max(abs(1.0 - ctl["lo"]), abs(ctl["hi"] - 1.0), MIN_EFFECT) if ctl else MIN_EFFECT
        for x in res.values():
            x["noise_band"] = noise
            if x["is_base"]:
                x["verdict"] = "baseline"
            elif x["is_ctl"]:
                x["verdict"] = f"noise band +/-{100 * noise:.1f} %"
            elif not x["checksum_ok"] and x["exact_required"]:
                x["verdict"] = "FAILED (checksum)"
            else:
                tag = "" if x["checksum_ok"] else " (not bit-exact)"
                if x["hi"] < 1.0 - noise:
                    x["verdict"] = "faster" + tag
                elif x["lo"] > 1.0 + noise:
                    x["verdict"] = "slower" + tag
                else:
                    x["verdict"] = "no detectable change" + tag
            out.append(x)
    return out


def base_name(sel, kernel):
    for r in sel:
        if r["kernel"] == kernel and r["lever"] != "control":
            return r["variant"]  # first variant in the table is the baseline by construction
    return None


def kernel_order(k):
    order = ["K1", "K2", "K3", "K4", "K5", "K6", "K6S", "K7", "MIX", "K8"]
    return order.index(k) if k in order else 99


def across(rows, ref):
    """Same kernel/variant, flag set X vs ref, paired by round (median of reps per round)."""
    med = collections.defaultdict(list)
    cks = {}
    for r in rows:
        if r["kernel"] == "K8":
            continue
        med[(r["flagset"], r["kernel"], r["variant"], r["_round"])].append(r["_ns"])
        cks.setdefault((r["flagset"], r["kernel"], r["variant"]), set()).add(r["checksum"])
    flagsets = sorted({r["flagset"] for r in rows})
    keys = sorted({(r["kernel"], r["variant"]) for r in rows if r["kernel"] != "K8"},
                  key=lambda kv: (kernel_order(kv[0]), kv[1]))
    rounds = sorted({r["_round"] for r in rows})
    out = []
    for fs in flagsets:
        for k, v in keys:
            logs = []
            for rd in rounds:
                a = med.get((fs, k, v, rd))
                b = med.get((ref, k, v, rd))
                if a and b:
                    logs.append(math.log(st.median(a) / st.median(b)))
            if not logs:
                continue
            ratio, lo, hi = block_boot_ci([[x] for x in logs]) if len(logs) > 1 else (math.exp(logs[0]),) * 3
            same = cks.get((fs, k, v)) == cks.get((ref, k, v))
            round_meds = [st.median(med[(fs, k, v, rd)]) for rd in rounds if (fs, k, v, rd) in med]
            out.append(dict(flagset=fs, kernel=k, variant=v, rounds=len(logs), ratio=ratio, lo=lo, hi=hi,
                            speedup=1.0 / ratio, same_checksum_as_ref=same, run_cv=cv(round_meds)))
    # Noise band per kernel/variant from the duplicate reference build (<ref>_ctl), as within().
    ctl = {(x["kernel"], x["variant"]): x for x in out if x["flagset"] == ref + "_ctl"}
    for x in out:
        c = ctl.get((x["kernel"], x["variant"]))
        noise = max(abs(1.0 - c["lo"]), abs(c["hi"] - 1.0), MIN_EFFECT) if c else MIN_EFFECT
        x["noise_band"] = noise
        if x["flagset"] in (ref, ref + "_ctl"):
            x["verdict"] = "reference" if x["flagset"] == ref else f"noise band +/-{100 * noise:.1f} %"
        elif x["hi"] < 1.0 - noise:
            x["verdict"] = "faster"
        elif x["lo"] > 1.0 + noise:
            x["verdict"] = "slower"
        else:
            x["verdict"] = "no detectable change"
        if not x["same_checksum_as_ref"]:
            x["verdict"] += " (results differ)"
    return out


def probes(rows):
    d = collections.defaultdict(list)
    for r in rows:
        if r["kernel"] == "K8":
            d[(r["flagset"], r["variant"])].append(r["_ns"])
    return [dict(flagset=f, probe=v, median_ns=st.median(x), cv=cv(x), n=len(x)) for (f, v), x in sorted(d.items())]


def fmt_within(res, title):
    lines = [f"#### {title}", "",
             "| Kernel | Variant | Lever | n | median ns/iter | CV % | time ratio vs baseline [95 % CI] | speed-up | checksum | verdict |",
             "|---|---|---|---|---|---|---|---|---|---|"]
    for x in res:
        ci = "1 (reference)" if x["is_base"] else f"{x['ratio']:.3f} [{x['lo']:.3f}, {x['hi']:.3f}]"
        sp = "" if x["is_base"] else f"{x['speedup']:.2f}x"
        ck = "ok" if x["checksum_ok"] else ("differs" if not x["exact_required"] else "MISMATCH")
        lines.append(f"| {x['kernel']} | {x['variant']} | {x['lever']} | {x['n']} | {x['median_ns']:.1f} | "
                     f"{x['cv']:.1f} | {ci} | {sp} | {ck} | {x['verdict']} |")
    return "\n".join(lines) + "\n"


def fmt_across(res, ref, only_variants=None, title=None):
    lines = [f"#### {title or 'Flag sets vs ' + ref}", "",
             f"| Flag set | Kernel | Variant | rounds | time ratio vs {ref} [95 % CI] | speed-up | run-to-run CV % | same checksum as {ref} | verdict |",
             "|---|---|---|---|---|---|---|---|---|"]
    for x in res:
        if x["flagset"] == ref:
            continue
        if only_variants and (x["kernel"], x["variant"]) not in only_variants:
            continue
        lines.append(f"| {x['flagset']} | {x['kernel']} | {x['variant']} | {x['rounds']} | {x['ratio']:.3f} "
                     f"[{x['lo']:.3f}, {x['hi']:.3f}] | {x['speedup']:.2f}x | {x['run_cv']:.1f} | "
                     f"{'yes' if x['same_checksum_as_ref'] else 'NO'} | {x['verdict']} |")
    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ref", default="ref_nx", help="reference flag set for cross-binary ratios")
    ap.add_argument("--within", default=None, help="flag set for the within-binary table (default: --ref)")
    ap.add_argument("--json", default=None)
    ap.add_argument("--medians", default=None, help="write per (flagset, round, kernel, variant) medians to this .csv")
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    rows = load(a.files)
    plat = sorted({r["platform"] + " / " + r["cpu_model"] for r in rows})
    print(f"<!-- generated by bench/scripts/analyze.py from {len(a.files)} CSV files; platform: {', '.join(plat)} -->\n")
    if rejected[0]:
        print(f"Rejected {rejected[0]} rows measured at non-stock clocks (clock_ok = 0).\n")
    print(f"All numbers: **proxy-measured** on {', '.join(plat)}; relative only, not Switch numbers.\n")
    w = within(rows, a.within or a.ref)
    print(fmt_within(w, f"Within-binary variants, flag set `{a.within or a.ref}`"))
    flagsets = sorted({r["flagset"] for r in rows})
    acr = []
    if len(flagsets) > 1 and a.ref in flagsets:
        acr = across(rows, a.ref)
        baselines = {(x["kernel"], x["variant"]) for x in w if x["is_base"]}
        print(fmt_across(acr, a.ref, baselines, f"Flag sets vs `{a.ref}` (kernel baselines)"))
    pr = probes(rows)
    if pr:
        print("#### K8 latency probes (ns per operation)\n")
        print("| Flag set | Probe | n | median ns/op | CV % |\n|---|---|---|---|---|")
        for x in pr:
            if x["flagset"] == (a.within or a.ref):
                print(f"| {x['flagset']} | {x['probe']} | {x['n']} | {x['median_ns']:.1f} | {x['cv']:.1f} |")
        print()
    if a.medians:
        groups = collections.defaultdict(list)
        info = {}
        for r in rows:
            key = (r["flagset"], r["_round"], r["kernel"], r["variant"])
            groups[key].append(r["_ns"])
            info[key] = r
        with open(checked_path(a.medians, ".csv", must_exist=False), "w", newline="") as f:
            cw = csv.writer(f)
            cw.writerow(["platform", "cpu_model", "flagset", "round", "kernel", "variant", "lever", "reps",
                        "median_ns_per_iter", "cv_pct", "checksum", "checksum_ok", "binary_sha256"])
            for key in sorted(groups, key=lambda k: (k[0], k[1], kernel_order(k[2]), k[3])):
                r = info[key]
                xs = groups[key]
                cw.writerow([r["platform"], r["cpu_model"], key[0], key[1], key[2], key[3], r["lever"], len(xs),
                            f"{st.median(xs):.2f}", f"{cv(xs):.2f}", r["checksum"], r["checksum_ok"],
                            r["binary_sha256"]])
    if a.json:
        with open(checked_path(a.json, ".json", must_exist=False), "w") as f:
            json.dump(dict(platform=plat, within=w, across=acr, probes=pr), f, indent=1)


if __name__ == "__main__":
    main()
