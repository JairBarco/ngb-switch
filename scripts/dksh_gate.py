#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline DKSH compile gate for the deko3d backend (docs/research/DEKO3D.md, docs/plans: deko3d Phase 0, P2).

deko3d has no shader compiler on the console: every program the backend can bind must already be a DKSH that uam
accepted on the build machine. This gate compiles, with uam, every renderer shader and every permutation the renderer
can ask for, and fails on the first class of problem a console visit would otherwise find:

  base       every .vert/.frag in src/pgraph/shaders and src/gfx/shaders, plus the generated ones (the uber combiner
             pgraph.frag, the specialised-combiner template pgraph_spec.frag with its default constants, the bump-env
             twin pgraph_bump.frag), each rewritten for uam by glsl_vk_to_dk.py exactly as the build does;
  ff         the fixed-function vertex shader at every specialisation the renderer emits (NvFfVariant: lit 0-1,
             skin 0-6, texgen 0-1, fog 0-1) plus the unspecialised module (all -1);
  combiner   the specialised combiner at a synthetic covering set of the 138 constants (every stage count, every
             register/mapping/channel and output mode value at every constant slot; derived from the combiner's
             encoding, not from any game), plus every constant set and vertex key of the recipe lists given with
             --recipes (local runs: the shipped list and a console cache; never in CI).

Each output is parsed as a DKSH (magic, one program, sane header) and its GPR count and per-warp scratch (local
memory) are reported. The gate fails on any uam reject or malformed output, and on a --max-gprs / --max-scratch
budget when one is given. It never writes game data: --write-synthetic-recipes writes the synthetic list (a recipes.bin
made here, for scripts/gen-combiner-dksh-pack.py in CI) to a path the caller chooses.

Usage: dksh_gate.py [--tree DIR] [--recipes LIST ...] [--report OUT.json] [--write-synthetic-recipes OUT.bin]
                    [--max-gprs N] [--max-scratch BYTES] [--jobs N]        (UAM=<path> overrides uam)
"""
import argparse
import glob
import json
import os
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from typing import Dict, Iterable, List, NamedTuple, Optional, Sequence, Tuple

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "tools"))

import glsl_vk_to_dk  # noqa: E402
from ngbtool import recipes  # noqa: E402

SPEC_COUNT = 3 + 8 * 16 + 7     # gfx::kSpecConstants
SPEC_AT = 4 * 9 + 8             # VkNvRenderer::encode_req: the constants follow the pipeline key
VERTEX_AT = 40                  # the vertex-stage key (ngbtool.recipes.fields)
FF_KEY_BIT = 1 << 31            # NvFfVariant::key(): 1 << 31 | lit | skin << 1 | texgen << 4 | fog << 5
PC_BINDING = 15                 # push constants become this UBO (kTexInfoBinding in dk_renderer.cpp)
DKSH_MAGIC = b"DKSH"
DKSH_TYPES = {0: "vert", 1: "frag", 2: "geom", 3: "tess_ctrl", 4: "tess_eval", 5: "comp"}


class Job(NamedTuple):
    """One uam compile: a name for the report, the stage, the source file and its constant_id overrides."""
    name: str
    stage: str
    source: str
    spec: Dict[int, str]


class DkshInfo(NamedTuple):
    stage: str
    gprs: int
    scratch: int
    code_bytes: int


class Result(NamedTuple):
    job: Job
    info: Optional[DkshInfo]
    error: str


class GateError(Exception):
    pass


# ---------------------------------------------------------------------------------------------------------- DKSH


def parse_dksh(data: bytes) -> DkshInfo:
    """DkshHeader (magic, header_sz, control_sz, code_sz, programs_off, num_programs) then DkshProgramHeader
    (type, entrypoint, num_gprs, constbuf1_off, constbuf1_sz, per_warp_scratch_sz, ...), as deko3d reads them."""
    if len(data) < 24 or data[:4] != DKSH_MAGIC:
        raise GateError("not a DKSH file")
    _, header_sz, control_sz, code_sz, programs_off, count = struct.unpack_from("<4s5I", data, 0)
    if header_sz != 24 or count != 1 or programs_off + 24 > control_sz or control_sz + code_sz != len(data):
        raise GateError(f"malformed DKSH header (header {header_sz}, programs {count}, control {control_sz}, "
                        f"code {code_sz}, file {len(data)})")
    ptype, _entry, gprs, _cb1_off, _cb1_sz, scratch = struct.unpack_from("<6I", data, programs_off)
    if ptype not in DKSH_TYPES or not 0 < gprs <= 255:
        raise GateError(f"malformed DKSH program header (type {ptype}, gprs {gprs})")
    return DkshInfo(DKSH_TYPES[ptype], gprs, scratch, code_sz)


# ------------------------------------------------------------------------------------------------------ compiler


class Uam:
    """The compiler seam: compile(stage, glsl_path) -> DKSH bytes, or GateError with uam's message."""

    def __init__(self, exe: str):
        self.exe = exe

    def compile(self, stage: str, path: str) -> bytes:
        out = path + ".dksh"
        r = subprocess.run([self.exe, "-s", stage, "-o", out, path], capture_output=True, text=True, check=False)
        msg = (r.stdout + r.stderr).strip()
        if r.returncode != 0 or not os.path.exists(out):
            raise GateError(f"uam rejected it: {msg[:600] or 'exit %d' % r.returncode}")
        with open(out, "rb") as f:
            data = f.read()
        os.remove(out)
        return data


