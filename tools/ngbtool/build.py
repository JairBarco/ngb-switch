"""`ngb build`: run the user-side stages of RECOMP_PIPELINE.md in order, resumably (ADR 0010).

    tools/ngb build --input <your .iso or extracted folder> --out <work dir outside the repo> [--dry-run]

Each stage records a fingerprint of what it consumed in `<out>/state.json`. A re-run skips every stage whose
fingerprint is unchanged and re-runs from the first one that changed; a changed stage invalidates all later ones
because each fingerprint includes the previous stage's. Logs go to `<out>/logs/`. `--out` (and therefore every
output, log and state file) must be outside this repository and outside any git work tree.

Stages that need real game analysis (discover, lift, apply-annotations, switch-build) are explicit stubs: they stop
with StageNotReady and exit code 6, after every stage before them has completed and been recorded.
"""
from __future__ import annotations

import hashlib
import json
import os
import sys
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional

from . import __version__, annotations, doctor, fetch, inputs, known_hashes, package, paths, xbe, xiso

STATE_FILE = "state.json"
LOCK_FILE = ".ngb-build.lock"
STATE_SCHEMA = 1

EXIT_OK = 0
EXIT_FAILED = 1
EXIT_USAGE = 2
EXIT_REFUSED = 5
EXIT_NOT_READY = 6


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
    annotations_root: str = os.path.join(paths.REPO_ROOT, "annotations")
    game_files_mode: str = "copy"
    nro: Optional[str] = None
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
    name = ctx.outputs("verify").get("annotation_set")
    return os.path.join(ctx.o.annotations_root, name) if name else None


def fp_lint(ctx):
    return {"set": annotations.digest(_annotation_dir(ctx))}


def run_lint(ctx):
    d = _annotation_dir(ctx)
    if not d or not os.path.isdir(d):
        ctx.log("  no annotation set for this input yet (%s); later stages will run on the toolkit's own "
                "discovery only" % (d or "the input matched no known-hashes row"))
        return {"set": None}
    sets, files, problems = annotations.lint([d])
    for p in problems:
        ctx.log("  " + str(p))
    if problems:
        raise StageFailed("%d problem(s) in the annotation set %s" % (len(problems), d))
    ctx.log("  annotation set %s: %d file(s) ok" % (d, files))
    return {"set": d}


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


def _stub(stage_no: str, what: str):
    def run(ctx):
        raise StageNotReady(
            "stage %s (RECOMP_PIPELINE.md stage %s) is not implemented yet: %s Its command line and outputs can "
            "only be wired and tested with real game analysis on the founder's own disc. Every stage before it "
            "completed and is recorded in %s, so a later `ngb build` resumes here."
            % (ctx.current, stage_no, what, ctx.path(STATE_FILE)))
    return run


def fp_chain(ctx):
    return {"sha256": ctx.outputs("verify").get("sha256"), "toolkit": ctx.outputs("fetch-recompiler").get("commit")}


def fp_package(ctx):
    nro = ctx.o.nro or ctx.path("build", package.NRO_NAME)
    return {"nro": _file_id(nro) if os.path.isfile(nro) else None, "mode": ctx.o.game_files_mode,
            "game_files": ctx.outputs("extract").get("game_files")}


def run_package(ctx):
    rep = package.assemble(ctx.out, nro=ctx.o.nro, game_files=ctx.outputs("extract").get("game_files"),
                           game_mode=ctx.o.game_files_mode,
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
    Stage("discover", "6", "toolkit function discovery with our seeds", _stub(
        "6", "it runs the toolkit's disasm, func_id and abi_analysis on your default.xbe with our seeds."),
        fp_chain, stub=True),
    Stage("lift", "7", "toolkit lifter: x86 to C into gen/", _stub(
        "7", "it runs the toolkit's lifter (tools.recomp) to write gen/ from your default.xbe."), fp_chain, stub=True),
    Stage("apply-annotations", "8", "local hook split of gen/", _stub(
        "8", "it splits hooked functions out of gen/ using hooks.json, which needs generated code to test on."),
        fp_chain, stub=True),
    Stage("switch-build", "10", "devkitA64 build to build/ngb-switch.nro", _stub(
        "10", "it compiles gen/ with the runtime and the Switch platform layer, which needs gen/."),
        fp_chain, stub=True),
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
                if opts.from_stage == s.name:
                    forced = True
                rec = ctx.state["stages"].get(s.name, {})
                idx = STAGE_NAMES.index(s.name)
                prev_fp = ctx.state["stages"].get(STAGE_NAMES[idx - 1], {}).get("fingerprint", "") if idx else ""
                try:
                    fp = _sha_text({"own": s.fingerprint(ctx), "prev": prev_fp})
                except (OSError, inputs.InputError, ValueError) as e:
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
