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
5. Vulkan (`ngb build --vulkan` / `--no-vulkan`, or NGB_VULKAN=1/0; default: auto). With Vulkan the make gets
   NGB_VULKAN=1 (VkBackend presenter on NXVK, ADR 0024) and, when the pinned glslang is available,
   NGB_SPV_DIR=spv with the renderer's SPIR-V headers generated into the staged tree by scripts/gen-pgraph-spv.sh
   (the Vulkan renderer, ADR 0025; without them the game NRO renders on the CPU reference renderer). The glslang is
   PINNED_GLSLANG (R-07), so the SPIR-V does not depend on a host package: the shaders compile inside the NXVK image,
   which carries that version (docker/Dockerfile). An older image without it, or a native/wrapper toolchain, falls back
   to the host's glslangValidator (or GLSLANG=<path>) only when `--version` reports PINNED_GLSLANG exactly; any other
   version is refused with a message and the CPU renderer is used (NGB_ALLOW_UNPINNED_GLSLANG=1 accepts it, and the
   version is then recorded as is). It needs NXVK:
   - docker: the NXVK image NGB_NXVK_DOCKER_IMAGE (default NXVK_IMAGE below, built from docker/Dockerfile) replaces
     the plain image, unless NGB_DEVKIT_DOCKER_IMAGE names an image explicitly (then that one is used as is);
   - native: $DEVKITPRO/portlibs/switch/lib/pkgconfig/nxvk.pc;
   - wrapper: cannot be checked; only an explicit --vulkan turns it on.
   Auto turns Vulkan on when NXVK is found and says why when it is not; an explicit --vulkan without NXVK stops with
   ToolchainMissing (exit 7) and the command that builds the image.

