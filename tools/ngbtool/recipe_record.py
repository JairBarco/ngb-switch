"""`ngb recipes record`: record the shader recipe list on your own dump, so a first launch without anybody's console
cache still prewarms its pipelines.

    tools/ngb recipes record --input <your disc> --routes <folder of input routes> --out <file outside the repo>
                             [--route NAME ...] [--merge LIST ...] [--package-dir <console package>]

1. runs the build stages up to the lift (every cached stage is skipped: a built lift is reused, nothing is lifted twice);
2. builds the host harness (tools/host-boot/build.sh) from that lift, cached per lift hash beside the smoke harness
   (or uses --harness);
3. runs the harness once per route (an input script, docs/BUILDING.md "Shader recipes"), each from an empty pipeline
   cache on a throwaway root whose game/ links to your extracted game files, with the console's default preset;
4. merges every run's recipes.bin with the --merge lists (and, with --package-dir, the list the package already ships),
   deduped at 1x with use counts summed (recipes.merge), and writes --out; with --package-dir it also replaces the
   package's cache/shader-recipes.bin and updates MANIFEST.json (file_list entry and the shader_recipes count), so
   `ngb package --verify` still passes.

The routes and the list are yours: game-derived, local only, never committed (no route ships in the repository; the
format and a synthetic example are in docs/BUILDING.md). `ngb install --record-recipes <routes>` does the same before
packaging and ships the recorded list with any --recipes lists (off by default).
"""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence

from . import build, package, paths, recipes, smoke

DEFAULT_PRESET = "balanced"          # the console's default quality preset (record-shader-recipes.sh)
MIN_ROUTE_MS = 60_000
MAX_ROUTE_MS = 900_000               # one harness run is at most 15 min of guest time
ROUTE_TAIL_MS = 20_000               # guest time after a route's last press (the scene it leads to loads and draws)
WALL_LIMIT_S = 900
LOCK_GAP_S = 30                      # wait between two holds of the shared heavy lock (one run per hold)
DEFAULT_MIN_FREE_GB = 20
LIFT_STAGE = "promote-registers"     # last stage the harness needs (build.lift_dir picks the newest lift folder)


class RecordError(Exception):
    """Recording could not be set up (no routes, no lift, no harness, no space): exit 2."""


@dataclass
class RouteRun:
    name: str
    returncode: int
    lists: List[str] = field(default_factory=list)
    guest_ms: int = 0
    end: str = ""


@dataclass
class RecordResult:
    out: str = ""
    runs: List[RouteRun] = field(default_factory=list)
    stats: Dict[str, int] = field(default_factory=dict)
    recipes: int = 0
    package_updated: bool = False


# ---- routes -------------------------------------------------------------------------------------------------------

def _time_ms(tok: str, prev: int) -> Optional[int]:
    """An input-script time: '<ms>' or '+<ms>' (relative to the previous timed line). None when not a number."""
    rel = tok.startswith("+")
    t = tok[1:] if rel else tok
    if not t.isdigit():
        return None
    return prev + int(t) if rel else int(t)


def route_ms(text: str, tail_ms: int = ROUTE_TAIL_MS) -> int:
    """Guest time a route needs: the end of its last press (src/platform/input_script.hpp: '<at_ms> <hold_ms> ...',
    '+<ms>' relative times, 'repeat <every_ms> <hold_ms> <controls> [from_ms]') plus tail_ms, within 60 s..15 min."""
    end, prev = 0, 0
    for line in text.splitlines():
        line = line.split("#", 1)[0].split()
        if not line:
            continue
        if line[0] == "repeat":
            nums = [int(x) for x in line[1:] if x.isdigit()]
            if len(nums) >= 3:   # every hold [from]: the repeat runs to the end, so it only starts the route
                end = max(end, nums[2] + nums[1])
            continue
        at = _time_ms(line[0], prev)
        if at is None:
            continue
        prev = at
        hold = int(line[1]) if len(line) > 1 and line[1].isdigit() else 0
        end = max(end, at + hold)
    return max(MIN_ROUTE_MS, min(MAX_ROUTE_MS, end + tail_ms))


