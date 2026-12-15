"""Stage 10 of RECOMP_PIPELINE.md (`ngb build` stage switch-build): compile gen/ for the Switch.

What it runs (ADR 0006 owns the toolchain, ADR 0010 the driver):

1. A build tree is staged under `<out>/build/tree/`: a copy of this repository's `Makefile` and `src/`. The repo's
   Makefile writes its objects and the `.nro` next to itself, so running it in the repository would put game-derived
   binaries inside a git work tree; the copy keeps every output under `--out`.
2. `make APP=ngb-switch NGB_GEN_DIR=<gen> NGB_TOOLKIT_DIR=<toolkit> -j<jobs>` runs in that tree with one of three
   toolchains, picked in this order (or forced with NGB_SWITCH_TOOLCHAIN=native|wrapper|docker), following the
   local-toolchain contract of PR #42:
   - native (takes precedence): DEVKITPRO pointing at an install that has devkitA64's aarch64-none-elf-gcc and
     libnx/switch_rules, plus `make` on PATH;
   - wrapper: NGB_SWITCH_BUILD_WRAPPER=<executable>. It is run as `<wrapper> make <args...>` in the tree, with
     NGB_GEN_DIR, NGB_TOOLKIT_DIR and NGB_SWITCH_TREE set;
   - docker: `docker` on PATH with a running daemon; `docker run --platform linux/amd64` with the image
     NGB_DEVKIT_DOCKER_IMAGE (or the older NGB_DEVKITA64_IMAGE), default the CI tag plus digest DOCKER_IMAGE below,
     and DEVKITPRO=/opt/devkitpro inside. The staged tree, gen/ and the toolkit are bind-mounted at /work, /gen
     (read-only) and /toolkit (read-only). All three live under the build and cache folders (default
     ~/ngb-local), so nothing from the repository is mounted; colima shares only $HOME, so keep --out and the
     cache under $HOME when using it.
   None available: ToolchainMissing, which `ngb build` reports with exit code 7 (EXIT_TOOLCHAIN).
3. Checked first, before any toolchain lookup: the Makefile must declare that it compiles gen/ (it mentions
   NGB_GEN_DIR). Until it does, the stage stops with NotWired (exit 6), because a build without gen/ would only
   produce the hello-world NRO.
4. `<tree>/ngb-switch.nro` is copied to `<out>/build/ngb-switch.nro`, where stage package looks for it.

Nothing is installed here. Tests run it against a fake devkitPro folder, a fake `make` and a fake `docker`.
"""
from __future__ import annotations

import os
import shutil
import subprocess
from dataclasses import dataclass
from typing import Callable, Dict, List, Optional

# Same image and digest as .github/workflows/build.yml (ADR 0006); bump both together.
DOCKER_IMAGE = ("devkitpro/devkita64:20260219"
                "@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282")
APP = "ngb-switch"
NRO = APP + ".nro"
TOOLCHAINS = ("native", "wrapper", "docker")
DOCKER_PLATFORM = "linux/amd64"     # the devkitPro image is amd64-only; arm64 hosts run it emulated
GEN_MARKER = "NGB_GEN_DIR"

Runner = Callable[..., subprocess.CompletedProcess]


class ToolchainMissing(RuntimeError):
    pass


class NotWired(RuntimeError):
    pass


class BuildFailed(RuntimeError):
    pass


@dataclass
class Toolchain:
    kind: str
    detail: str
    argv_prefix: List[str]      # prepended to `make ...` (docker run ..., or the wrapper)
    env: Dict[str, str]
    in_container: bool = False


def _native(env: Dict[str, str], which) -> Optional[str]:
    dkp = env.get("DEVKITPRO")
    if not dkp:
        return None
    gcc = os.path.join(dkp, "devkitA64", "bin", "aarch64-none-elf-gcc")
    rules = os.path.join(dkp, "libnx", "switch_rules")
    if not (os.path.isfile(gcc) and os.path.isfile(rules)):
        return None
    return which("make", path=env.get("PATH"))