Nothing is installed here. Tests run it against a fake devkitPro folder, a fake `make` and a fake `docker`.
"""
from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
from dataclasses import dataclass
from typing import Callable, Dict, List, Optional

from . import icon as icon_mod
from . import splash as splash_mod
from . import version as version_mod

# Same digest as the GHCR mirror used by .github/workflows/build.yml (ADR 0006, 0013); bump both together.
DOCKER_IMAGE = ("devkitpro/devkita64:20260219"
                "@sha256:1fc388c3a0d34bd2045a6dadcb1020e069d5f876a187fd705de14b4440c00282")
APP = "ngb-switch"
NRO = APP + ".nro"
TOOLCHAINS = ("native", "wrapper", "docker")
DOCKER_PLATFORM = "linux/amd64"     # the devkitPro image is amd64-only; arm64 hosts run it emulated
GEN_MARKER = "NGB_GEN_DIR"
# The NXVK toolchain image (docker/Dockerfile, docker/README.md); built locally, never pulled or pushed.
NXVK_IMAGE = "ngb-switch-toolchain:nxvk-c3abea1e"
NXVK_BUILD_HINT = "docker buildx build --platform linux/amd64 --load -t %s docker/" % NXVK_IMAGE
# glslang that compiles the renderer's shaders (R-07). Keep in step with GLSLANG_TAG in docker/Dockerfile and docs/ATTRIBUTION.md.
PINNED_GLSLANG = "16.7.0"
SPV_DIR = "spv"     # in the staged tree, so the same relative path works natively and in the container
SPV_SCRIPT = "gen-pgraph-spv.sh"
# The experimental deko3d backend (docs/research/DEKO3D.md): opt-in at build time (NGB_DEKO3D=1 in the environment of
# `ngb build` / `ngb install`) and again at run time (NGB_GFX_BACKEND=deko3d in ngb-env.txt). Off: the NRO is built
# exactly as before.
DKSH_DIR = "dksh"
DKSH_SCRIPTS = ("gen-pgraph-dksh.sh", "glsl_vk_to_dk.py")
DKSH_HEADERS = ("dk_present_dksh.h", "pgraph_frag_dksh.h", "pgraph_fsr_dksh.h", "pgraph_bump_frag_dksh.h", "pgraph_vert_dksh.h", "pgraph_ff_vert_dksh.h", "pgraph_vp_vert_dksh.h", "pgraph_spec_key.h")
RENDERER_MARKER = {"vulkan": b"NGB-RENDERER:vulkan", "cpu": b"NGB-RENDERER:cpu"}
SPV_HEADERS = ("pgraph_frag_spv.h", "pgraph_vert_spv.h", "pgraph_ff_vert_spv.h", "pgraph_vp_vert_spv.h", "pgraph_spec_frag_spv.h", "pgraph_bump_frag_spv.h", "overlay_vert_spv.h", "overlay_frag_spv.h",
               "fsr_vert_spv.h", "fsr_easu_frag_spv.h", "fsr_rcas_frag_spv.h")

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


def stage_tree(repo_root: str, tree: str, icon: Optional[str] = None, splash: Optional[str] = None) -> Optional[Dict]:
    """Copy the Makefile, VERSION, the NRO icon and src/ into tree, replacing what an earlier run put there (objects
    are rebuilt). `icon` is a local override (validated/converted to a 256x256 JPEG); default assets/icon/ngb-icon.jpg."""
    src = os.path.join(repo_root, "src")
    mk = os.path.join(repo_root, "Makefile")
    if not (os.path.isfile(mk) and os.path.isdir(src)):
        raise BuildFailed("%s has no Makefile and src/ to build from" % repo_root)
    os.makedirs(tree, exist_ok=True)
    shutil.copy2(mk, os.path.join(tree, "Makefile"))
    ver = os.path.join(repo_root, "VERSION")
    if os.path.isfile(ver):
        shutil.copy2(ver, os.path.join(tree, "VERSION"))
    # The staged tree is not a git checkout: the Makefile reads the short hash from this file (-DNGB_GIT_HASH).
    with open(os.path.join(tree, "NGB_GIT_HASH"), "w", encoding="utf-8") as fh:
        fh.write(version_mod.git_short_hash(repo_root) + "\n")
    icon_dst = os.path.join(tree, "assets", "icon", "ngb-icon.jpg")
    default_icon = os.path.join(repo_root, "assets", "icon", "ngb-icon.jpg")
    if icon:
        icon_mod.prepare(icon, icon_dst)
    elif os.path.isfile(default_icon):
        os.makedirs(os.path.dirname(icon_dst), exist_ok=True)
        shutil.copy2(default_icon, icon_dst)
    # The shader script rides in the staged tree: the container then needs only the tree mount. A bind mount of the
    # repo's scripts/ failed when the repo sits where the Docker VM does not share it (colima shares only $HOME, so a
    # repo on /Volumes/... made every shader build fail and the package silently fell back to the CPU renderer).
    gsrc = os.path.join(repo_root, "scripts", SPV_SCRIPT)
    if os.path.isfile(gsrc):
        os.makedirs(os.path.join(tree, "scripts"), exist_ok=True)
        shutil.copy2(gsrc, os.path.join(tree, "scripts", SPV_SCRIPT))
    for name in DKSH_SCRIPTS:
        dsrc = os.path.join(repo_root, "scripts", name)
        if os.path.isfile(dsrc):
            os.makedirs(os.path.join(tree, "scripts"), exist_ok=True)
            shutil.copy2(dsrc, os.path.join(tree, "scripts", name))
    dst = os.path.join(tree, "src")
    shutil.rmtree(dst, ignore_errors=True)
    shutil.copytree(src, dst, ignore=shutil.ignore_patterns(".git", "__pycache__", splash_mod.INC_NAME))
    stage_test_headers(repo_root, tree)
    # The optional boot splash background (generated into the staged copy only; none = the original art).
    return splash_mod.prepare(splash, tree) if splash else None


SOURCE_EXT = (".c", ".cc", ".cpp", ".h", ".hpp", ".inc")
INCLUDE_RE = re.compile(r'^\s*#\s*include\s+"((?:\.\./)+[^"]+)"', re.M)
STAGED_TOP = ("src", "tests")   # what the staged tree may reach with a relative include


def stage_test_headers(repo_root: str, tree: str) -> List[str]:
    """Stage the repo's tests/ files that staged sources reach with a relative include (#include "../../../tests/...",
    e.g. the synthetic Kelvin scenes the in-game probe checks draw; RC13 #514), following their own relative includes.
    BuildFailed when a staged source includes, by a relative path, a file that exists in the repo outside src/ and
    tests/ (it would compile in a checkout and break in the staged tree). Returns the staged tests/ paths."""
    root = os.path.realpath(repo_root)
    staged: List[str] = []
    todo = []
    for d, _, files in os.walk(os.path.join(tree, "src")):
        todo += [os.path.join(d, f) for f in files if f.endswith(SOURCE_EXT)]
    seen = set()
    while todo:
        path = todo.pop()
        rel_in_tree = os.path.relpath(path, tree)
        try:
            with open(path, encoding="utf-8", errors="replace") as fh:  # NOSONAR a file in the staged tree
                text = fh.read()
        except OSError:
            continue
        for inc in INCLUDE_RE.findall(text):
            target = os.path.realpath(os.path.join(root, os.path.dirname(rel_in_tree), inc))
            if not os.path.isfile(target):
                continue   # resolved through -I at build time (generated headers): not a repo path
            rel = os.path.relpath(target, root)
            top = rel.split(os.sep, 1)[0]
            if rel.startswith("..") or top not in STAGED_TOP:
                raise BuildFailed("%s includes %s, which is outside the staged tree (%s)" % (rel_in_tree, inc, "/".join(STAGED_TOP)))
            if top == "tests" and rel not in seen:
                seen.add(rel)
                out = os.path.join(tree, rel)
                os.makedirs(os.path.dirname(out), exist_ok=True)
                shutil.copy2(target, out)
                staged.append(rel.replace(os.sep, "/"))
                todo.append(out)
    return sorted(staged)


def makefile_wired(tree: str) -> bool:
    try:
        with open(os.path.join(tree, "Makefile"), "r", encoding="utf-8") as fh:
            return GEN_MARKER in fh.read()
    except OSError:
        return False


def make_args(gen: str, toolkit: str, jobs: int, vulkan: bool = False, spv: Optional[str] = None,
              pgo: Optional[str] = None, order: Optional[str] = None, dksh: Optional[str] = None) -> List[str]:
    a = ["make", "APP=%s" % APP, "NGB_GEN_DIR=%s" % gen, "NGB_TOOLKIT_DIR=%s" % toolkit]
    if dksh:
        a.append("NGB_DKSH_DIR=%s" % dksh)
    if vulkan:
        a.append("NGB_VULKAN=1")
        if spv:
            a.append("NGB_SPV_DIR=%s" % spv)
    # ADR 0042: the lifted C compiled with a matching training profile (pgo.resolve), and its hot-function order.
    if pgo:
        a.append("NGB_PGO_USE=%s" % pgo)
    if order:
        a.append("NGB_FUNC_ORDER=%s" % order)
    return a + ["-j%d" % max(1, jobs)]


def want_vulkan(option: Optional[bool], env: Dict[str, str]) -> Optional[bool]:
    """The caller's choice: the --vulkan/--no-vulkan option, else NGB_VULKAN=1/0, else None (auto)."""
    if option is not None:
        return option
    v = (env.get("NGB_VULKAN") or "").strip().lower()
    if v in ("1", "yes", "on", "true"):
        return True
    if v in ("0", "no", "off", "false"):
        return False
    return None