def find_routes(routes_dir: str, names: Optional[Sequence[str]] = None) -> List[str]:
    """Route files: routes_dir/<name>.txt for each --route name (in order), else every *.txt in routes_dir, sorted."""
    if not routes_dir or not os.path.isdir(routes_dir):
        raise RecordError("no routes folder %s (pass --routes: a folder of input scripts, docs/BUILDING.md)" % routes_dir)
    if names:
        out = []
        for n in names:
            base = os.path.basename(n)
            p = os.path.join(routes_dir, base if base.endswith(".txt") else base + ".txt")
            if not os.path.isfile(p):
                raise RecordError("route %s: no file %s" % (n, p))
            out.append(p)
        return out
    out = sorted(os.path.join(routes_dir, f) for f in os.listdir(routes_dir)
                 if f.endswith(".txt") and os.path.isfile(os.path.join(routes_dir, f)))
    if not out:
        raise RecordError("no route (*.txt input script) in %s" % routes_dir)
    return out


# ---- shared heavy lock (optional; shared machines) ------------------------------------------------------------------

class HeavyLock:
    """mkdir lock with an owner file; held for one run, then a LOCK_GAP_S gap before it is taken again."""

    def __init__(self, path: str, owner: str, sleep=time.sleep, say=print, gap_s: int = LOCK_GAP_S):
        self.path, self.owner, self.sleep, self.say, self.gap_s = path, owner, sleep, say, gap_s
        self.released_at = None

    def _reserved_for_other(self) -> bool:
        res = os.path.join(os.path.dirname(self.path), ".lock-reserved")
        if not os.path.exists(res):
            return False
        try:
            with open(res, encoding="utf-8", errors="replace") as fh:
                return self.owner.split()[0] not in fh.read()
        except OSError:
            return True

    def __enter__(self):
        if self.released_at is not None:
            wait = self.gap_s - (time.time() - self.released_at)
            if wait > 0:
                self.sleep(wait)
        told = False
        while True:
            if not self._reserved_for_other():
                try:
                    os.mkdir(self.path)
                    break
                except FileExistsError:
                    pass
            if not told:
                self.say("  waiting for the heavy lock %s" % self.path)
                told = True
            self.sleep(30)
        with open(os.path.join(self.path, "owner"), "w", encoding="utf-8") as fh:
            fh.write("%s pid=%d at=%s\n" % (self.owner, os.getpid(), time.strftime("%Y-%m-%dT%H:%M:%S")))
        return self

    def __exit__(self, *exc):
        try:
            os.unlink(os.path.join(self.path, "owner"))
        except OSError:
            pass
        try:
            os.rmdir(self.path)
        except OSError:
            pass
        self.released_at = time.time()
        return False


class NoLock:
    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


# ---- harness runs -------------------------------------------------------------------------------------------------

def run_route(exe: str, game_files: str, script: str, work: str, preset: str, env: Dict[str, str],
              run=subprocess.run, guest_ms: Optional[int] = None) -> RouteRun:
    """One harness run of `script` on a throwaway root under `work` (game/ links to the game files, read only); the
    renderer writes its recipe list into work/pipelines. Returns the run and the recipes.bin files it wrote."""
    name = os.path.splitext(os.path.basename(script))[0]
    if os.path.isdir(work):
        shutil.rmtree(work)
    root = os.path.join(work, "root")
    for d in ("saves/TDATA", "saves/UDATA", "cache", "logs"):
        os.makedirs(os.path.join(root, *d.split("/")))
    os.symlink(os.path.realpath(game_files), os.path.join(root, "game"))
    frames = os.path.join(work, "frames")
    os.makedirs(frames)
    with open(script, encoding="utf-8", errors="replace") as fh:
        ms = guest_ms or route_ms(fh.read())
    e = dict(env)
    e["NGB_PGRAPH_CACHE_DIR"] = os.path.join(work, "pipelines")
    e["NGB_PGRAPH_PRESET"] = preset
    # --frames 1000000: the renderer runs (it records the recipes) but no frame is written.
    cmd = [exe, "--xbe", os.path.join(root, "game", "default.xbe"), "--root", root, "--time-limit-ms", str(ms),
           "--console-memory", "--deterministic-capture", "--input-script", script, "--frames", "1000000",
           "--frames-dir", frames, "--wall-limit-s", str(WALL_LIMIT_S), "--log", os.path.join(work, "harness.log")]
    with open(os.path.join(work, "report.txt"), "w") as so, open(os.path.join(work, "stderr.txt"), "w") as se:
        r = run(cmd, env=e, stdout=so, stderr=se)
    shutil.rmtree(frames, ignore_errors=True)
    shutil.rmtree(os.path.join(root, "cache"), ignore_errors=True)
    rr = RouteRun(name=name, returncode=r.returncode)
    try:
        with open(os.path.join(work, "report.txt"), encoding="utf-8", errors="replace") as fh:
            rep = smoke.parse_report(fh.read())
        rr.guest_ms, rr.end = rep["guest_ms"], rep["end"]
    except OSError:
        pass
    for dp, _dn, files in os.walk(os.path.join(work, "pipelines")):
        rr.lists += sorted(os.path.join(dp, f) for f in files if f == "recipes.bin")
    return rr