def find_toolchain(env: Dict[str, str], which=shutil.which, run: Runner = subprocess.run) -> Toolchain:
    want = (env.get("NGB_SWITCH_TOOLCHAIN") or "").strip().lower()
    if want and want not in TOOLCHAINS:
        raise ToolchainMissing("NGB_SWITCH_TOOLCHAIN=%s: use one of %s" % (want, ", ".join(TOOLCHAINS)))
    order = [want] if want else list(TOOLCHAINS)
    tried = []
    for kind in order:
        if kind == "wrapper":
            w = env.get("NGB_SWITCH_BUILD_WRAPPER")
            if w and os.path.isfile(w) and os.access(w, os.X_OK):
                return Toolchain("wrapper", w, [w], dict(env))
            tried.append("wrapper: NGB_SWITCH_BUILD_WRAPPER %s" % ("is not an executable file: %s" % w if w else "not set"))
        elif kind == "native":
            make = _native(env, which)
            if make:
                e = dict(env)
                dkp = env["DEVKITPRO"]
                e["PATH"] = os.pathsep.join([os.path.join(dkp, "devkitA64", "bin"), os.path.join(dkp, "tools", "bin"),
                                             env.get("PATH", "")])
                return Toolchain("native", "DEVKITPRO=%s" % dkp, [], e)
            tried.append("native: DEVKITPRO %s" % (
                "not set" if not env.get("DEVKITPRO") else
                "has no devkitA64/bin/aarch64-none-elf-gcc or libnx/switch_rules, or `make` is not on PATH"))
        elif kind == "docker":
            docker = which("docker", path=env.get("PATH"))
            image = env.get("NGB_DEVKIT_DOCKER_IMAGE") or env.get("NGB_DEVKITA64_IMAGE") or DOCKER_IMAGE
            if docker:
                try:
                    r = run([docker, "info"], capture_output=True, text=True, timeout=60, env=env)
                    up = r.returncode == 0
                except (OSError, subprocess.SubprocessError):
                    up = False
                if up:
                    return Toolchain("docker", "%s (%s)" % (image, docker), [docker, "run", "--rm", "--platform", DOCKER_PLATFORM], dict(env),
                                     in_container=True)
                tried.append("docker: %s is installed but the daemon is not running (start Docker Desktop or "
                             "colima)" % docker)
            else:
                tried.append("docker: not on PATH")
    raise ToolchainMissing(
        "no Switch toolchain found (%s). Install devkitPro with devkitA64, libnx and switch-tools and export "
        "DEVKITPRO (https://devkitpro.org/wiki/Getting_Started), or install Docker so the pinned image %s can be "
        "used, or set NGB_SWITCH_BUILD_WRAPPER. `tools/ngb doctor` lists what is missing."
        % ("; ".join(tried), DOCKER_IMAGE))


def stage_tree(repo_root: str, tree: str) -> None:
    """Copy the Makefile and src/ into tree, replacing what an earlier run put there (objects are rebuilt)."""
    src = os.path.join(repo_root, "src")
    mk = os.path.join(repo_root, "Makefile")
    if not (os.path.isfile(mk) and os.path.isdir(src)):
        raise BuildFailed("%s has no Makefile and src/ to build from" % repo_root)
    os.makedirs(tree, exist_ok=True)
    shutil.copy2(mk, os.path.join(tree, "Makefile"))
    dst = os.path.join(tree, "src")
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns(".git", "__pycache__"))


def makefile_wired(tree: str) -> bool:
    try:
        with open(os.path.join(tree, "Makefile"), "r", encoding="utf-8") as fh:
            return GEN_MARKER in fh.read()
    except OSError:
        return False


def make_args(gen: str, toolkit: str, jobs: int) -> List[str]:
    return ["make", "APP=%s" % APP, "NGB_GEN_DIR=%s" % gen, "NGB_TOOLKIT_DIR=%s" % toolkit, "-j%d" % max(1, jobs)]