@dataclass
class VulkanPlan:
    on: bool
    image: Optional[str]   # docker: the image to run (None = the default resolution)
    note: str              # one line for the log: what was chosen and why


def plan_vulkan(tc: Toolchain, env: Dict[str, str], want: Optional[bool], run: Runner = subprocess.run) -> VulkanPlan:
    explicit_image = env.get("NGB_DEVKIT_DOCKER_IMAGE") or env.get("NGB_DEVKITA64_IMAGE")
    if want is False:
        return VulkanPlan(False, None, "Vulkan off (--no-vulkan or NGB_VULKAN=0): framebuffer presenter, CPU renderer")
    if tc.kind == "docker":
        nxvk = env.get("NGB_NXVK_DOCKER_IMAGE") or NXVK_IMAGE
        if explicit_image and explicit_image != nxvk:
            if want:
                return VulkanPlan(True, explicit_image, "Vulkan on (--vulkan) with NGB_DEVKIT_DOCKER_IMAGE=%s; it must "
                                  "be the NXVK image or the link fails" % explicit_image)
            return VulkanPlan(False, None, "Vulkan off: NGB_DEVKIT_DOCKER_IMAGE=%s is set and is not the NXVK image "
                              "%s (pass --vulkan to use it with Vulkan anyway)" % (explicit_image, nxvk))
        docker = tc.argv_prefix[0]
        try:
            present = run([docker, "image", "inspect", nxvk], capture_output=True, text=True, timeout=60,
                          env=env).returncode == 0
        except (OSError, subprocess.SubprocessError):
            present = False
        if present:
            return VulkanPlan(True, nxvk, "Vulkan on: NXVK image %s found%s" % (nxvk, " (--vulkan)" if want else ""))
        if want:
            raise ToolchainMissing("--vulkan needs the NXVK toolchain image %s, which Docker does not have. Build it "
                                   "once from the repository root: %s (docker/README.md), or set "
                                   "NGB_NXVK_DOCKER_IMAGE to the tag you built" % (nxvk, NXVK_BUILD_HINT))
        return VulkanPlan(False, None, "Vulkan off: the NXVK image %s is not present, so the game NRO uses the "
                          "framebuffer presenter and the CPU renderer. For Vulkan build it once: %s"
                          % (nxvk, NXVK_BUILD_HINT))
    if tc.kind == "native":
        pc = os.path.join(env.get("DEVKITPRO", ""), "portlibs", "switch", "lib", "pkgconfig", "nxvk.pc")
        if os.path.isfile(pc):
            return VulkanPlan(True, None, "Vulkan on: NXVK found at %s" % pc)
        if want:
            raise ToolchainMissing("--vulkan needs NXVK in the devkitPro install (%s is missing); use the NXVK image "
                                   "instead (NGB_SWITCH_TOOLCHAIN=docker, %s)" % (pc, NXVK_BUILD_HINT))
        return VulkanPlan(False, None, "Vulkan off: no NXVK in %s (framebuffer presenter, CPU renderer)" % pc)
    if want:
        return VulkanPlan(True, None, "Vulkan on (--vulkan) through the wrapper; it must provide NXVK")
    return VulkanPlan(False, None, "Vulkan off: a wrapper toolchain cannot be checked for NXVK (pass --vulkan)")