# ---- package update -----------------------------------------------------------------------------------------------

APP_REL = "switch-sd/switch/ngb-switch"


def update_package(package_dir: str, data: bytes, count: int) -> str:
    """Replace the package's cache/shader-recipes.bin and keep MANIFEST.json consistent (its file_list entry and the
    shader_recipes count; sd_files/sd_bytes). Returns the list's path in the package."""
    package_dir = paths.require_outside_repo(package_dir, "--package-dir")
    mpath = os.path.join(package_dir, "MANIFEST.json")
    with open(mpath, encoding="utf-8") as fh:
        m = json.load(fh)
    if m.get("kind") != package.CONSOLE_KIND or not isinstance(m.get("file_list"), list):
        raise RecordError("%s is not a console package manifest" % mpath)
    rel = "%s/cache/%s" % (APP_REL, recipes.SHIPPED_NAME)
    dst = os.path.join(package_dir, *rel.split("/"))
    if not os.path.isdir(os.path.dirname(dst)):
        raise RecordError("%s has no %s/cache folder" % (package_dir, APP_REL))
    old = next((e for e in m["file_list"] if e.get("path") == rel), None)
    tmp = dst + ".tmp"
    with open(tmp, "wb") as fh:
        fh.write(data)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, dst)
    entry = package.file_entries(package_dir, [rel])[0]
    if old is None:
        m["file_list"].append(entry)
        m["file_list"].sort(key=lambda e: e.get("path", ""))
        if isinstance(m.get("sd_files"), int):
            m["sd_files"] += 1
    else:
        if isinstance(m.get("sd_bytes"), int):
            m["sd_bytes"] -= int(old.get("size", 0))
        old.clear()
        old.update(entry)
    if isinstance(m.get("sd_bytes"), int):
        m["sd_bytes"] += entry["size"]
    m["shader_recipes"] = count
    tmpm = mpath + ".tmp"
    with open(tmpm, "w", encoding="utf-8") as fh:
        json.dump(m, fh, indent=2)
    os.replace(tmpm, mpath)
    return dst


# ---- record -------------------------------------------------------------------------------------------------------

def _free_gb(path: str) -> float:
    p = path
    while p and not os.path.exists(p):
        p = os.path.dirname(p)
    return shutil.disk_usage(p or "/").free / 1e9


def lift_and_game(stages: Dict) -> tuple:
    gen = build.lift_dir(stages)
    if not gen or not os.path.isdir(gen):
        raise RecordError("the build state names no lift folder: run `ngb build --input <disc>` (or install) first")
    game = stages.get("extract", {}).get("outputs", {}).get("game_files")
    if not game or not os.path.isfile(os.path.join(game, "default.xbe")):
        raise RecordError("the build state names no extracted game files with default.xbe (extract stage)")
    sw = stages.get("switch-build", {}).get("outputs", {})
    sha = sw.get("gen_sha256") if sw.get("gen") == gen else None   # else hashed (the lift changed after the NRO)
    return gen, game, sha