# ------------------------------------------------------------------------------------------------------- sources


def _sh(script: str, *args: str) -> None:
    r = subprocess.run(["sh", script, *args], capture_output=True, text=True, check=False)
    if r.returncode != 0:
        raise GateError(f"{os.path.basename(script)} failed: {(r.stdout + r.stderr).strip()[:400]}")


def stage_of(path: str) -> str:
    return "frag" if path.endswith(".frag") else "vert"


def generated_sources(tree: str, work: str) -> Dict[str, str]:
    """The shaders the build assembles from pieces (gen-pgraph-spv.sh / gen-pgraph-dksh.sh), in Vulkan dialect."""
    sh_dir = os.path.join(tree, "src", "pgraph", "shaders")
    uber = os.path.join(tree, "src", "gfx", "shaders", "uber_combiner.frag")
    tex = os.path.join(sh_dir, "pgraph_tex.glsl")
    out = {n: os.path.join(work, n) for n in ("pgraph.frag", "spec_combiner.frag", "pgraph_spec.frag", "pgraph_bump.frag")}
    _sh(os.path.join(sh_dir, "make_pgraph_frag.sh"), uber, tex, out["pgraph.frag"])
    _sh(os.path.join(sh_dir, "make_spec_combiner.sh"), uber, out["spec_combiner.frag"])
    _sh(os.path.join(sh_dir, "make_pgraph_frag.sh"), out["spec_combiner.frag"], tex, out["pgraph_spec.frag"])
    _sh(os.path.join(sh_dir, "make_pgraph_bump_frag.sh"), out["pgraph.frag"], os.path.join(sh_dir, "pgraph_bump.glsl"),
        out["pgraph_bump.frag"])
    del out["spec_combiner.frag"]  # an intermediate: pgraph_spec.frag is what the backend compiles
    return out


def base_sources(tree: str, work: str) -> List[Tuple[str, str]]:
    """(name, path) of every renderer shader: the checked-in stage files, then the generated ones."""
    found = []
    for d in (os.path.join("src", "pgraph", "shaders"), os.path.join("src", "gfx", "shaders")):
        for p in sorted(glob.glob(os.path.join(tree, d, "*.vert")) + glob.glob(os.path.join(tree, d, "*.frag"))):
            found.append((os.path.join(d, os.path.basename(p)).replace(os.sep, "/"), p))
    if not found:
        raise GateError(f"no shaders under {tree}")
    found += sorted(generated_sources(tree, work).items())
    return found