def glslang_is_pinned(version_line: Optional[str]) -> bool:
    """True when a `glslangValidator --version` first line names exactly PINNED_GLSLANG ("Glslang Version: 11:16.7.0")."""
    return bool(version_line) and re.search(r"(?<![\d.])%s(?![\d.])" % re.escape(PINNED_GLSLANG), version_line) is not None


def _version_line(argv: List[str], env: Dict[str, str], run: Runner) -> Optional[str]:
    try:
        r = run(argv + ["--version"], capture_output=True, text=True, timeout=120, env=env)
    except (OSError, subprocess.SubprocessError):
        return None
    if r.returncode != 0:
        return None
    lines = (r.stdout or "").strip().splitlines()
    return lines[0].strip() if lines else ""


def glslang_version(env: Dict[str, str], run: Runner = subprocess.run) -> Optional[str]:
    """First line of the HOST's `glslangValidator --version` (GLSLANG=<path> overrides), or None when it does not run."""
    return _version_line([env.get("GLSLANG") or "glslangValidator"], env, run)


def _build_image(tc: Toolchain, plan: Optional[VulkanPlan], env: Dict[str, str]) -> Optional[str]:
    """The image the game make runs in (same choice as command()), or None when the toolchain is not Docker."""
    if tc.kind != "docker":
        return None
    on = bool(plan and plan.on)
    return (plan.image if on and plan.image else None) or env.get("NGB_DEVKIT_DOCKER_IMAGE") or \
        env.get("NGB_DEVKITA64_IMAGE") or DOCKER_IMAGE