def record(out_file: str, routes: List[str], stages: Dict, cache: str, env: Dict[str, str], say=print,
           harness: Optional[str] = None, merge_with: Sequence[str] = (), package_dir: Optional[str] = None,
           preset: str = DEFAULT_PRESET, guest_ms: Optional[int] = None, lock=None,
           min_free_gb: float = DEFAULT_MIN_FREE_GB, build_fn=smoke.build_harness, run_fn=run_route,
           keep_runs: bool = False) -> RecordResult:
    """Steps 2-4 of the module doc on an already built lift (`stages` = the build state's stages)."""
    out_file = recipes._checked(out_file, write=True)
    os.makedirs(os.path.dirname(out_file), exist_ok=True)
    for p in merge_with:
        recipes.check(p)
    if package_dir:
        package_dir = paths.require_outside_repo(package_dir, "--package-dir")
    gen, game, sha = lift_and_game(stages)
    if _free_gb(cache) < min_free_gb:
        raise RecordError("%.1f GB free under %s, need at least %g GB (--min-free-gb)" % (_free_gb(cache), cache, min_free_gb))
    if harness:
        if not (os.path.isfile(harness) and os.access(harness, os.X_OK)):
            raise RecordError("--harness %s is not an executable file" % harness)
        exe = harness
    else:
        toolkit = stages.get("fetch-recompiler", {}).get("outputs", {}).get("toolkit")
        try:
            exe = build_fn(gen, toolkit, smoke.harness_dir(cache, sha or smoke.tree_sha256(gen), "console"), env,
                           lambda m: say("  " + m), memory="console")
        except smoke.SmokeError as e:
            raise RecordError("no host harness: %s" % e)
    res = RecordResult(out=out_file)
    lock = lock or NoLock()
    work_root = tempfile.mkdtemp(prefix="recipes-", dir=_mkdirs(os.path.join(cache, "recipes-run")))
    lists: List[str] = []
    try:
        for i, script in enumerate(routes):
            name = os.path.splitext(os.path.basename(script))[0]
            say("  route %d/%d %s" % (i + 1, len(routes), name))
            with lock:
                rr = run_fn(exe, game, script, os.path.join(work_root, "%02d-%s" % (i, name)), preset, env,
                            guest_ms=guest_ms)
            res.runs.append(rr)
            say("    rc=%d guest_ms=%d end=%s recipe lists %d" % (rr.returncode, rr.guest_ms, rr.end or "-", len(rr.lists)))
            lists += rr.lists
        if not lists:
            raise RecordError("no route recorded a recipe list (is the harness built with the renderer? "
                              "tools/host-boot/build.sh needs Vulkan headers and glslangValidator)")
        shipped = None
        if package_dir:
            shipped = os.path.join(package_dir, *APP_REL.split("/"), "cache", recipes.SHIPPED_NAME)
            shipped = shipped if os.path.isfile(shipped) else None
        inputs = list(merge_with) + ([shipped] if shipped else []) + lists
        merged, st = recipes.merge(inputs)
        data = recipes.encode(merged)
        recipes.write_atomic(out_file, data)
        res.stats, res.recipes = st, len(merged)
        if package_dir:
            update_package(package_dir, data, len(merged))
            res.package_updated = True
    finally:
        if not keep_runs:
            shutil.rmtree(work_root, ignore_errors=True)
    return res


def _mkdirs(p: str) -> str:
    os.makedirs(p, exist_ok=True)
    return p


def run_cli(opts: build.Options, a, out=None) -> int:
    out = out or sys.stdout

    def say(msg: str):
        print(msg, file=out, flush=True)

    env = dict(opts.env) if getattr(opts, "env", None) else dict(os.environ)
    try:
        routes = find_routes(os.path.abspath(os.path.expanduser(a.routes)) if a.routes else "", a.route)
        recipes._checked(a.recipes_out, write=True)
    except recipes.RecipeError as e:
        say("refused: %s" % e)
        return build.EXIT_REFUSED
    except RecordError as e:
        say("error: %s" % e)
        return build.EXIT_USAGE
    opts.until = LIFT_STAGE
    code = build.run(opts, out=out)
    if code != build.EXIT_OK or opts.dry_run:
        if opts.dry_run:
            say("then: %d route(s) on the host harness -> %s" % (len(routes), a.recipes_out))
        return code
    cache = opts.cache or paths.default_cache_dir(env)
    lock = None
    if a.heavy_lock:
        lock = HeavyLock(os.path.join(paths.ngb_local(env), ".heavy.lock"), "ngb-recipes-record", say=say)
    try:
        stages = build._load_state(os.path.join(opts.out, build.STATE_FILE))["stages"]
        res = record(a.recipes_out, routes, stages, cache, env, say=say, harness=a.harness, merge_with=a.merge or (),
                     package_dir=a.package_dir, preset=a.preset, guest_ms=a.seconds * 1000 if a.seconds else None,
                     lock=lock, min_free_gb=a.min_free_gb, keep_runs=a.keep_runs)
    except (paths.OutsideRepoError, recipes.RecipeError) as e:
        say("refused: %s" % e)
        return build.EXIT_REFUSED
    except RecordError as e:
        say("error: %s" % e)
        return build.EXIT_USAGE
    except OSError as e:
        say("error: %s" % e)
        return build.EXIT_FAILED
    st = res.stats
    say("recipes   %d unique from %d record(s) in %d list(s) (%d bad skipped) -> %s"
        % (res.recipes, st.get("records", 0), st.get("files", 0), st.get("bad", 0), res.out))
    if res.package_updated:
        say("  package %s: cache/%s replaced, MANIFEST.json updated (re-run the title NSP if you ship one)"
            % (a.package_dir, recipes.SHIPPED_NAME))
    failed = [r.name for r in res.runs if r.returncode != 0]
    if failed:
        say("  note: route(s) %s exited non-zero; their recipes up to that point are kept" % ", ".join(failed))
    return build.EXIT_OK


