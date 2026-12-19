"""`ngb build`: run the user-side stages of RECOMP_PIPELINE.md in order, resumably (ADR 0010).

    tools/ngb build --input <your .iso or extracted folder> --out <work dir outside the repo> [--dry-run]

Each stage records a fingerprint of what it consumed in `<out>/state.json`. A re-run skips every stage whose
fingerprint is unchanged and re-runs from the first one that changed; a changed stage invalidates all later ones
because each fingerprint includes the previous stage's. Logs go to `<out>/logs/`. `--out` (and therefore every
output, log and state file) must be outside this repository and outside any git work tree.

discover and lift run the pinned toolkit (tools/ngbtool/toolkit.py); apply-annotations splits hooked functions out
of gen/ (tools/ngbtool/hooksplit.py); switch-build compiles for the Switch (tools/ngbtool/switchbuild.py). When no
Switch toolchain is found, switch-build stops with exit code 7; while the Switch Makefile does not compile gen/ yet,
it stops with StageNotReady and exit code 6, after every stage before it has completed and been recorded.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional

from . import (__version__, annotations, devirt, doctor, fetch, hooksplit, icon as icon_mod, splash as splash_mod, inputs, known_hashes, mmioclassify, mmiosites,
               package, paths, pgo as pgo_mod, regpromote, backedge, rangebase, fphoist, csreload, smoke as smoke_mod, switchbuild,
               toolkit, version as version_mod, xbe, xiso)

STATE_FILE = "state.json"
LOCK_FILE = ".ngb-build.lock"
STATE_SCHEMA = 1

EXIT_OK = 0
EXIT_FAILED = 1
EXIT_USAGE = 2
EXIT_REFUSED = 5
EXIT_NOT_READY = 6
EXIT_TOOLCHAIN = 7


class ToolchainMissing(RuntimeError):
    """No Switch toolchain (devkitPro, the wrapper, or Docker with a running daemon) was found."""


class StageFailed(RuntimeError):
    pass


class StageNotReady(RuntimeError):
    """The stage needs work that can only be done and tested with the real disc."""


class Refused(RuntimeError):
    pass


@dataclass
class Options:
    input: str
    out: str
    dry_run: bool = False
    accept_unknown: bool = False
    force: bool = False
    from_stage: Optional[str] = None
    until: Optional[str] = None
    only: Optional[str] = None
    hashes: str = os.path.join(paths.REPO_ROOT, "docs", "known-hashes.md")
    lock: str = fetch.DEFAULT_LOCK
    source: Optional[str] = None
    cache: Optional[str] = None
    offline: bool = False
    archive: Optional[str] = None
    # NGB_ANNOTATIONS_ROOT: a local annotation tree (e.g. ~/ngb-local/annotations) for addresses found on the host
    # boot harness that are not reviewed for the repository yet (ADR 0023).
    annotations_root: str = os.environ.get("NGB_ANNOTATIONS_ROOT") or os.path.join(paths.REPO_ROOT, "annotations")
    switch_src: str = paths.REPO_ROOT
    game_files_mode: str = "copy"
    zpack_version: Optional[int] = None   # --zpack-version; None = package.ZPACK_DEFAULT_VERSION
    nro: Optional[str] = None
    splash: Optional[str] = None    # --splash / NGB_SPLASH: private local boot-splash background (default: the original art)
    icon: Optional[str] = None      # --icon / NGB_ICON: local JPEG for the game NRO (default: assets/icon/ngb-icon.jpg)
    vulkan: Optional[bool] = None   # --vulkan / --no-vulkan; None = NGB_VULKAN or auto (switchbuild.plan_vulkan)
    # --pgo <dir> / --no-pgo ("off"); None = NGB_PGO. A local training profile of the lifted C (ADR 0042, pgo.py).
    pgo: Optional[str] = None
    # PKG-6: a game NRO needs an annotation set for the input. --allow-no-annotations is a developer escape for
    # builds on the synthetic lift; it is never accepted for a console package (install.write_package).
    allow_no_annotations: bool = False
    annotation_set: Optional[str] = None   # --annotation-set: set folder name when verify cannot name it (--accept-unknown)
    env: Dict[str, str] = field(default_factory=lambda: dict(os.environ))


@dataclass
class Stage:
    name: str
    pipeline_no: str
    summary: str
    run: Callable[["Context"], Dict]
    fingerprint: Callable[["Context"], Dict]
    stub: bool = False


class Context:
    def __init__(self, opts: Options, log: Callable[[str], None]):
        self.o = opts
        self.log = log
        self.out = opts.out
        self.state: Dict = {"schema": STATE_SCHEMA, "stages": {}}
        self._input: Optional[inputs.Input] = None
        self.current = ""

    @property
    def input(self) -> inputs.Input:
        if self._input is None:
            self._input = inputs.classify(self.o.input)
        return self._input

    def outputs(self, stage: str) -> Dict:
        return self.state["stages"].get(stage, {}).get("outputs", {})

    def path(self, *parts) -> str:
        return os.path.join(self.out, *parts)


def _sha_text(obj) -> str:
    return hashlib.sha256(json.dumps(obj, sort_keys=True).encode()).hexdigest()


def _file_id(path: str) -> Dict:
    st = os.stat(path)
    return {"path": os.path.abspath(path), "size": st.st_size, "mtime": int(st.st_mtime)}


def _lock_digest(path: str) -> str:
    try:
        with open(path, "rb") as fh:
            return hashlib.sha256(fh.read()).hexdigest()
    except OSError:
        return "missing"


# ---- stages ---------------------------------------------------------------------------------------------------

def fp_doctor(ctx):
    return {"tool": __version__}


def run_doctor(ctx):
    checks = doctor.run_checks(doctor.Probe(env=ctx.o.env), work_dir=ctx.out)
    for line in doctor.format_report(checks).splitlines():
        ctx.log("  " + line)
    fails = [c.name for c in checks if c.status == doctor.FAIL]
    if fails:
        ctx.log("  note: doctor reports missing tools (%s); stages that need them will say so when they run"
                % ", ".join(fails))
    return {"failed_checks": fails}


def fp_verify(ctx):
    inp = ctx.input
    src = inp.image_path or inp.xbe_path
    return {"input": _file_id(src), "hashes": _lock_digest(ctx.o.hashes), "accept_unknown": ctx.o.accept_unknown}


def run_verify(ctx):
    entries = known_hashes.load(ctx.o.hashes)
    inp = ctx.input
    r = known_hashes.verify(inp.image_path or inp.xbe_path, entries)
    ctx.log("  input     %s (%s)" % (inp.path, inp.detail))
    ctx.log("  sha256    %s" % r.sha256)
    if r.header:
        h = r.header
        ctx.log("  header    title %s %r regions=%s flags=0x%X version=%d disc=%d timestamp=0x%08X"
                % (h["title_id"], h["title_name"], ",".join(h["regions"]) or "-", h["region_flags"],
                   h["version"], h["disc_number"], h["cert_timestamp"]))
    for m in r.messages:
        ctx.log("  " + m)
    is_xbe = r.header is not None
    if not known_hashes.accepted(r.code, ctx.o.accept_unknown, is_xbe):
        raise Refused("input not accepted (verdict code %d). %s" % (r.code, known_hashes.unknown_advice(r.code, is_xbe)))
    accepted_unknown = r.code not in (known_hashes.MATCH, known_hashes.SECTIONS_MATCH)
    if accepted_unknown:
        ctx.log("  WARNING: not in the known list; continuing at your own risk (--accept-unknown)")
    row = r.matched or r.identified
    set_name = None
    if row:
        set_name = ("%s-%s" % (row.region, row.version)).lower().replace(" ", "-")
    return {"sha256": r.sha256, "sections_sha256": r.sections_sha256, "verdict_code": r.code,
            "accepted_unknown": accepted_unknown, "title_id": r.title_id, "header": r.header,
            "annotation_set": set_name}


def fp_extract(ctx):
    return {"sha256": ctx.outputs("verify").get("sha256"), "kind": ctx.input.kind}


def run_extract(ctx):
    inp = ctx.input
    if inp.kind == "image":
        dest = ctx.path("game_files")
        tmp = dest + ".partial"
        import shutil
        shutil.rmtree(tmp, ignore_errors=True)
        with xiso.Image(inp.image_path) as img:
            files, dirs, nbytes = img.totals()
            ctx.log("  image     %s: %d files, %d folders, %.1f MB (%s)"
                    % (inp.image_path, files, dirs, nbytes / 1e6, img.volume.kind))
        counts = xiso.extract(inp.image_path, tmp)
        shutil.rmtree(dest, ignore_errors=True)
        os.replace(tmp, dest)
        ctx.log("  extracted %d files to %s" % (counts["files"], dest))
        return {"game_files": dest, "copied": True, **counts}
    folder = os.path.dirname(inp.xbe_path)
    ctx.log("  using the extracted folder in place (nothing copied): %s" % folder)
    return {"game_files": folder, "copied": False}


def fp_fetch(ctx):
    return {"lock": _lock_digest(ctx.o.lock), "source": ctx.o.source}


def run_fetch(ctx):
    lock = fetch.load_lock(ctx.o.lock)
    src = lock.get(ctx.o.source)
    cache = ctx.o.cache or paths.default_cache_dir(ctx.o.env)
    path = fetch.fetch(src, cache, offline=ctx.o.offline, archive=ctx.o.archive, log=lambda m: ctx.log("  " + m))
    return {"toolkit": path, "source": src.name, "commit": src.commit}


def _annotation_dir(ctx) -> Optional[str]:
    name = ctx.o.annotation_set or ctx.outputs("verify").get("annotation_set")
    return os.path.join(ctx.o.annotations_root, name) if name else None


def _guard_annotations(ctx) -> None:
    """PKG-6: refuse to go on towards a game NRO when no annotation set applies to the input."""
    try:
        annotations.describe(_annotation_dir(ctx))
    except annotations.AnnotationsRequired as e:
        if ctx.o.allow_no_annotations:
            ctx.log("  WARNING: no annotation set applies; continuing because of --allow-no-annotations (developer "
                    "builds only: the result is never packaged for a console)")
            return
        raise Refused(str(e))


def fp_lint(ctx):
    return {"set": annotations.digest(_annotation_dir(ctx))}


def run_lint(ctx):
    d = _annotation_dir(ctx)
    if not d or not os.path.isdir(d):
        ctx.log("  no annotation set for this input yet (%s); later stages will run on the toolkit's own "
                "discovery only" % (d or "the input matched no known-hashes row"))
        return {"set": None, "allowed_none": bool(ctx.o.allow_no_annotations)}
    sets, files, problems = annotations.lint([d])
    for p in problems:
        ctx.log("  " + str(p))
    if problems:
        raise StageFailed("%d problem(s) in the annotation set %s" % (len(problems), d))
    ctx.log("  annotation set %s: %d file(s) ok" % (d, files))
    out = {"set": d}
    try:
        out.update(annotation_name=os.path.basename(os.path.normpath(d)), annotation_files=annotations.set_files(d),
                   annotation_sha256=annotations.digest(d))
    except OSError:
        pass
    return out


def fp_parse(ctx):
    return {"sha256": ctx.outputs("verify").get("sha256")}


def run_parse(ctx):
    data = ctx.input.read_xbe()
    info = xbe.summary(xbe.parse(data))
    out = ctx.path("analysis")
    os.makedirs(out, exist_ok=True)
    p = os.path.join(out, "xbe_summary.json")
    with open(p, "w", encoding="utf-8") as fh:
        json.dump(info, fh, indent=2)
    ctx.log("  %d sections, %d kernel imports, entry %s -> %s"
            % (len(info["sections"]), len(info["kernel_imports"]), info["entry_point"], p))
    return {"summary": p}


def fp_chain(ctx):
    return {"sha256": ctx.outputs("verify").get("sha256"), "toolkit": ctx.outputs("fetch-recompiler").get("commit")}


# ---- toolkit stages (RECOMP_PIPELINE.md stages 6 and 7) --------------------------------------------------------

def _toolkit_xbe(ctx) -> str:
    inp = ctx.input
    if inp.kind != "image":
        return inp.xbe_path
    game = ctx.outputs("extract").get("game_files") or ctx.path("game_files")
    p = toolkit.find_file_ci(game, "default.xbe")
    if not p:
        raise StageFailed("no default.xbe in %s; run the extract stage again (--from extract)" % game)
    return p


def _toolkit_python(ctx) -> str:
    f = ctx.outputs("fetch-recompiler")
    cache = ctx.o.cache or paths.default_cache_dir(ctx.o.env)
    tag = "%s@%s" % (f.get("source"), (f.get("commit") or "")[:12])
    try:
        return toolkit.ensure_python(cache, tag, ctx.o.env, ctx.o.offline, lambda m: ctx.log("  " + m))
    except toolkit.ToolkitError as e:
        raise StageFailed(str(e))


def _toolkit_dir(ctx) -> str:
    kit = ctx.outputs("fetch-recompiler").get("toolkit")
    if not kit or not os.path.isdir(os.path.join(kit, "tools")):
        raise StageFailed("the toolkit folder %r has no tools/; run fetch-recompiler again (--from fetch-recompiler)"
                          % kit)
    return kit


def _toolkit_run(ctx, py: str, module: str, args, log_name: str) -> None:
    kit = _toolkit_dir(ctx)
    try:
        toolkit.run_module(py, kit, module, args, ctx.path("logs", log_name), ctx.o.env, lambda m: ctx.log("  " + m))
    except toolkit.ToolkitError as e:
        raise StageFailed(str(e))


def fp_discover(ctx):
    return {**fp_chain(ctx), "requirements": list(toolkit.REQUIREMENTS),
            "python": ctx.o.env.get("NGB_TOOLKIT_PYTHON"), "vtable_padding_seeds": 1, "call_table_seeds": 1}


def run_discover(ctx):
    xbe_path = _toolkit_xbe(ctx)
    _toolkit_dir(ctx)
    py = _toolkit_python(ctx)
    a = ctx.path("analysis")
    d_disasm, d_func, d_abi = (os.path.join(a, n) for n in ("disasm", "func_id", "abi"))
    for d in (d_disasm, d_func, d_abi):
        os.makedirs(d, exist_ok=True)
    analysis_json = os.path.join(a, "default_analysis.json")
    seeds = toolkit.seed_files(ctx.outputs("lint-annotations").get("set"), os.path.join(a, "seeds"))
    ctx.log("  xbe       %s" % xbe_path)
    ctx.log("  seeds     %d file(s) from the annotation set" % len(seeds))
    logn = "discover-toolkit.log"
    _toolkit_run(ctx, py, "xbe_parser", [xbe_path, "--json", analysis_json], logn)
    seed_args = []
    for s in seeds:
        seed_args += ["--seed-functions", s]

    def disasm_and_identify(extra):
        _toolkit_run(ctx, py, "disasm", [xbe_path, "--force", "--analysis-json", analysis_json, "-o", d_disasm]
                     + seed_args + extra, logn)
        _toolkit_run(ctx, py, "func_id", [xbe_path, "--functions", os.path.join(d_disasm, "functions.json"),
                                          "--strings", os.path.join(d_disasm, "strings.json"),
                                          "--xrefs", os.path.join(d_disasm, "xrefs.json"), "-o", d_func], logn)

    disasm_and_identify([])
    # Second pass: vtable methods (toolkit.vtable_padding_seeds) and indexed call-table entries
    # (toolkit.call_table_seeds) that disasm folded into padding, so the lift has a body for every such slot instead
    # of an icall miss that returns 0.
    vt = _vtable_seeds(xbe_path, d_disasm, d_func)
    vt_starts = {s["start"] for s in vt}
    ct = [s for s in _call_table_seeds(xbe_path, d_disasm) if s["start"] not in vt_starts]
    extra = []
    for name, seeds_list in (("seeds_vtable_padding.json", vt), ("seeds_call_tables.json", ct)):
        if seeds_list:
            p = os.path.join(a, "seeds", name)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w", encoding="utf-8") as fh:
                json.dump(seeds_list, fh, indent=1)
            extra += ["--seed-functions", p]
    if extra:
        ctx.log("  %d vtable start(s) and %d call-table entr(ies) after int3 padding added as seeds; discovering "
                "again" % (len(vt), len(ct)))
        disasm_and_identify(extra)
    _toolkit_run(ctx, py, "abi_analysis", [xbe_path, "--disasm-dir", d_disasm, "--func-id-dir", d_func,
                                           "--output-dir", d_abi], logn)
    counts = {"functions": toolkit.count_json_list(os.path.join(d_disasm, "functions.json")),
              "identified": toolkit.count_json_list(os.path.join(d_func, "identified_functions.json")),
              "abi_entries": toolkit.count_json_list(os.path.join(d_abi, "abi_functions.json"))}
    if counts["functions"] <= 0:
        raise StageFailed("the toolkit found no functions (functions.json missing or empty); see %s"
                          % ctx.path("logs", logn))
    ctx.log("  found %(functions)d functions, %(identified)d classified, %(abi_entries)d ABI entries" % counts)
    return {"xbe": xbe_path, "python": py, "disasm": d_disasm, "func_id": d_func, "abi": d_abi,
            "seed_files": len(seeds), "vtable_seeds": len(vt), "table_seeds": len(ct), **counts}


def _call_table_seeds(xbe_path: str, d_disasm: str) -> List[Dict]:
    try:
        with open(xbe_path, "rb") as fh:
            data = fh.read()
        image = xbe.parse(data)
        functions = toolkit._load_list(os.path.join(d_disasm, "functions.json"))
    except (OSError, ValueError, xbe.XbeError, toolkit.ToolkitError):
        return []
    lines: List[str] = []
    asm_dir = os.path.join(d_disasm, "asm")
    if os.path.isdir(asm_dir):
        for n in sorted(os.listdir(asm_dir)):
            if n.endswith(".asm"):
                with open(os.path.join(asm_dir, n), "r", encoding="utf-8", errors="replace") as fh:
                    lines.extend(fh)
    tables = toolkit.call_tables(lines)
    if not tables:
        return []

    def section_bytes(va: int, n: int, executable: bool) -> Optional[bytes]:
        for s in image.sections:
            if executable and not s.executable:
                continue
            if s.virtual_addr <= va and va + n <= s.virtual_addr + min(s.raw_size, s.virtual_size):
                o = s.raw_addr + va - s.virtual_addr
                return data[o:o + n]
        return None

    def read32(va: int) -> Optional[int]:
        b = section_bytes(va, 4, False)
        return int.from_bytes(b, "little") if b is not None else None

    def byte_at(va: int) -> Optional[int]:
        b = section_bytes(va, 1, True)
        return b[0] if b is not None else None

    return toolkit.call_table_seeds(tables, functions, read32, byte_at)


def _vtable_seeds(xbe_path: str, d_disasm: str, d_func: str) -> List[Dict]:
    try:
        with open(xbe_path, "rb") as fh:
            data = fh.read()
        image = xbe.parse(data)
        identified = toolkit._load_list(os.path.join(d_func, "identified_functions.json"))
        functions = toolkit._load_list(os.path.join(d_disasm, "functions.json"))
    except (OSError, ValueError, xbe.XbeError, toolkit.ToolkitError):
        return []
    code = [s for s in image.sections if s.executable]

    def byte_at(va: int) -> Optional[int]:
        for s in code:
            if s.virtual_addr <= va < s.virtual_addr + min(s.raw_size, s.virtual_size):
                return data[s.raw_addr + va - s.virtual_addr]
        return None

    return toolkit.vtable_padding_seeds(identified, functions, byte_at)


def fp_lift(ctx):
    return {**fp_chain(ctx), "split": toolkit.LIFT_SPLIT}


def run_lift(ctx):
    disc = ctx.outputs("discover")
    py = disc.get("python") or _toolkit_python(ctx)
    gen = ctx.path("gen")
    rec = ctx.path("analysis", "recomp")
    os.makedirs(gen, exist_ok=True)
    os.makedirs(rec, exist_ok=True)
    args = [disc["xbe"], "--all", "--split", str(toolkit.LIFT_SPLIT), "--gen-dir", gen, "-o", rec,
            "--disasm-dir", disc["disasm"], "--func-id-dir", disc["func_id"], "--abi-dir", disc["abi"],
            "--icall-sites", os.path.join(rec, "icall_sites.json")]
    manual = toolkit.manual_functions_file(ctx.outputs("lint-annotations").get("set"), rec)
    if manual:
        args += ["--manual-functions", manual]
    _toolkit_run(ctx, py, "recomp", args, "lift-toolkit.log")
    try:
        with open(os.path.join(rec, "summary.json"), "r", encoding="utf-8") as fh:
            stats = json.load(fh)
    except (OSError, ValueError) as e:
        raise StageFailed("the lifter wrote no readable summary.json in %s: %s" % (rec, e))
    files = [f for f in stats.get("files", []) if isinstance(f, str)]
    pruned = toolkit.prune_stale(gen, files) if files else 0
    c_files = sorted(f for f in os.listdir(gen) if f.endswith(".c"))
    result = {"gen": gen, "translated": stats.get("translated"), "total": stats.get("total"),
              "failed": stats.get("failed"), "lines": stats.get("total_lines"), "c_files": len(c_files),
              "chunks": stats.get("num_chunks"), "unresolved_stubs": stats.get("unresolved_stubs", 0),
              "manual": bool(manual), "pruned": pruned}
    if not c_files:
        raise StageFailed("the lifter wrote no .c files into %s; see %s" % (gen, ctx.path("logs", "lift-toolkit.log")))
    ctx.log("  lifted %s/%s functions (%s failed), %s lines of C in %d .c files -> %s"
            % (result["translated"], result["total"], result["failed"], result["lines"], len(c_files), gen))
    return result


# ---- local hook split and Switch build (RECOMP_PIPELINE.md stages 8 and 10) -------------------------------------

def _mmio_options(ctx) -> mmioclassify.Options:
    """NGB_MMIO_CLASSIFY (auto | off | const | all; default auto) and the local fault-site list. auto, the measured
    policy of ADR 0021 PERF-11: `const` plus the site list when one is given, otherwise `all` (every non-stack access
    range-guarded).

    NGB_MMIO_SITES names the list. With NGB_MMIO_SITES_BINARY (the harness binary of that run, built with
    GEN_OPT="-O2 -fno-inline") it is the file the run wrote through NGB_MMIO_SITES_OUT, mapped to lifted functions
    here with the binary's symbol table (mmiosites.py); without it, a JSON list of "0x<VA>" strings. Both name game
    code locations, so both must be outside this repository and any git work tree (e.g. under ~/ngb-local); this
    stage is the only way to reach mmiosites.py (MMIO-CLI, standing policy)."""
    cached = getattr(ctx, "_mmio_opts", None)
    if cached is not None:
        return cached
    mode = (ctx.o.env.get("NGB_MMIO_CLASSIFY") or "auto").strip()
    if mode not in mmioclassify.MODES + ("auto",):
        raise StageFailed("NGB_MMIO_CLASSIFY must be one of auto, %s, got %r" % (", ".join(mmioclassify.MODES), mode))
    vas = frozenset()
    path, binary = ctx.o.env.get("NGB_MMIO_SITES"), ctx.o.env.get("NGB_MMIO_SITES_BINARY")
    if binary and not path:
        raise StageFailed("NGB_MMIO_SITES_BINARY is set without NGB_MMIO_SITES (the run's NGB_MMIO_SITES_OUT file)")
    if path:
        try:
            path = paths.require_outside_repo(path, "NGB_MMIO_SITES")
            if binary:
                binary = paths.require_outside_repo(binary, "NGB_MMIO_SITES_BINARY")
        except paths.OutsideRepoError as e:
            raise Refused(str(e))
        try:
            with open(path, "r", encoding="utf-8") as fh:
                text = fh.read()
            if binary:
                r = mmiosites.function_vas(text, mmiosites.read_symbols(binary))
                vas = frozenset(r["functions"])
                ctx._mmio_note = ("MMIO fault sites: %d lifted function(s); faults in lifted code %d, elsewhere %d"
                                  % (len(vas), r["faults_in_lifted"], r["faults_elsewhere"]))
            else:
                lst = json.loads(text)
                if not isinstance(lst, list):
                    raise ValueError("not a list")
                vas = frozenset(int(v, 16) for v in lst)
        except (OSError, ValueError, TypeError, subprocess.CalledProcessError) as e:
            raise StageFailed("NGB_MMIO_SITES=%s could not be read as %s (%s)"
                              % (path, "a fault-site file of NGB_MMIO_SITES_BINARY" if binary
                                 else "a JSON list of hex addresses", e))
    if mode == "auto":
        mode = "const" if vas else "all"
    opts = mmioclassify.Options(mode=mode, site_vas=vas)
    ctx._mmio_opts = opts
    return opts


def fp_apply(ctx):
    m = _mmio_options(ctx)
    # The site list enters the fingerprint as a hash: state.json keeps no game addresses.
    sites = hashlib.sha256(",".join("%08X" % v for v in sorted(m.site_vas)).encode()).hexdigest()
    return {**fp_chain(ctx), "set": annotations.digest(ctx.outputs("lint-annotations").get("set")),
            "version": hooksplit.VERSION, "mmio": [mmioclassify.VERSION, m.mode, sites]}


def run_apply(ctx):
    gen = ctx.outputs("lift").get("gen") or ctx.path("gen")
    ann = ctx.outputs("lint-annotations").get("set")
    mmio = _mmio_options(ctx)
    if getattr(ctx, "_mmio_note", None):
        ctx.log("  " + ctx._mmio_note)
    try:
        c = hooksplit.apply(gen, ann, ctx.path("analysis", "apply-annotations"), lambda m: ctx.log("  " + m),
                            mmio=mmio)
    except hooksplit.HookSplitError as e:
        raise StageFailed(str(e))
    ctx.log("  MMIO: %(mmio_direct)d direct and %(mmio_guarded)d guarded accesses, %(mmio_blocks)d block string "
            "operations checked, %(mmio_skipped)d left to the fault path; %(mmio_site_functions)d of %(mmio_site_list)d "
            "fault-site functions found (a site list is optional: without one every access is guarded)" % c)
    ctx.log("  %(functions)d lifted functions in %(chunks)d chunks (%(failed_stubs)d failed stubs); %(hooks)d hooked "
            "(%(hooks_fallback)d with fallback), %(patched_entries)d entry patches, %(manual_listed)d hand-written "
            "(%(manual_removed)d bodies removed here); %(chunks_modified)d chunks edited, %(restored)d restored "
            "from an earlier run" % c)
    return dict(c, gen=gen)


# ---- devirtualised indirect calls (ADR 0030 item d, tools/ngbtool/devirt.py) ------------------------------------

DEVIRT_MODES = ("on", "off")


def _devirt_mode(ctx) -> str:
    """NGB_DEVIRT: on (default: every indirect-call site carries the recording hook, and gets guarded direct arms
    when NGB_ICALL_SITES names a recorded target set) or off (the lift as split)."""
    mode = (ctx.o.env.get("NGB_DEVIRT") or "on").strip()
    if mode not in DEVIRT_MODES:
        raise StageFailed("NGB_DEVIRT must be one of %s, got %r" % (", ".join(DEVIRT_MODES), mode))
    return mode


def _devirt_arity(ctx) -> int:
    v = (ctx.o.env.get("NGB_DEVIRT_MAX_ARITY") or str(devirt.MAX_ARITY)).strip()
    try:
        n = int(v)
    except ValueError:
        n = -1
    if not 1 <= n <= 16:
        raise StageFailed("NGB_DEVIRT_MAX_ARITY must be a whole number from 1 to 16, got %r" % v)
    return n


def _devirt_poly(ctx) -> bool:
    """NGB_DEVIRT_POLY: off (default: sites with more than NGB_DEVIRT_MAX_ARITY targets stay generic) or top (arm
    their hottest targets when those carry at least half of the site's recorded calls)."""
    v = (ctx.o.env.get("NGB_DEVIRT_POLY") or "off").strip()
    if v not in ("off", "top"):
        raise StageFailed("NGB_DEVIRT_POLY must be off or top, got %r" % v)
    return v == "top"


def _devirt_sites_path(ctx) -> Optional[str]:
    """NGB_ICALL_SITES: the target-set file `ngb icall-sites` wrote. It names game code addresses, so it must be
    outside this repository and any git work tree (e.g. under ~/ngb-local)."""
    path = ctx.o.env.get("NGB_ICALL_SITES")
    if not path:
        return None
    try:
        return paths.require_outside_repo(path, "NGB_ICALL_SITES")
    except paths.OutsideRepoError as e:
        raise Refused(str(e))


def fp_devirt(ctx):
    path = _devirt_sites_path(ctx)
    digest = None
    if path:
        try:
            with open(path, "rb") as fh:
                digest = hashlib.sha256(fh.read()).hexdigest()
        except OSError as e:
            raise StageFailed("NGB_ICALL_SITES=%s could not be read: %s" % (path, e))
    # The target set enters the fingerprint as a hash only: state.json keeps no game addresses.
    return {**fp_chain(ctx), "apply": ctx.state["stages"].get("apply-annotations", {}).get("fingerprint"),
            "version": devirt.VERSION, "mode": _devirt_mode(ctx), "max_arity": _devirt_arity(ctx),
            "poly_top": _devirt_poly(ctx), "sites": digest}


def run_devirt(ctx):
    gen = ctx.outputs("apply-annotations").get("gen") or ctx.path("gen")
    mode = _devirt_mode(ctx)
    if mode == "off":
        ctx.log("  devirtualisation off (NGB_DEVIRT=off): later stages use the lift as split")
        return {"gen": gen, "mode": mode}
    path = _devirt_sites_path(ctx)
    try:
        sites = devirt.load_sites(path) if path else None
    except (OSError, devirt.DevirtError) as e:
        raise StageFailed("NGB_ICALL_SITES=%s: %s" % (path, e))
    if not path:
        ctx.log("  no NGB_ICALL_SITES: every site gets the recording hook only (record with `ngb icall-sites`)")
    try:
        d = devirt.apply(gen, ctx.path("gen-devirt"), sites, devirt.Options(max_arity=_devirt_arity(ctx), poly_top=_devirt_poly(ctx)),
                         lambda m: ctx.log("  " + m))
    except (devirt.DevirtError, OSError) as e:
        raise StageFailed(str(e))
    return dict(d, gen=ctx.path("gen-devirt"), mode=mode, recorded=bool(path))


# ---- register promotion (ADR 0030 item 5, tools/ngbtool/regpromote.py) -----------------------------------------

REGPROMOTE_MODES = ("on", "all", "gpr", "off")


def _regpromote_mode(ctx) -> str:
    """NGB_REGPROMOTE: on (GPRs, XMM as vector locals, MMX; default), all (also the x87 stack: measured no better in
    gameplay, PERF-15), gpr, off."""
    mode = (ctx.o.env.get("NGB_REGPROMOTE") or "on").strip()
    if mode not in REGPROMOTE_MODES:
        raise StageFailed("NGB_REGPROMOTE must be one of %s, got %r" % (", ".join(REGPROMOTE_MODES), mode))
    return mode


def _regpromote_mmio_sync_all(ctx) -> bool:
    """NGB_REGPROMOTE_MMIO_SYNC: guarded (default; the guarded MMIO accessors stay plain statements, ADR 0030 item 5)
    or all (they are sync points too)."""
    v = (ctx.o.env.get("NGB_REGPROMOTE_MMIO_SYNC") or "guarded").strip()
    if v not in ("guarded", "all"):
        raise StageFailed("NGB_REGPROMOTE_MMIO_SYNC must be guarded or all, got %r" % v)
    return v == "all"


def fp_promote(ctx):
    return {**fp_chain(ctx), "apply": ctx.state["stages"].get("apply-annotations", {}).get("fingerprint"),
            "devirt": ctx.state["stages"].get("devirtualise", {}).get("fingerprint"),
            "version": regpromote.VERSION, "backedge": backedge.VERSION, "rangebase": rangebase.VERSION,
            "fphoist": fphoist.VERSION, "csreload": csreload.VERSION, "mode": _regpromote_mode(ctx),
            "mmio_sync_all": _regpromote_mmio_sync_all(ctx)}


def run_promote(ctx):
    gen = (ctx.outputs("devirtualise").get("gen") or ctx.outputs("apply-annotations").get("gen")
           or ctx.path("gen"))
    mode = _regpromote_mode(ctx)
    out = ctx.path("gen-promoted")
    if mode == "off":
        ctx.log("  register promotion off (NGB_REGPROMOTE=off): switch-build compiles the lift as split")
        if os.path.isdir(out):
            shutil.rmtree(out)
        # Loop back edges are marked in every build (ADR 0041 R2): the copy keeps the lift itself unedited.
        d = backedge.apply_dir(gen, out, lambda m: ctx.log("  " + m))
        d.update(rangebase.apply_dir(out, lambda m: ctx.log("  " + m)))
        d.update(fphoist.apply_dir(out, lambda m: ctx.log("  " + m)))
        return dict(d, gen=out, mode=mode)
    opts = regpromote.Options(xmm=mode in ("on", "all"), mmx=mode in ("on", "all"), x87=mode == "all",
                              mmio_sync_all=_regpromote_mmio_sync_all(ctx))
    if os.path.isdir(out):
        shutil.rmtree(out)
    try:
        d = regpromote.apply(gen, out, opts, lambda m: ctx.log("  " + m))
        d.update(backedge.apply_dir(out, out, lambda m: ctx.log("  " + m)))
        d.update(rangebase.apply_dir(out, lambda m: ctx.log("  " + m)))
        d.update(fphoist.apply_dir(out, lambda m: ctx.log("  " + m)))
        d.update(csreload.apply_dir(out, lambda m: ctx.log("  " + m)))
    except (regpromote.RegPromoteError, OSError) as e:
        raise StageFailed(str(e))
    return dict(d, gen=out, mode=mode)


def fp_switch(ctx):
    sp = _splash_fp(splash_mod.resolve(ctx.o.splash, ctx.o.env))
    return {**fp_chain(ctx), **({"splash": sp} if sp else {}), "apply": ctx.state["stages"].get("apply-annotations", {}).get("fingerprint"),
            "promote": ctx.state["stages"].get("promote-registers", {}).get("fingerprint"),
            "makefile": _lock_digest(os.path.join(ctx.o.switch_src, "Makefile")),
            "src": _tree_digest(os.path.join(ctx.o.switch_src, "src")),
            "vulkan": switchbuild.vulkan_fingerprint(ctx.o.vulkan, ctx.o.env),
            **_pgo_fp(ctx),
            "version": _lock_digest(os.path.join(ctx.o.switch_src, "VERSION")),
            "icon": _lock_digest(icon_mod.resolve(ctx.o.icon, ctx.o.env) or
                                 os.path.join(ctx.o.switch_src, "assets", "icon", "ngb-icon.jpg"))}


def _pgo_fp(ctx) -> Dict:
    # Only when a profile is in use (asked for, or <out>/pgo present), so a build without PGO keeps its earlier
    # fingerprint (no rebuild).
    d = pgo_mod.requested(ctx.o.pgo, ctx.o.env, ctx.path(pgo_mod.DEFAULT_DIR))
    if not d:
        return {}
    try:
        return {"pgo": pgo_mod.fingerprint(d) if os.path.isdir(d) else "missing"}
    except OSError:
        return {"pgo": "unreadable"}


def _splash_fp(path: Optional[str]) -> Optional[str]:
    # Content hash of the override (None = original art); a missing file is reported by the stage, not here.
    try:
        return splash_mod.sha256_file(path) if path else None
    except OSError:
        return "unreadable"


def _tree_digest(root: str) -> str:
    h = hashlib.sha256()
    for dirpath, dirnames, files in os.walk(root):
        dirnames.sort()
        for f in sorted(files):
            p = os.path.join(dirpath, f)
            st = os.stat(p)
            h.update(("%s %d %d\n" % (os.path.relpath(p, root), st.st_size, int(st.st_mtime))).encode())
    return h.hexdigest()


def lift_dir(stages: Dict) -> Optional[str]:
    """The generated-C folder the NRO is built from, from a state's `stages` (None when no lift is recorded)."""
    def o(n):
        return stages.get(n, {}).get("outputs", {})
    return o("promote-registers").get("gen") or o("devirtualise").get("gen") or o("apply-annotations").get("gen")


def _guard_console_mmio(ctx) -> None:
    """The Switch has no reserved guest space and no MMIO fault handler (ADR 0018 is host only): an access the
    classifier left to the fault path reaches no device there. So the NRO is built only from a lift where every
    non-stack access is guarded (NGB_MMIO_CLASSIFY auto without a site list, or all) and none was skipped; plain
    in-window RAM and the 0x80000000 alias are then served by the console layout of ngb_gen_prelude.h."""
    out = ctx.outputs("apply-annotations")
    mode = _mmio_options(ctx).mode
    skipped = out.get("mmio_skipped")
    problems = []
    if mode != "all":
        problems.append("NGB_MMIO_CLASSIFY resolves to %r, not 'all': unclassified accesses would rely on the fault "
                        "path" % mode)
    if skipped is None:
        problems.append("stage apply-annotations recorded no MMIO counts (run it again)")
    elif skipped:
        problems.append("%d access(es) were left to the fault path (shapes the classifier does not rewrite; see "
                        "tools/ngbtool/mmioclassify.py)" % skipped)
    if problems:
        raise StageFailed("the Switch has no MMIO fault handler, so the game NRO is not built from this lift: "
                          + "; ".join(problems))


def run_switch(ctx):
    _guard_annotations(ctx)
    _guard_console_mmio(ctx)
    env = ctx.o.env
    try:
        jobs = int(env.get("NGB_BUILD_JOBS") or 0)
    except ValueError:
        raise StageFailed("NGB_BUILD_JOBS must be a whole number, got %r" % env.get("NGB_BUILD_JOBS"))
    if jobs <= 0:
        jobs = doctor.suggested_jobs(doctor.Probe(env=env).memory_gb()[1])
    gen = (ctx.outputs("promote-registers").get("gen") or ctx.outputs("devirtualise").get("gen")
           or ctx.outputs("apply-annotations").get("gen") or ctx.path("gen"))
    kit = ctx.outputs("fetch-recompiler").get("toolkit") or ""
    try:
        prof = pgo_mod.resolve(ctx.o.pgo, gen, ctx.o.switch_src, ctx.outputs("fetch-recompiler").get("commit"), env,
                               auto_dir=ctx.path(pgo_mod.DEFAULT_DIR), log=lambda m: ctx.log("  " + m))
    except pgo_mod.PgoError as e:
        raise StageFailed(str(e))
    try:
        res = switchbuild.build(ctx.o.switch_src, ctx.path("build"), gen, kit, jobs, env,
                                ctx.path("logs", "switch-build.log"), lambda m: ctx.log("  " + m),
                                vulkan=ctx.o.vulkan, icon=icon_mod.resolve(ctx.o.icon, env),
                                splash=splash_mod.resolve(ctx.o.splash, env),
                                pgo=prof, order=pgo_mod.order_file(prof))
        res["pgo"] = {"gcda": len(pgo_mod.gcda_files(prof)), "sha256": pgo_mod.fingerprint(prof),
                      "order": bool(pgo_mod.order_file(prof))} if prof else None
        # Provenance for the package smoke run: which lift this NRO came from (PKG-6).
        res["gen"] = gen
        res["gen_sha256"] = smoke_mod.tree_sha256(gen)
        try:
            res["annotations"] = annotations.describe(_annotation_dir(ctx))
        except annotations.AnnotationsRequired:
            res["annotations"] = None
        return res
    except switchbuild.ToolchainMissing as e:
        raise ToolchainMissing(str(e))
    except switchbuild.NotWired as e:
        raise StageNotReady("stage switch-build (RECOMP_PIPELINE.md stage 10) is not wired yet: %s Every stage "
                            "before it is recorded in %s, so a later `ngb build` resumes here."
                            % (e, ctx.path(STATE_FILE)))
    except switchbuild.BuildFailed as e:
        raise StageFailed(str(e))


def fp_package(ctx):
    nro = ctx.o.nro or ctx.path("build", package.NRO_NAME)
    return {"nro": _file_id(nro) if os.path.isfile(nro) else None, "mode": ctx.o.game_files_mode,
            "zpack_version": ctx.o.zpack_version,
            "game_files": ctx.outputs("extract").get("game_files")}


def run_package(ctx):
    rep = package.assemble(ctx.out, nro=ctx.o.nro, game_files=ctx.outputs("extract").get("game_files"),
                           game_mode=ctx.o.game_files_mode, offline=ctx.o.offline, log=lambda m: ctx.log("  " + m),
                           zpack_version=ctx.o.zpack_version,
                           cache_dir=ctx.o.cache or paths.default_cache_dir(ctx.o.env),
                           provenance={"input_sha256": ctx.outputs("verify").get("sha256"),
                                       "accepted_unknown": ctx.outputs("verify").get("accepted_unknown"),
                                       "toolkit_commit": ctx.outputs("fetch-recompiler").get("commit"),
                                       "ngbtool": __version__})
    for w in rep.warnings:
        ctx.log("  " + w)
    ctx.log("  copy the contents of %s to the root of your SD card" % rep.sd_root)
    return {"dist": rep.dist, "files": rep.files, "bytes": rep.bytes}


STAGES: List[Stage] = [
    Stage("doctor", "0", "check the toolchain (advisory)", run_doctor, fp_doctor),
    Stage("verify", "2", "hash default.xbe, read its header, compare with docs/known-hashes.md", run_verify, fp_verify),
    Stage("extract", "3", "unpack the disc image (pure Python XDVDFS) or use the folder in place", run_extract, fp_extract),
    Stage("fetch-recompiler", "4", "pinned toolkit from deps/recompiler.lock into the cache", run_fetch, fp_fetch),
    Stage("parse", "5", "XBE layout summary (addresses only) into analysis/", run_parse, fp_parse),
    Stage("lint-annotations", "6 seeds", "validate this input's annotation set", run_lint, fp_lint),
    Stage("discover", "6", "toolkit function discovery with our seeds", run_discover, fp_discover),
    Stage("lift", "7", "toolkit lifter: x86 to C into gen/", run_lift, fp_lift),
    Stage("apply-annotations", "8", "local hook split of gen/ (hooks.json, manual_functions.json, patches.json)",
          run_apply, fp_apply),
    Stage("devirtualise", "8a", "guarded direct arms for recorded indirect-call targets, gen/ into gen-devirt/ "
          "(NGB_ICALL_SITES, NGB_DEVIRT, ADR 0030 item d)", run_devirt, fp_devirt),
    Stage("promote-registers", "8b", "register promotion and loop back-edge barriers of gen/ into gen-promoted/ "
          "(NGB_REGPROMOTE, ADR 0030; ADR 0041 R2)",
          run_promote, fp_promote),
    Stage("switch-build", "10", "devkitA64 build to build/ngb-switch.nro (devkitPro, wrapper or Docker)",
          run_switch, fp_switch),
    Stage("package", "11", "assemble dist/sd/switch/ngb-switch/ for the SD card", run_package, fp_package),
]
STAGE_NAMES = [s.name for s in STAGES]


# ---- driver ---------------------------------------------------------------------------------------------------

def _load_state(path: str) -> Dict:
    try:
        with open(path, "r", encoding="utf-8") as fh:
            st = json.load(fh)
        if st.get("schema") == STATE_SCHEMA and isinstance(st.get("stages"), dict):
            return st
    except (OSError, ValueError):
        pass
    return {"schema": STATE_SCHEMA, "stages": {}}


def _save_state(path: str, state: Dict) -> None:
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(state, fh, indent=2, sort_keys=True)
    os.replace(tmp, path)


class _BuildLock:
    def __init__(self, path: str):
        self.path = path

    def __enter__(self):
        for _ in range(2):
            try:
                fd = os.open(self.path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
                os.write(fd, str(os.getpid()).encode())
                os.close(fd)
                return self
            except FileExistsError:
                try:
                    with open(self.path) as fh:
                        pid = int(fh.read().strip() or "0")
                    if pid <= 0:
                        # Empty or garbled file (a crash between create and write). os.kill(0, 0) would signal
                        # our own process group and "succeed", locking the folder forever.
                        raise ValueError("no pid in the lock file")
                    os.kill(pid, 0)
                except PermissionError:
                    pass    # the process exists but belongs to another user: the lock is live
                except (ValueError, OSError):
                    os.unlink(self.path)    # stale lock from a crashed run
                    continue
                raise Refused("another `ngb build` (pid %d) is using %s" % (pid, os.path.dirname(self.path)))
        raise Refused("could not take the build lock %s" % self.path)

    def __exit__(self, *exc):
        try:
            os.unlink(self.path)
        except OSError:
            pass


def _select(opts: Options) -> List[Stage]:
    names = STAGE_NAMES
    for n in (opts.from_stage, opts.until, opts.only):
        if n and n not in names:
            raise Refused("unknown stage %r (stages: %s)" % (n, ", ".join(names)))
    if opts.only:
        return [STAGES[names.index(opts.only)]]
    end = names.index(opts.until) + 1 if opts.until else len(names)
    return STAGES[:end]


def run(opts: Options, out=None) -> int:
    """Run (or with dry_run, print) the stages. Returns the process exit code."""
    out = out or sys.stdout

    def say(msg: str):
        print(msg, file=out)

    try:
        opts.out = paths.require_outside_repo(opts.out, "--out")
        if opts.cache:
            opts.cache = paths.require_outside_repo(opts.cache, "--cache")
        else:
            # $NGB_CACHE (or $NGB_LOCAL/cache) gets the same wall as --cache.
            paths.require_outside_repo(paths.default_cache_dir(opts.env), "the cache folder ($NGB_CACHE/$NGB_LOCAL)")
        stages = _select(opts)
    except (paths.OutsideRepoError, Refused) as e:
        say("refused: %s" % e)
        return EXIT_REFUSED

    state_path = os.path.join(opts.out, STATE_FILE)
    if opts.dry_run:
        state = _load_state(state_path)
        say("dry run: only the input's headers and the state file are read, nothing is written")
        say("input  %s" % os.path.abspath(os.path.expanduser(opts.input)))
        # Recognise the input now (volume descriptor and directory tables only, no hashing), so a wrong path or an
        # unreadable image is reported here rather than after the first stages of a real run.
        try:
            inp = inputs.classify(opts.input)
            if inp.kind == "image":
                with xiso.Image(inp.image_path) as img:
                    e = img.find("default.xbe")
                    if e is None or e.is_dir:
                        raise inputs.InputError("the disc image %s has no default.xbe at its root" % inp.image_path)
                    files, _, nbytes = img.totals()
                    say("       %s, partition at 0x%X; %d files, %.1f MB; default.xbe %d bytes"
                        % (img.volume.kind, img.volume.partition_offset, files, nbytes / 1e6, e.size))
                if inp.image_path != inp.path:
                    say("       image file %s" % inp.image_path)
            else:
                say("       %s: %s" % (inp.detail, inp.xbe_path))
        except (OSError, ValueError) as e:
            say("input not usable: %s" % e)
            return EXIT_FAILED
        say("out    %s  (logs in %s)" % (opts.out, os.path.join(opts.out, "logs")))
        forced = opts.force
        for i, s in enumerate(stages, 1):
            if opts.from_stage == s.name:
                forced = True
            rec = state["stages"].get(s.name, {})
            if s.stub:
                what = "STUB: stops here until it is implemented with the founder's disc"
            elif rec.get("status") == "done" and not forced:
                what = "done earlier; skipped if its inputs are unchanged"
            else:
                what = "would run"
            say("[%2d] %-18s %-8s %s\n     -> %s" % (i, s.name, "(" + s.pipeline_no + ")", s.summary, what))
        return EXIT_OK

    os.makedirs(os.path.join(opts.out, "logs"), exist_ok=True)
    log_path = os.path.join(opts.out, "logs", time.strftime("build-%Y%m%d-%H%M%S.log"))
    logf = open(log_path, "a", encoding="utf-8")

    def log(msg: str):
        say(msg)
        logf.write(time.strftime("%H:%M:%S ") + msg + "\n")
        logf.flush()

    try:
        with _BuildLock(os.path.join(opts.out, LOCK_FILE)):
            ctx = Context(opts, log)
            ctx.state = _load_state(state_path)
            ctx.state["input"] = os.path.abspath(os.path.expanduser(opts.input))
            log("ngb build %s -> %s (log %s)" % (ctx.state["input"], opts.out, log_path))
            forced = opts.force or bool(opts.only)
            for i, s in enumerate(stages, 1):
                ctx.current = s.name
                if s.name == "lint-annotations" and any(x.name == "switch-build" for x in stages):
                    # Before the hours of discover and lift, not after them (PKG-6).
                    try:
                        _guard_annotations(ctx)
                    except Refused as e:
                        log("[%2d] %s: REFUSED: %s" % (i, s.name, e))
                        return EXIT_REFUSED
                if opts.from_stage == s.name:
                    forced = True
                rec = ctx.state["stages"].get(s.name, {})
                idx = STAGE_NAMES.index(s.name)
                prev_fp = ctx.state["stages"].get(STAGE_NAMES[idx - 1], {}).get("fingerprint", "") if idx else ""
                try:
                    fp = _sha_text({"own": s.fingerprint(ctx), "prev": prev_fp})
                except Refused as e:
                    log("[%2d] %s: REFUSED: %s" % (i, s.name, e))
                    return EXIT_REFUSED
                except (StageFailed, OSError, inputs.InputError, ValueError) as e:
                    log("[%2d] %s: FAILED: %s" % (i, s.name, e))
                    return EXIT_FAILED
                if rec.get("status") == "done" and rec.get("fingerprint") == fp and not forced:
                    log("[%2d] %s: up to date, skipped" % (i, s.name))
                    continue
                log("[%2d] %s: %s" % (i, s.name, s.summary))
                rec = {"status": "running", "started": time.time(), "fingerprint": fp}
                ctx.state["stages"][s.name] = rec
                for later in STAGE_NAMES[STAGE_NAMES.index(s.name) + 1:]:
                    ctx.state["stages"].pop(later, None)
                _save_state(state_path, ctx.state)
                try:
                    rec["outputs"] = s.run(ctx) or {}
                except StageNotReady as e:
                    rec.update(status="not-ready", message=str(e), finished=time.time())
                    _save_state(state_path, ctx.state)
                    log("[%2d] %s: NOT READY\n%s" % (i, s.name, e))
                    return EXIT_NOT_READY
                except ToolchainMissing as e:
                    rec.update(status="no-toolchain", message=str(e), finished=time.time())
                    _save_state(state_path, ctx.state)
                    log("[%2d] %s: TOOLCHAIN MISSING: %s" % (i, s.name, e))
                    return EXIT_TOOLCHAIN
                except Refused as e:
                    rec.update(status="refused", message=str(e), finished=time.time())
                    _save_state(state_path, ctx.state)
                    log("[%2d] %s: REFUSED: %s" % (i, s.name, e))
                    return EXIT_REFUSED
                except (StageFailed, OSError, ValueError, RuntimeError) as e:
                    rec.update(status="failed", message=str(e), finished=time.time())
                    _save_state(state_path, ctx.state)
                    log("[%2d] %s: FAILED: %s" % (i, s.name, e))
                    log("see %s; fix the problem and run the same command again to resume" % log_path)
                    return EXIT_FAILED
                rec.update(status="done", finished=time.time())
                _save_state(state_path, ctx.state)
                if s.name == "fetch-recompiler":
                    _write_source(ctx)
            log("all %d stage(s) done" % len(stages))
            return EXIT_OK
    except Refused as e:
        say("refused: %s" % e)
        return EXIT_REFUSED
    finally:
        logf.close()


def _write_source(ctx: Context) -> None:
    v, f = ctx.outputs("verify"), ctx.outputs("fetch-recompiler")
    with open(ctx.path("SOURCE.txt"), "w", encoding="utf-8") as fh:
        fh.write("input_sha256 %s\naccepted_unknown %s\ntoolkit %s %s\nngbtool %s\n"
                 % (v.get("sha256"), v.get("accepted_unknown"), f.get("source"), f.get("commit"), __version__))
