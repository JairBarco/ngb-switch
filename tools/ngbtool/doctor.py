"""`doctor`: check the local toolchain for each stage of the user build.

Checks are pure functions of a Probe (what is on PATH, the environment,
file existence, Python version), so tests run them against a fake machine.
Nothing here installs, downloads or changes anything.
"""
from __future__ import annotations

import os
import shutil
import sys
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional, Tuple

OK, WARN, FAIL = "ok", "warn", "FAIL"

STAGES = ("verify", "recomp", "switch")
MIN_PYTHON_TOOL = (3, 9)       # this tool
MIN_PYTHON_RECOMP = (3, 10)    # xboxrecomp's tools/README.md asks for 3.10+
MIN_FREE_GB = 20               # estimate, unverified: ~2.2M lines of C plus objects and LTO
MIN_MEM_GB = 8                 # ngbrecomp-nx sizes its Docker build for an 8 GiB VM (RECOMP_PIPELINE.md 2.1)
GB_PER_COMPILE_JOB = 2.0       # estimate, unverified: peak RSS of one devkitA64 GCC on a large generated file


@dataclass
class Probe:
    which: Callable[[str], Optional[str]] = shutil.which
    env: Dict[str, str] = field(default_factory=lambda: dict(os.environ))
    exists: Callable[[str], bool] = os.path.exists
    python_version: Tuple[int, int] = tuple(sys.version_info[:2])  # type: ignore[assignment]
    has_module: Callable[[str], bool] = None  # type: ignore[assignment]
    free_gb: Callable[[str], Optional[float]] = None  # type: ignore[assignment]
    memory_gb: Callable[[], Tuple[Optional[float], Optional[float]]] = None  # type: ignore[assignment]
    # The Python 3.10+ that stage discover would build the toolkit virtualenv from (toolkit.find_python), or None.
    toolkit_python: Callable[[], Optional[str]] = None  # type: ignore[assignment]
    # (docker path, image) -> "ok" | "down" (daemon not reachable) | "no-image" (image not pulled yet).
    docker_state: Callable[[str, str], str] = None  # type: ignore[assignment]

    def __post_init__(self):
        if self.toolkit_python is None:
            from . import toolkit
            self.toolkit_python = lambda: toolkit.find_python(self.which)
        if self.docker_state is None:
            self.docker_state = _docker_state
        if self.has_module is None:
            self.has_module = _has_module
        if self.free_gb is None:
            self.free_gb = _free_gb
        if self.memory_gb is None:
            self.memory_gb = _memory_gb


def _memory_gb() -> Tuple[Optional[float], Optional[float]]:
    """(total, available) RAM in GB, from /proc/meminfo (Linux) or sysctl + vm_stat (macOS). None if unknown."""
    import subprocess
    try:
        with open("/proc/meminfo", "r") as fh:
            info = {}
            for line in fh:
                k, _, v = line.partition(":")
                info[k.strip()] = int(v.split()[0]) * 1024
        total = info.get("MemTotal")
        avail = info.get("MemAvailable", info.get("MemFree"))
        return (total / 1e9 if total else None, avail / 1e9 if avail else None)
    except (OSError, ValueError, IndexError):
        pass
    try:
        total = int(subprocess.run(["sysctl", "-n", "hw.memsize"], capture_output=True, text=True,
                                   timeout=5).stdout.strip())
    except (OSError, ValueError, subprocess.SubprocessError):
        return None, None
    avail = None
    try:
        out = subprocess.run(["vm_stat"], capture_output=True, text=True, timeout=5).stdout
        page = 4096
        pages = {}
        for line in out.splitlines():
            if "page size of" in line:
                page = int(line.split("page size of")[1].split()[0])
            k, _, v = line.partition(":")
            v = v.strip().rstrip(".")
            if v.isdigit():
                pages[k.strip()] = int(v)
        free = sum(pages.get(k, 0) for k in ("Pages free", "Pages inactive", "Pages speculative", "Pages purgeable"))
        avail = free * page
    except (OSError, ValueError, IndexError, subprocess.SubprocessError):
        pass
    return total / 1e9, (avail / 1e9 if avail is not None else None)