# -------------------------------------------------------------------------------------------------- permutations


def ff_variant_key(lit: int, skin: int, texgen: int, fog: int) -> int:
    return FF_KEY_BIT | lit | skin << 1 | texgen << 4 | fog << 5


def ff_spec_of_key(key: int) -> Optional[Dict[int, str]]:
    """The pgraph_ff.vert constants a recipe's vertex key selects (None: not a specialised FF key)."""
    if not key & FF_KEY_BIT or key >> 30 == 3:
        return None
    return {0: str(key & 1), 1: str((key >> 1) & 7), 2: str((key >> 4) & 1), 3: str((key >> 5) & 1)}


def ff_variants() -> List[Dict[int, str]]:
    """Every NvFfVariant the renderer can emit, then the unspecialised module (-1 everywhere: read from the UBO)."""
    out = [ff_spec_of_key(ff_variant_key(lit, skin, texgen, fog))
           for lit in (0, 1) for skin in range(7) for texgen in (0, 1) for fog in (0, 1)]
    out.append({i: "-1" for i in range(4)})
    return out


# Value domains of the combiner's encoding (src/gfx/shaders/uber_combiner.frag, pack_spec_constants).
IN_REGS = range(15)                  # input register: 0 zero .. 13 v1+r0, 14 discard
IN_MAPS = range(8)                   # input mapping (map1)
IN_CHANS = range(3)                  # 0 as is, 1 alpha replicated (rgb), 2 blue (alpha)
OUT_REGS = range(15)                 # output register
OUT_MODES = range(6)                 # output mapping (omap)
RGB_OUT_FLAGS = range(32)            # bits 4-8 of rgb_out.w: ab dot, cd dot, mux sum, ab->alpha, cd->alpha
ALPHA_OUT_FLAGS = (0, 1)             # bit 6 of alpha_out.w: mux sum
FINAL_FLAGS = range(8)               # 1 clamp_sum, 2 inv_v1, 4 inv_r0
COVER_STEP = 7                       # coprime to every domain size above, so each slot walks its whole domain


def _pick(domain: Sequence[int], i: int, slot: int) -> int:
    return domain[(i * COVER_STEP + slot) % len(domain)]


def _in_word(i: int, slot: int) -> int:
    return _pick(IN_REGS, i, slot) | _pick(IN_MAPS, i, slot) << 4 | _pick(IN_CHANS, i, slot) << 8


def synthetic_combiner_sets(count: int = 120) -> List[Tuple[int, ...]]:
    """A covering set of combiner constant vectors. Set i has i % 8 + 1 stages; every constant slot takes every value
    of its domain over the sets (count 120 = lcm of the domain sizes). Game-independent: only the encoding is used."""
    sets = []
    for i in range(count):
        v = [0] * SPEC_COUNT
        v[0] = i % 8 + 1
        v[1] = i & 1
        v[2] = _pick(FINAL_FLAGS, i, 2)
        for s in range(8):
            b = 3 + 16 * s
            for k in range(4):
                v[b + k] = _in_word(i, b + k)              # rgb_in
                v[b + 4 + k] = _in_word(i, b + 4 + k)      # alpha_in
            for k in range(3):
                v[b + 8 + k] = _pick(OUT_REGS, i, b + 8 + k)
                v[b + 12 + k] = _pick(OUT_REGS, i, b + 12 + k)
            v[b + 11] = _pick(OUT_MODES, i, b + 11) | _pick(RGB_OUT_FLAGS, i, b + 11) << 4
            v[b + 15] = _pick(OUT_MODES, i, b + 15) | _pick(ALPHA_OUT_FLAGS, i, b + 15) << 6
        for k in range(131, 138):
            v[k] = _in_word(i, k)
        sets.append(tuple(v))
    return sets