def bind_mount(src: str, dst: str, readonly: bool = False) -> List[str]:
    """`--mount type=bind,...` for docker run. Its value is comma-separated, so a comma in the path is refused."""
    if "," in src or "\n" in src:
        raise BuildFailed("the Docker toolchain cannot mount %r: the path contains a comma or newline; use an --out "
                          "and cache path without one" % src)
    return ["--mount", "type=bind,src=%s,dst=%s%s" % (src, dst, ",readonly" if readonly else "")]


def command(tc: Toolchain, tree: str, gen: str, toolkit: str, jobs: int, env: Dict[str, str]) -> List[str]:
    if tc.kind == "docker":
        image = env.get("NGB_DEVKIT_DOCKER_IMAGE") or env.get("NGB_DEVKITA64_IMAGE") or DOCKER_IMAGE
        # Run as the caller's uid:gid so the container can write the bind-mounted tree whatever the image's default
        # user is (the NXVK toolchain image from docker/Dockerfile runs as uid 1000) and the objects stay owned by the
        # caller. Not on Windows, which has no POSIX uid.
        user = ["--user", "%d:%d" % (os.getuid(), os.getgid())] if hasattr(os, "getuid") else []
        return tc.argv_prefix + user + bind_mount(tree, "/work") + bind_mount(gen, "/gen", True) + \
            bind_mount(toolkit, "/toolkit", True) + ["-w", "/work", "-e", "DEVKITPRO=/opt/devkitpro", image] + \
            make_args("/gen", "/toolkit", jobs)
    return tc.argv_prefix + make_args(gen, toolkit, jobs)


def build(repo_root: str, out_build: str, gen: str, toolkit: str, jobs: int, env: Dict[str, str],
          log_path: str, log: Callable[[str], None] = lambda m: None, which=shutil.which,
          run: Runner = subprocess.run) -> Dict:
    """Stage, check, compile, collect. Returns facts about the build (no game data)."""
    if not os.path.isdir(gen) or not any(f.endswith(".c") for f in os.listdir(gen)):
        raise BuildFailed("%s has no generated C; run stages lift and apply-annotations first" % gen)
    # Checked before the toolchain so the answer does not depend on what is installed on this machine.
    if not makefile_wired(repo_root):
        raise NotWired("the Switch Makefile does not compile the generated code yet (it never mentions %s), so "
                       "this stage would only build the hello-world NRO. The build rules for gen/ are the next step "
                       "(build-ci-engineer and switch-platform-engineer); `tools/ngb doctor` shows whether a "
                       "toolchain is ready." % GEN_MARKER)
    tc = find_toolchain(env, which, run)
    log("toolchain %s: %s" % (tc.kind, tc.detail))
    tree = os.path.join(out_build, "tree")
    if not tc.in_container and any(ch.isspace() for ch in tree + gen + toolkit):
        raise BuildFailed("devkitPro's make rules break on paths with spaces (%s); use an --out and cache path "
                          "without spaces, or the Docker toolchain (NGB_SWITCH_TOOLCHAIN=docker)" % tree)
    stage_tree(repo_root, tree)
    cmd = command(tc, tree, gen, toolkit, jobs, env)
    child_env = dict(tc.env)
    child_env.update(NGB_GEN_DIR=gen, NGB_TOOLKIT_DIR=toolkit, NGB_SWITCH_TREE=tree)
    os.makedirs(os.path.dirname(log_path), exist_ok=True)
    with open(log_path, "a", encoding="utf-8") as fh:
        fh.write("\n$ %s\n" % " ".join(cmd))
        fh.flush()
        r = run(cmd, cwd=tree, env=child_env, stdout=fh, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        raise BuildFailed("the Switch build failed with exit %d; its output is in %s (local only: compiler "
                          "messages quote generated code, do not paste it publicly)" % (r.returncode, log_path))
    nro = os.path.join(tree, NRO)
    if not os.path.isfile(nro):
        raise BuildFailed("the build finished but wrote no %s in %s" % (NRO, tree))
    dest = os.path.join(out_build, NRO)
    shutil.copy2(nro, dest)
    return {"toolchain": tc.kind, "nro": dest, "nro_bytes": os.path.getsize(dest), "jobs": jobs}