def suggested_jobs(avail_gb: Optional[float], cpus: Optional[int] = None) -> int:
    """Compile jobs that fit in memory (estimate): what NGB_BUILD_JOBS should be if the build runs out of RAM."""
    cpus = cpus or os.cpu_count() or 1
    if avail_gb is None:
        return max(1, min(cpus, 2))
    return max(1, min(cpus, int(avail_gb // GB_PER_COMPILE_JOB)))


def _docker_state(docker: str, image: str) -> str:
    import subprocess
    try:
        if subprocess.run([docker, "info"], capture_output=True, timeout=30).returncode != 0:
            return "down"
        r = subprocess.run([docker, "image", "inspect", image], capture_output=True, timeout=30)
    except (OSError, subprocess.SubprocessError):
        return "down"
    return "ok" if r.returncode == 0 else "no-image"


def _has_module(name: str) -> bool:
    import importlib.util
    return importlib.util.find_spec(name) is not None


def _free_gb(path: str) -> Optional[float]:
    p = path
    while p and not os.path.exists(p):
        p = os.path.dirname(p)
    try:
        return shutil.disk_usage(p or "/").free / 1e9
    except OSError:
        return None


@dataclass
class Check:
    stage: str
    name: str
    status: str
    detail: str
    hint: str = ""


def _tool(p: Probe, stage: str, names, purpose: str, hint: str, required=True) -> Check:
    for n in names:
        path = p.which(n)
        if path:
            return Check(stage, names[0], OK, "%s (%s)" % (path, purpose))
    return Check(stage, names[0], FAIL if required else WARN, "not found on PATH (%s)" % purpose, hint)


def run_checks(p: Probe, stages=STAGES, work_dir: Optional[str] = None) -> List[Check]:
    out: List[Check] = []
    pv = "%d.%d" % p.python_version
    work_dir = work_dir or p.env.get("NGB_LOCAL") or os.path.expanduser("~/ngb-local")

    if "verify" in stages:
        ok = p.python_version >= MIN_PYTHON_TOOL
        out.append(Check("verify", "python", OK if ok else FAIL, "Python %s" % pv,
                         "" if ok else "install Python %d.%d or newer" % MIN_PYTHON_TOOL))

    if "recomp" in stages:
        # Stage discover provisions its own interpreter: a virtualenv made from the first Python 3.10+ it finds, with
        # capstone installed hash-locked (deps/toolkit-requirements.txt). So the Python running doctor does not have
        # to be 3.10+ or have capstone; what matters is that discover can find one (tools/ngbtool/toolkit.py).
        forced = p.env.get("NGB_TOOLKIT_PYTHON")
        if forced:
            out.append(Check("recomp", "python>=3.10", OK, "NGB_TOOLKIT_PYTHON=%s (used as given)" % forced))
            out.append(Check("recomp", "capstone", WARN, "not checked: NGB_TOOLKIT_PYTHON is used as given",
                             "that interpreter must have capstone 5.0.9 installed"))
        else:
            if p.python_version >= MIN_PYTHON_RECOMP:
                base = "this Python %s" % pv
                found = True
            else:
                tp = p.toolkit_python()
                found = bool(tp)
                base = tp or ""
            out.append(Check("recomp", "python>=3.10", OK if found else FAIL,
                             ("discover makes the toolkit virtualenv from %s" % base) if found else
                             "no Python 3.10+ on PATH or via `uv python find` (this one is %s)" % pv,
                             "" if found else "install Python 3.10+ (or uv), or set NGB_TOOLKIT_PYTHON"))
            out.append(Check("recomp", "capstone", OK if found else WARN,
                             "installed by discover into the toolkit virtualenv (hash-locked, "
                             "deps/toolkit-requirements.txt)" if found else
                             "discover installs it once a Python 3.10+ is available"))
        out.append(_tool(p, "recomp", ["git"], "updates this repository; fetch-recompiler itself uses HTTPS", "install git"))
        out.append(_tool(p, "recomp", ["cmake"], "build system", "install CMake 3.20+"))
        out.append(_tool(p, "recomp", ["ninja"], "build backend", "install Ninja", required=False))
        out.append(_tool(p, "recomp", ["clang", "gcc", "cc"], "host C compiler for tests and tools",
                         "install clang or gcc"))
        from . import paths
        try:
            paths.require_outside_repo(work_dir, "the work folder")
            out.append(Check("recomp", "work folder", OK, "%s (outside any repository)" % work_dir))
        except paths.OutsideRepoError as e:
            out.append(Check("recomp", "work folder", FAIL, str(e),
                             "set NGB_LOCAL or --out to a folder outside any git repository"))
        free = p.free_gb(work_dir)
        if free is None:
            out.append(Check("recomp", "disk", WARN, "could not measure free space at %s" % work_dir))
        else:
            ok = free >= MIN_FREE_GB
            out.append(Check("recomp", "disk", OK if ok else WARN,
                             "%.1f GB free at %s (estimate: %d GB needed)" % (free, work_dir, MIN_FREE_GB),
                             "" if ok else "free space or set NGB_LOCAL to a larger disk"))
        total, avail = p.memory_gb()
        if total is None:
            out.append(Check("recomp", "memory", WARN, "could not measure RAM",
                             "if the compiler gets killed, lower NGB_BUILD_JOBS"))
        else:
            jobs = suggested_jobs(avail)
            ok = total >= MIN_MEM_GB
            detail = "%.1f GB total, %s available; suggested NGB_BUILD_JOBS=%d (estimate)" % (
                total, "%.1f GB" % avail if avail is not None else "unknown", jobs)
            out.append(Check("recomp", "memory", OK if ok else WARN, detail,
                             "" if ok else "under %d GB: build with NGB_BUILD_JOBS=1 and close other programs"
                             % MIN_MEM_GB))

    if "switch" in stages:
        dkp = p.env.get("DEVKITPRO")
        docker = p.which("docker")
        if not dkp:
            hint = ("install devkitPro (https://devkitpro.org/wiki/Getting_Started) and export "
                    "DEVKITPRO=/opt/devkitpro")
            if docker:
                hint += ", or build inside the devkitpro/devkita64 Docker image"
                out.append(Check("switch", "DEVKITPRO", WARN,
                                 "not set; Docker is available, so the pinned devkitPro image can be used", hint))
            else:
                hint += "; or install Docker to use the pinned devkitPro image"
                out.append(Check("switch", "DEVKITPRO", FAIL, "environment variable not set and no Docker", hint))
        else:
            out.append(Check("switch", "DEVKITPRO", OK, dkp))
            files = [
                ("devkitA64 gcc", os.path.join(dkp, "devkitA64", "bin", "aarch64-none-elf-gcc"),
                 "dkp-pacman -S switch-dev"),
                ("libnx", os.path.join(dkp, "libnx", "lib", "libnx.a"), "dkp-pacman -S libnx"),
                ("switch.specs", os.path.join(dkp, "libnx", "switch.specs"), "dkp-pacman -S libnx"),
                ("elf2nro", os.path.join(dkp, "tools", "bin", "elf2nro"), "dkp-pacman -S switch-tools"),
                ("nacptool", os.path.join(dkp, "tools", "bin", "nacptool"), "dkp-pacman -S switch-tools"),
            ]
            for name, path, hint in files:
                ok = p.exists(path)
                out.append(Check("switch", name, OK if ok else FAIL,
                                 path if ok else "missing: %s" % path, "" if ok else hint))
        if not docker:
            out.append(Check("switch", "docker", WARN, "not found (optional when devkitPro is installed: "
                             "reproducible image)", "install Docker Desktop, docker engine, or colima"))
        else:
            from . import switchbuild
            image = p.env.get("NGB_DEVKIT_DOCKER_IMAGE") or p.env.get("NGB_DEVKITA64_IMAGE") or switchbuild.DOCKER_IMAGE
            state = p.docker_state(docker, image)
            if state == "ok":
                out.append(Check("switch", "docker", OK, "%s; image %s present" % (docker, image)))
            elif state == "no-image":
                out.append(Check("switch", "docker", WARN, "%s; daemon up, image %s not pulled yet" % (docker, image),
                                 "docker pull --platform %s %s (or let switch-build pull it)"
                                 % (switchbuild.DOCKER_PLATFORM, image)))
            else:
                out.append(Check("switch", "docker", WARN, "%s installed but the daemon is not running" % docker,
                                 "start Docker Desktop or `colima start`"))
    return out


def format_report(checks: List[Check]) -> str:
    lines = []
    for c in checks:
        lines.append("[%-4s] %-7s %-14s %s" % (c.status, c.stage, c.name, c.detail))
        if c.hint:
            lines.append("               -> %s" % c.hint)
    fails = sum(c.status == FAIL for c in checks)
    warns = sum(c.status == WARN for c in checks)
    lines.append("%d check(s): %d failed, %d warning(s)" % (len(checks), fails, warns))
    return "\n".join(lines)


def exit_code(checks: List[Check]) -> int:
    return 1 if any(c.status == FAIL for c in checks) else 0