def _image_id(tc: Toolchain, image: Optional[str], env: Dict[str, str], run: Runner = subprocess.run) -> Optional[str]:
    """The local Docker image id (sha256:...) of the build image, for the package manifest; None when unknown."""
    if tc.kind != "docker" or not image:
        return None
    try:
        r = run([tc.argv_prefix[0], "image", "inspect", "--format", "{{.Id}}", image], capture_output=True, text=True,
                timeout=60, env=env)
        out = (getattr(r, "stdout", "") or "").strip()
        return out if getattr(r, "returncode", 1) == 0 and out.startswith("sha256:") else None
    except (OSError, subprocess.SubprocessError, TypeError, IndexError):
        return None


def _user_args() -> List[str]:
    return ["--user", "%d:%d" % (os.getuid(), os.getgid())] if hasattr(os, "getuid") else []


@dataclass
class GlslangChoice:
    where: Optional[str]        # "image", "host" or None (no usable glslang)
    version: Optional[str]      # the --version line of the one chosen (or found but refused)
    note: str = ""              # why none, when where is None


def choose_glslang(tc: Toolchain, plan: Optional[VulkanPlan], env: Dict[str, str],
                   run: Runner = subprocess.run) -> GlslangChoice:
    """Which glslang compiles the shaders: the pinned one in the NXVK image first, else the host's if it is exactly the
    pinned version (NGB_ALLOW_UNPINNED_GLSLANG=1 lifts that), else none (CPU renderer)."""
    image = _build_image(tc, plan, env)
    if image:
        v = _version_line(tc.argv_prefix + _user_args() + [image, "glslangValidator"], env, run)
        if glslang_is_pinned(v):
            return GlslangChoice("image", v)
        image_note = ("image %s has no glslangValidator %s (rebuild it: %s)" % (image, PINNED_GLSLANG, NXVK_BUILD_HINT)
                      if v is None else "image %s has glslang %r, not the pinned %s" % (image, v, PINNED_GLSLANG))
    else:
        image_note = ""
    v = glslang_version(env, run)
    if v is None:
        return GlslangChoice(None, None, (image_note + "; " if image_note else "") +
                             "glslangValidator not found on the host (GLSLANG=<path> names one)")
    if glslang_is_pinned(v) or env.get("NGB_ALLOW_UNPINNED_GLSLANG") == "1":
        return GlslangChoice("host", v)
    return GlslangChoice(None, v, (image_note + "; " if image_note else "") +
                         "the host glslang reports %r but SPIR-V is only generated with the pinned %s (install that "
                         "version, use the NXVK image, or set NGB_ALLOW_UNPINNED_GLSLANG=1 to accept this one)"
                         % (v, PINNED_GLSLANG))