def add_record_args(s, prefix: str = "") -> None:
    """Harness options shared by `recipes record` and `install --record-recipes`."""
    s.add_argument("--%sroute" % prefix, dest="route", action="append", metavar="NAME",
                   help="route <NAME>.txt in the routes folder (repeatable; default: every *.txt there)")
    s.add_argument("--%sharness" % prefix, dest="harness",
                   help="an ngb-host-boot binary built from this lift (default: built and cached from the lift)")
    s.add_argument("--%spreset" % prefix, dest="preset", default=DEFAULT_PRESET,
                   help="NGB_PGRAPH_PRESET of the runs (default: %(default)s, the console's default)")
    s.add_argument("--%sseconds" % prefix, dest="seconds", type=int, default=0,
                   help="guest seconds per route (default: from the route: last press + 20 s, 60..900)")
    s.add_argument("--%sheavy-lock" % prefix, dest="heavy_lock", action="store_true",
                   help="hold $NGB_LOCAL/.heavy.lock (owner file inside) for each run, 30 s gap between runs")
    s.add_argument("--%smin-free-gb" % prefix, dest="min_free_gb", type=float, default=DEFAULT_MIN_FREE_GB,
                   help="refuse to start with less free disk space (default: %(default)s)")


def register(sub) -> None:
    s = sub.add_parser("recipes", help="shader recipe lists: record one on your own dump over input routes",
                       description="Shader recipe lists (cache/shader-recipes.bin, first-launch prewarm).")
    rs = s.add_subparsers(dest="recipes_cmd")
    r = rs.add_parser("record", help="run the host harness over input routes and write a merged recipe list",
                      description=__doc__.split("\n\n")[0] + " Exit codes: 0 done, 1 failed, 2 usage or cannot "
                                  "record (no routes, no lift, no harness), 5 refused (output inside a repository).")
    r.add_argument("--input", required=True, help="your own disc image (.iso/.xiso) or extracted folder")
    r.add_argument("--out", "-o", dest="recipes_out", required=True, metavar="FILE",
                   help="the merged recipe list (outside any repository)")
    r.add_argument("--routes", required=True, help="folder of input routes (input scripts, docs/BUILDING.md)")
    r.add_argument("--build-out", help="build work folder (default: $NGB_LOCAL/build, the one `ngb install` uses)")
    r.add_argument("--merge", action="append", metavar="LIST", help="also merge this recipe list (repeatable)")
    r.add_argument("--package-dir", help="also merge into this console package's cache/shader-recipes.bin")
    r.add_argument("--keep-runs", action="store_true", help="keep the per-route run folders (logs) in the cache")
    r.add_argument("--dry-run", action="store_true", help="print the build stages and the routes, run nothing")
    r.add_argument("--accept-unknown", action="store_true", help="as for `ngb build`")
    r.add_argument("--annotation-set", help="as for `ngb build`")
    r.add_argument("--cache", help="cache folder (harness build, run folders; default: $NGB_CACHE or $NGB_LOCAL/cache)")
    r.add_argument("--offline", action="store_true")
    add_record_args(r)
    r.set_defaults(func=_cmd_record)
    d = rs.add_parser("diff", help="coverage of two lists at 1x: counts and the recipes only in each")
    d.add_argument("base")
    d.add_argument("other")
    d.set_defaults(func=lambda a: recipes.main(["diff", a.base, a.other]))


def _cmd_record(a) -> int:
    opts = build.Options(input=a.input, out=a.build_out or os.path.join(paths.ngb_local(), "build"),
                         dry_run=a.dry_run, accept_unknown=a.accept_unknown, cache=a.cache,
                         offline=a.offline or os.environ.get("NGB_OFFLINE") == "1", annotation_set=a.annotation_set)
    return run_cli(opts, a)
