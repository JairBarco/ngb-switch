"""The deko3d backend's specialised-combiner pack for a console package (docs/research/DEKO3D.md 2.3, gap 4).

When the game NRO was built with the deko3d backend (NGB_DEKO3D=1: its build tree has the DKSH headers and the
specialised combiner's template, dksh/pgraph_spec.vk.frag) and the package ships shader recipes, `ngb install` turns the
recipes' combiner configurations into one DKSH each with scripts/gen-combiner-dksh-pack.py and places the result as
cache/combiner-pack-dk.bin, where the game looks for it (src/switch/boot/main.cpp). uam runs on the host when it is
there (UAM or a devkitPro install), else in the toolchain's Docker image, with its inputs staged under $HOME
(Docker cannot mount checkouts or build trees in temp folders such as /private/tmp). Without uam, a toolchain or recipes the pack is
skipped with one line: the deko3d backend then draws every combiner with the uber shader, as before.

The pack is game-derived (it encodes the title's combiner set-ups): it is written only into the package and a
temporary folder outside the repository, never committed or published.
"""
import os
import shutil
import struct
import subprocess
import tempfile
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional

from . import paths, recipes as recipes_mod, switchbuild

PACK_NAME = "combiner-pack-dk.bin"
PACK_MAGIC = b"NGBD"
TEMPLATE = "pgraph_spec.vk.frag"   # written next to the DKSH headers by scripts/gen-pgraph-dksh.sh
SCRIPT = os.path.join("scripts", "gen-combiner-dksh-pack.py")
TIMEOUT_S = 1800
STAGED_MODULES = ("__init__.py", "paths.py", "recipes.py")


@dataclass
class PackResult:
    path: Optional[str] = None      # the pack, in `work_dir` (None: skipped)
    programs: int = 0
    why: List[str] = field(default_factory=list)   # why it was skipped, one reason per entry


def pack_programs(path: str) -> int:
    """The program count of a pack file (0 when it is not one)."""
    with open(path, "rb") as fh:  # NOSONAR a file this tool wrote
        head = fh.read(24)
    if len(head) < 24 or head[:4] != PACK_MAGIC:
        return 0
    return struct.unpack_from("<I", head, 16)[0]


def _host_uam(env: Dict[str, str], which) -> Optional[str]:
    if env.get("UAM") and os.path.isfile(env["UAM"]) and os.access(env["UAM"], os.X_OK):
        return env["UAM"]
    if env.get("DEVKITPRO"):
        cand = os.path.join(env["DEVKITPRO"], "tools", "bin", "uam")
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return which("uam", path=env.get("PATH"))


# Docker Desktop (macOS) shares only some host folders with containers; checkouts and build trees under /private/tmp
# (agent scratch space) or the system temp folder cannot be mounted, so the pack's inputs are staged under $HOME.
UNMOUNTABLE = ("/private/tmp", "/tmp", "/private/var/folders", "/var/folders")  # NOSONAR a denylist of folders, nothing is written there


def docker_mountable(path: str, env: Dict[str, str]) -> Optional[str]:
    """None when `path` can be bind-mounted into the Docker toolchain, else why not: anything under NGB_DOCKER_MOUNT_ROOTS
    (os.pathsep-separated, the user's word for it), else under $HOME but not in the temp folders of UNMOUNTABLE."""
    rp = os.path.realpath(path)
    explicit = [os.path.realpath(r) for r in (env.get("NGB_DOCKER_MOUNT_ROOTS") or "").split(os.pathsep) if r]
    if any(rp == r or rp.startswith(r + os.sep) for r in explicit):
        return None   # the user says this folder is shared with Docker
    for bad in UNMOUNTABLE:
        if rp == bad or rp.startswith(bad + os.sep):
            return "%s is under %s, which Docker cannot mount here" % (rp, bad)
    roots = explicit or [r for r in [env.get("HOME") or ""] if r]
    if not any(rp == os.path.realpath(r) or rp.startswith(os.path.realpath(r) + os.sep) for r in roots):
        return "%s is outside the folders Docker can mount (%s; set NGB_DOCKER_MOUNT_ROOTS)" % (rp, ", ".join(roots) or "no $HOME")
    return None


def _docker_stage(repo_root: str, dksh_dir: str, recipe_list: str, env: Dict[str, str], why: List[str]) -> Optional[str]:
    """A fresh folder under $HOME/.cache/ngb/dkpack (NGB_DKPACK_STAGE overrides) holding everything the container reads:
    the pack script and its imports, the template and the recipe list; the container writes the pack there. None (and a
    reason) when no mountable folder can be made."""
    root = env.get("NGB_DKPACK_STAGE") or os.path.join(env.get("HOME") or os.path.expanduser("~"), ".cache", "ngb", "dkpack")
    try:
        root = paths.require_outside_repo(root, "the combiner pack's Docker stage")
    except paths.OutsideRepoError as e:
        why.append(str(e))
        return None
    problem = docker_mountable(root, env)
    if problem:
        why.append("cannot stage the pack's inputs for Docker: " + problem)
        return None
    try:
        os.makedirs(root, exist_ok=True)
        stage = tempfile.mkdtemp(prefix="stage-", dir=root)
        os.makedirs(os.path.join(stage, "scripts"))
        for n in ("gen-combiner-dksh-pack.py", "glsl_vk_to_dk.py"):
            shutil.copy2(os.path.join(repo_root, "scripts", n), os.path.join(stage, "scripts", n))
        os.makedirs(os.path.join(stage, "tools", "ngbtool"))
        for n in STAGED_MODULES:   # what gen-combiner-dksh-pack.py imports (ngbtool.recipes and its paths)
            shutil.copy2(os.path.join(repo_root, "tools", "ngbtool", n), os.path.join(stage, "tools", "ngbtool", n))
        os.makedirs(os.path.join(stage, "dksh"))
        shutil.copy2(os.path.join(dksh_dir, TEMPLATE), os.path.join(stage, "dksh", TEMPLATE))
        shutil.copy2(recipe_list, os.path.join(stage, "recipes.bin"))
    except OSError as e:
        why.append("staging the pack's inputs failed: %s" % e)
        return None
    return stage