def vulkan_fingerprint(option: Optional[bool], env: Dict[str, str], which=shutil.which,
                       run: Runner = subprocess.run) -> Dict:
    """What decides the Vulkan outcome of stage switch-build, for its fingerprint: the choice, and unless it is off,
    whether auto finds NXVK and which glslang compiles the shaders. Without this a build made in auto mode before the
    NXVK image or glslang existed would be reused after they appear."""
    want = want_vulkan(option, env)
    fp = {"want": want}
    if want is False:
        return fp
    tc = plan = None
    try:
        tc = find_toolchain(env, which, run)
        plan = plan_vulkan(tc, env, want, run)
    except ToolchainMissing:
        pass
    if want is None:
        fp["auto"] = plan.on if plan else None
    if tc is not None:
        c = choose_glslang(tc, plan, env, run)
    else:
        v = glslang_version(env, run)
        c = GlslangChoice("host" if glslang_is_pinned(v) or (v and env.get("NGB_ALLOW_UNPINNED_GLSLANG") == "1")
                          else None, v)
    fp["glslang"] = c.version if c.where else None
    fp["glslang_where"] = c.where
    return fp


def generate_spv(repo_root: str, tree: str, env: Dict[str, str], run: Runner = subprocess.run,
                 choice: Optional[GlslangChoice] = None, tc: Optional[Toolchain] = None,
                 plan: Optional[VulkanPlan] = None, why: Optional[List[str]] = None) -> Optional[str]:
    """Writes the renderer's SPIR-V headers into <tree>/spv with scripts/gen-pgraph-spv.sh (the staged copy): inside the
    NXVK image when `choice.where` is "image", else on the host. Returns the tree-relative directory, or None when there
    is no usable glslang or it fails; the reason (glslang's own output) is appended to `why`."""
    why = why if why is not None else []
    script = os.path.join(tree, "scripts", SPV_SCRIPT)
    if not os.path.isfile(script):
        script = os.path.join(repo_root, "scripts", SPV_SCRIPT)
    if not os.path.isfile(script):
        why.append("scripts/%s is missing" % SPV_SCRIPT)
        return None
    if choice is not None and choice.where is None:
        why.append(choice.note or "no usable glslang")
        return None
    out = os.path.join(tree, SPV_DIR)
    shutil.rmtree(out, ignore_errors=True)
    try:
        if choice is not None and choice.where == "image" and tc is not None:
            image = _build_image(tc, plan, env)
            cmd = tc.argv_prefix + _user_args() + bind_mount(tree, "/work") + \
                ["-w", "/work", image, "sh", "/work/scripts/" + SPV_SCRIPT, "/work/" + SPV_DIR, "/work"]
        else:
            sh = shutil.which("sh", path=env.get("PATH")) or "/bin/sh"
            cmd = [sh, script, out, tree]
        r = run(cmd, capture_output=True, text=True, timeout=300, env=env)
    except (OSError, subprocess.SubprocessError) as e:
        why.append("%s: %s" % (type(e).__name__, e))
        return None
    if r.returncode != 0 or not all(os.path.isfile(os.path.join(out, h)) for h in SPV_HEADERS):
        tail = ((getattr(r, "stderr", "") or "") + (getattr(r, "stdout", "") or "")).strip()[-1500:]
        why.append("shader build exit %s: %s" % (r.returncode, tail or "no headers written"))
        return None
    return SPV_DIR


def generate_dksh(tree: str, env: Dict[str, str], run: Runner, tc: Toolchain, plan: Optional[VulkanPlan],
                  why: List[str]) -> Optional[str]:
    """The deko3d backend's shader headers (scripts/gen-pgraph-dksh.sh, staged) into <tree>/dksh, with uam: in the
    toolchain image for the Docker toolchain, else on the host. None when it cannot be done; the build then goes on
    without the backend (it is optional and experimental), with the reason in `why`."""
    script = os.path.join(tree, "scripts", DKSH_SCRIPTS[0])
    if not all(os.path.isfile(os.path.join(tree, "scripts", n)) for n in DKSH_SCRIPTS):
        why.append("scripts/%s is missing" % DKSH_SCRIPTS[0])
        return None
    out = os.path.join(tree, DKSH_DIR)
    shutil.rmtree(out, ignore_errors=True)
    try:
        if tc.kind == "docker":
            cmd = tc.argv_prefix + _user_args() + bind_mount(tree, "/work") + \
                ["-w", "/work", _build_image(tc, plan, env), "sh", "/work/scripts/" + DKSH_SCRIPTS[0], "/work/" + DKSH_DIR, "/work"]
        else:
            cmd = [shutil.which("sh", path=env.get("PATH")) or "/bin/sh", script, out, tree]
        r = run(cmd, capture_output=True, text=True, timeout=300, env=env)
    except (OSError, subprocess.SubprocessError) as e:
        why.append("%s: %s" % (type(e).__name__, e))
        return None
    if r.returncode != 0 or not all(os.path.isfile(os.path.join(out, h)) for h in DKSH_HEADERS):
        tail = ((getattr(r, "stderr", "") or "") + (getattr(r, "stdout", "") or "")).strip()[-800:]
        why.append("exit %s: %s" % (r.returncode, tail or "no headers written"))
        return None
    return DKSH_DIR