def synthetic_recipe_records(sets: Sequence[Tuple[int, ...]]) -> List[bytes]:
    """Recipe records (VkNvRenderer::encode_req layout) for the sets, each paired with an FF vertex key in turn, plus
    one record without constants: a recipe list with no game data in it."""
    keys = [ff_variant_key(lit, skin, t, f) for lit in (0, 1) for skin in range(7) for t in (0, 1) for f in (0, 1)]

    def req(vertex: int, consts: Sequence[int]) -> bytes:
        return struct.pack("<6IQ3I", 1, 0, 1, 0, 0x8006, 0x01010101, 0, 0, 1, vertex) + struct.pack(f"<{SPEC_COUNT}i", *consts)

    out = [req(keys[i % len(keys)], vals) + struct.pack("<I", 1) for i, vals in enumerate(sets)]
    out.append(req(0, [0] * SPEC_COUNT))
    return out


def recipe_permutations(paths: Iterable[str]) -> Tuple[List[Tuple[int, ...]], List[Dict[int, str]]]:
    """The distinct non-zero combiner constant sets and specialised FF vertex keys of recipe lists, first-seen order."""
    sets: Dict[Tuple[int, ...], None] = {}
    ffs: Dict[Tuple[Tuple[int, str], ...], None] = {}
    for p in paths:
        for rec in recipes.read(p):
            req, _ = recipes.split(rec)
            vals = struct.unpack_from(f"<{SPEC_COUNT}i", req, SPEC_AT)
            if any(vals):
                sets.setdefault(vals, None)
            ff = ff_spec_of_key(struct.unpack_from("<I", req, VERTEX_AT)[0])
            if ff is not None:
                ffs.setdefault(tuple(sorted(ff.items())), None)
    return list(sets), [dict(k) for k in ffs]


def spec_of_set(vals: Sequence[int]) -> Dict[int, str]:
    return {i: str(v) for i, v in enumerate(vals)}


def jobs_for(tree: str, work: str, recipe_paths: Sequence[str]) -> List[Job]:
    base = base_sources(tree, work)
    by_name = dict(base)
    jobs = [Job(name, stage_of(path), path, {}) for name, path in base]
    ff_src = by_name["src/pgraph/shaders/pgraph_ff.vert"]
    seen_ff = set()
    rec_sets, rec_ffs = recipe_permutations(recipe_paths)
    for origin, specs in (("ff", ff_variants()), ("recipe-ff", rec_ffs)):
        for spec in specs:
            key = tuple(sorted(spec.items()))
            if key in seen_ff:
                continue
            seen_ff.add(key)
            tag = ",".join(spec[i] for i in range(4))
            jobs.append(Job(f"{origin}:pgraph_ff.vert[{tag}]", "vert", ff_src, spec))
    spec_src = by_name["pgraph_spec.frag"]
    seen_sets = set()
    for origin, sets in (("combiner", synthetic_combiner_sets()), ("recipe-combiner", rec_sets)):
        for n, vals in enumerate(sets):
            if vals in seen_sets:
                continue
            seen_sets.add(vals)
            jobs.append(Job(f"{origin}:pgraph_spec.frag#{n}", "frag", spec_src, spec_of_set(vals)))
    return jobs


# ---------------------------------------------------------------------------------------------------------- gate


def run_job(job: Job, compiler, work: str) -> Result:
    try:
        lines = glsl_vk_to_dk.inline(job.source)
        text = "\n".join(glsl_vk_to_dk.convert(lines, PC_BINDING, job.spec))
        fd, src = tempfile.mkstemp(suffix="." + job.stage, dir=work)
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        try:
            info = parse_dksh(compiler.compile(job.stage, src))
        finally:
            os.remove(src)
        if info.stage != job.stage:
            raise GateError(f"DKSH stage {info.stage}, expected {job.stage}")
        return Result(job, info, "")
    except (GateError, SystemExit, OSError) as e:
        return Result(job, None, str(e))