def build(repo_root: str, dksh_dir: Optional[str], recipe_bytes: bytes, work_dir: str, env: Dict[str, str],
          log: Callable[[str], None] = lambda m: None, which=shutil.which, run=subprocess.run) -> PackResult:
    """The pack for the combiner sets in `recipe_bytes` (a recipes.bin), built from the template in `dksh_dir`."""
    res = PackResult()
    if not dksh_dir or not os.path.isfile(os.path.join(dksh_dir, TEMPLATE)):
        res.why.append("the NRO was built without the deko3d backend (no %s)" % TEMPLATE)
        return res
    if not recipe_bytes:
        res.why.append("no shader recipes to take combiner configurations from")
        return res
    script = os.path.join(repo_root, SCRIPT)
    if not os.path.isfile(script):
        res.why.append("%s is missing from this checkout" % SCRIPT)
        return res
    work_dir = paths.require_outside_repo(work_dir, "the combiner pack's work folder")
    os.makedirs(work_dir, exist_ok=True)
    lst = os.path.join(work_dir, "recipes.bin")
    out = os.path.join(work_dir, PACK_NAME)
    recipes_mod.write_atomic(lst, recipe_bytes)
    if os.path.exists(out):
        os.remove(out)
    uam = _host_uam(env, which)
    try:
        if uam:
            child = dict(env)
            child["UAM"] = uam
            py = which("python3", path=env.get("PATH")) or "python3"
            cmd = [py, "-I", script, dksh_dir, lst, "-o", out]
            where = "host uam %s" % uam
            r = run(cmd, capture_output=True, text=True, timeout=TIMEOUT_S, env=child)
        else:
            try:
                tc = switchbuild.find_toolchain(env, which, run)
            except switchbuild.ToolchainMissing:
                tc = None
            if not tc or tc.kind != "docker":
                res.why.append("uam not found (no UAM, devkitPro tools or Docker toolchain)")
                return res
            image = switchbuild._build_image(tc, None, env)
            stage = _docker_stage(repo_root, dksh_dir, lst, env, res.why)
            if not stage:
                return res
            cmd = tc.argv_prefix + switchbuild._user_args() + switchbuild.bind_mount(stage, "/work") + \
                ["-w", "/work", image, "python3", "-I", "/work/" + SCRIPT.replace(os.sep, "/"), "/work/dksh", "/work/recipes.bin",
                 "-o", "/work/" + PACK_NAME]
            where = "uam in %s" % image
            try:
                r = run(cmd, capture_output=True, text=True, timeout=TIMEOUT_S, env=tc.env)
                staged_pack = os.path.join(stage, PACK_NAME)
                if getattr(r, "returncode", 1) == 0 and os.path.isfile(staged_pack):
                    shutil.copyfile(staged_pack, out)
            finally:
                shutil.rmtree(stage, ignore_errors=True)   # game-derived inputs and output: never left in the stage
    except (OSError, subprocess.SubprocessError, switchbuild.BuildFailed) as e:
        res.why.append("%s: %s" % (type(e).__name__, e))
        return res
    finally:
        if os.path.exists(lst):
            os.remove(lst)   # game-derived: only the pack stays, and only until it is copied into the package
    if getattr(r, "returncode", 1) != 0 or not os.path.isfile(out):
        tail = ((getattr(r, "stderr", "") or "") + (getattr(r, "stdout", "") or "")).strip()[-400:]
        res.why.append("gen-combiner-dksh-pack exit %s: %s" % (getattr(r, "returncode", "?"), tail or "no pack written"))
        return res
    res.programs = pack_programs(out)
    if res.programs <= 0:
        res.why.append("the pack holds no programs (no recipe with combiner constants)")
        os.remove(out)
        return res
    res.path = out
    log("deko3d combiner pack: %d programs (%s)" % (res.programs, where))
    return res


def build_for_package(repo_root: str, dksh_dir: Optional[str], recipe_paths: List[str], env: Dict[str, str],
                      log: Callable[[str], None] = lambda m: None, which=shutil.which, run=subprocess.run,
                      work_root: Optional[str] = None) -> PackResult:
    """build() from the package's recipe lists (merged as the package merges them), in a fresh temporary folder under
    the user's cache (outside the repository). Never raises for a missing tool: the result says why it was skipped."""
    res = PackResult()
    try:
        data = b""
        if recipe_paths:
            merged, _ = recipes_mod.merge(recipe_paths)
            data = recipes_mod.encode(merged) if merged else b""
        root = paths.require_outside_repo(work_root or paths.default_cache_dir(env), "the cache")
        os.makedirs(root, exist_ok=True)
        work = tempfile.mkdtemp(prefix="dkpack-", dir=root)
        return build(repo_root, dksh_dir, data, work, env, log, which, run)
    except (OSError, recipes_mod.RecipeError, paths.OutsideRepoError) as e:
        res.why.append("%s: %s" % (type(e).__name__, e))
        return res