def spv_sha256(tree: str) -> Optional[str]:
    """SHA-256 over the generated SPIR-V headers (names and bytes, sorted): identifies the shaders the NRO embeds."""
    h = hashlib.sha256()
    for name in sorted(SPV_HEADERS):
        try:
            with open(os.path.join(tree, SPV_DIR, name), "rb") as fh:
                h.update(name.encode() + b"\0" + fh.read())
        except OSError:
            return None
    return h.hexdigest()


CPU_RENDERER_TEXT = b"built without the Vulkan renderer"      # game_frames.cpp's message, compiled in only without it


def nro_renderer(path: str) -> Optional[str]:
    """The renderer the NRO was compiled for: "cpu" when it carries the cpu marker or the "built without the Vulkan
    renderer" text (either one wins), "vulkan" for the vulkan marker alone, None for an NRO without a marker."""
    found = set()
    needles = {"vulkan": RENDERER_MARKER["vulkan"], "cpu": RENDERER_MARKER["cpu"]}
    cpu_text = CPU_RENDERER_TEXT
    keep = max(len(m) for m in list(needles.values()) + [cpu_text]) - 1
    tail = b""
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            window = tail + chunk
            for k, m in needles.items():
                if m in window:
                    found.add(k)
            if cpu_text in window:
                found.add("cpu")
            tail = chunk[-keep:]
    return "cpu" if "cpu" in found else ("vulkan" if "vulkan" in found else None)


def bind_mount(src: str, dst: str, readonly: bool = False) -> List[str]:
    """`--mount type=bind,...` for docker run. Its value is comma-separated, so a comma in the path is refused."""
    if "," in src or "\n" in src:
        raise BuildFailed("the Docker toolchain cannot mount %r: the path contains a comma or newline; use an --out "
                          "and cache path without one" % src)
    return ["--mount", "type=bind,src=%s,dst=%s%s" % (src, dst, ",readonly" if readonly else "")]


def command(tc: Toolchain, tree: str, gen: str, toolkit: str, jobs: int, env: Dict[str, str],
            vulkan: Optional[VulkanPlan] = None, spv: Optional[str] = None, pgo: Optional[str] = None,
            order: Optional[str] = None, dksh: Optional[str] = None) -> List[str]:
    on = bool(vulkan and vulkan.on)
    if tc.kind == "docker":
        image = _build_image(tc, vulkan, env)
        # Run as the caller's uid:gid so the container can write the bind-mounted tree whatever the image's default
        # user is (the NXVK toolchain image from docker/Dockerfile runs as uid 1000) and the objects stay owned by the
        # caller. Not on Windows, which has no POSIX uid.
        user = _user_args()
        # The profile folder is mounted read-only at /pgo (an order file it holds is reached there too).
        pmount = bind_mount(pgo, "/pgo", True) if pgo else []
        corder = "/pgo/" + os.path.basename(order) if pgo and order and os.path.dirname(order) == pgo else order
        return tc.argv_prefix + user + bind_mount(tree, "/work") + bind_mount(gen, "/gen", True) + \
            bind_mount(toolkit, "/toolkit", True) + pmount + ["-w", "/work", "-e", "DEVKITPRO=/opt/devkitpro", image] + \
            make_args("/gen", "/toolkit", jobs, on, spv, "/pgo" if pgo else None, corder, dksh)
    return tc.argv_prefix + make_args(gen, toolkit, jobs, on, spv, pgo, order, dksh)