def budget_errors(results: Sequence[Result], max_gprs: Optional[int], max_scratch: Optional[int]) -> List[str]:
    out = []
    for r in results:
        if r.info is None:
            continue
        if max_gprs is not None and r.info.gprs > max_gprs:
            out.append(f"{r.job.name}: {r.info.gprs} GPRs > budget {max_gprs}")
        if max_scratch is not None and r.info.scratch > max_scratch:
            out.append(f"{r.job.name}: {r.info.scratch} B per-warp scratch > budget {max_scratch}")
    return out


def report_of(results: Sequence[Result], budget: Sequence[str]) -> Dict[str, object]:
    ok = [r for r in results if r.info is not None]
    by_origin: Dict[str, int] = {}
    for r in results:
        origin = r.job.name.split(":", 1)[0] if ":" in r.job.name else "base"
        by_origin[origin] = by_origin.get(origin, 0) + 1
    worst = max(ok, key=lambda r: r.info.scratch, default=None)
    return {
        "compiled": len(ok),
        "rejected": [{"name": r.job.name, "error": r.error} for r in results if r.info is None],
        "budget": list(budget),
        "jobs": by_origin,
        "max_gprs": max((r.info.gprs for r in ok), default=0),
        "max_scratch": worst.info.scratch if worst else 0,
        "max_scratch_shader": worst.job.name if worst else "",
        "base": {r.job.name: r.info._asdict() for r in ok if ":" not in r.job.name},
    }


def gate(tree: str, recipe_paths: Sequence[str], compiler, jobs_n: int, max_gprs: Optional[int] = None,
         max_scratch: Optional[int] = None) -> Dict[str, object]:
    with tempfile.TemporaryDirectory() as work:
        jobs = jobs_for(tree, work, recipe_paths)
        with ThreadPoolExecutor(max_workers=max(1, jobs_n)) as ex:
            results = list(ex.map(lambda j: run_job(j, compiler, work), jobs))
    return report_of(results, budget_errors(results, max_gprs, max_scratch))


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--tree", default=os.path.normpath(os.path.join(HERE, "..")))
    ap.add_argument("--recipes", action="append", default=[], metavar="LIST")
    ap.add_argument("--report", metavar="OUT.json")
    ap.add_argument("--write-synthetic-recipes", metavar="OUT.bin")
    ap.add_argument("--max-gprs", type=int)
    ap.add_argument("--max-scratch", type=int)
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 2)
    a = ap.parse_args(argv)
    tree = glsl_vk_to_dk.checked_path(a.tree, "dir")
    paths = [glsl_vk_to_dk.checked_path(p, "file") for p in a.recipes]
    if a.write_synthetic_recipes:
        out = glsl_vk_to_dk.checked_path(a.write_synthetic_recipes, "out")
        recipes.write_atomic(out, recipes.encode(synthetic_recipe_records(synthetic_combiner_sets())))
    exe = os.environ.get("UAM", "uam")
    try:
        rep = gate(tree, paths, Uam(exe), a.jobs, a.max_gprs, a.max_scratch)
    except (GateError, recipes.RecipeError) as e:
        print(f"dksh-gate: FAIL: {e}", file=sys.stderr)
        return 1
    if a.report:
        with open(glsl_vk_to_dk.checked_path(a.report, "out"), "w", encoding="utf-8") as f:  # NOSONAR checked_path
            json.dump(rep, f, indent=1, sort_keys=True)
    for r in rep["rejected"]:
        print(f"dksh-gate: REJECT {r['name']}: {r['error']}", file=sys.stderr)
    for b in rep["budget"]:
        print(f"dksh-gate: BUDGET {b}", file=sys.stderr)
    jobs = " ".join(f"{k}={v}" for k, v in sorted(rep["jobs"].items()))
    status = "FAIL" if rep["rejected"] or rep["budget"] else "PASS"
    print(f"dksh-gate: {status} compiled={rep['compiled']} rejected={len(rep['rejected'])} {jobs} "
          f"max_gprs={rep['max_gprs']} max_scratch={rep['max_scratch']} ({rep['max_scratch_shader']})")
    return 1 if status == "FAIL" else 0


if __name__ == "__main__":
    sys.exit(main())