def build(repo_root: str, out_build: str, gen: str, toolkit: str, jobs: int, env: Dict[str, str],
          log_path: str, log: Callable[[str], None] = lambda m: None, which=shutil.which,
          run: Runner = subprocess.run, vulkan: Optional[bool] = None, icon: Optional[str] = None,
          splash: Optional[str] = None, pgo: Optional[str] = None, order: Optional[str] = None) -> Dict:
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
    try:
        splash_rec = stage_tree(repo_root, tree, icon, splash)
    except icon_mod.IconError as e:
        raise BuildFailed("icon: %s" % e)
    except splash_mod.SplashError as e:
        raise BuildFailed("splash: %s" % e)
    plan = plan_vulkan(tc, env, want_vulkan(vulkan, env), run)
    log(plan.note)
    spv = glslang = None
    if plan.on:
        choice = choose_glslang(tc, plan, env, run)
        why: List[str] = []
        spv = generate_spv(repo_root, tree, env, run, choice, tc, plan, why)
        glslang = choice.version if spv else None
        if spv:
            log("Vulkan renderer: SPIR-V headers generated in the %s (NGB_SPV_DIR=%s, %s)" % (choice.where, spv, glslang))
        else:
            reason = "; ".join(w for w in why or [choice.note] if w) or "glslang failed on the shaders"
            if env.get("NGB_ALLOW_CPU_RENDERER") != "1":
                raise BuildFailed("Vulkan renderer off: %s. A Vulkan build never falls back to the CPU renderer silently; "
                                  "fix the cause, or set NGB_ALLOW_CPU_RENDERER=1 to build for the CPU renderer on purpose "
                                  "(or pass --no-vulkan)." % reason)
            log("Vulkan renderer off: %s; the game NRO presents with Vulkan and renders on the CPU reference renderer"
                % reason)
    dksh = None
    if env.get("NGB_DEKO3D") == "1":
        dwhy: List[str] = []
        dksh = generate_dksh(tree, env, run, tc, plan, dwhy)
        log("deko3d backend (experimental, untested on a console): %s" %
            ("built in, off unless ngb-env.txt has NGB_GFX_BACKEND=deko3d" if dksh else "left out: " + "; ".join(dwhy)))
    image = _build_image(tc, plan, env)
    image_id = _image_id(tc, image, env, run)      # before the compile: the manifest records what the build ran in
    if pgo:
        log("PGO: lifted C compiled with the training profile in %s%s (ADR 0042)"
            % (pgo, " and its hot-function order" if order else ""))
    cmd = command(tc, tree, gen, toolkit, jobs, env, plan, spv, pgo, order, dksh)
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
    kind = "vulkan" if spv else "cpu"
    marker = nro_renderer(nro)
    if plan.on and spv and marker == "cpu":
        raise BuildFailed("the NRO was built with the SPIR-V headers but carries the CPU renderer marker; refusing it")
    dest = os.path.join(out_build, NRO)
    shutil.copy2(nro, dest)
    return {"toolchain": tc.kind, "toolchain_image": image, "toolchain_image_id": image_id, "nro": dest, "nro_bytes": os.path.getsize(dest), "jobs": jobs,
            "splash": splash_rec, "vulkan": plan.on, "renderer": kind, "glslang": glslang if spv else None,
            "spv_sha256": spv_sha256(tree) if spv else None, "nro_renderer_marker": marker, "deko3d": bool(dksh),
            # The DKSH headers and the specialised combiner's template, for the package's combiner pack (dkpack.py).
            "dksh_dir": os.path.join(tree, DKSH_DIR) if dksh else None}
