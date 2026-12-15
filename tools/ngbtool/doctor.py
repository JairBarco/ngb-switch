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


@dataclass
class Probe:
    which: Callable[[str], Optional[str]] = shutil.which
    env: Dict[str, str] = field(default_factory=lambda: dict(os.environ))
    exists: Callable[[str], bool] = os.path.exists
    python_version: Tuple[int, int] = tuple(sys.version_info[:2])  # type: ignore[assignment]
    has_module: Callable[[str], bool] = None  # type: ignore[assignment]
    free_gb: Callable[[str], Optional[float]] = None  # type: ignore[assignment]

    def __post_init__(self):
        if self.has_module is None:
            self.has_module = _has_module
        if self.free_gb is None:
            self.free_gb = _free_gb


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
        ok = p.python_version >= MIN_PYTHON_RECOMP
        out.append(Check("recomp", "python>=3.10", OK if ok else FAIL, "Python %s" % pv,
                         "" if ok else "xboxrecomp's tools need Python 3.10+; run doctor with a newer python3"))
        cap = p.has_module("capstone")
        out.append(Check("recomp", "capstone", OK if cap else FAIL,
                         "x86 disassembler for the lifter" + ("" if cap else ": not importable"),
                         "" if cap else "pip install capstone (inside a virtualenv)"))
        out.append(_tool(p, "recomp", ["git"], "fetches the pinned recompiler", "install git"))
        out.append(_tool(p, "recomp", ["cmake"], "build system", "install CMake 3.20+"))
        out.append(_tool(p, "recomp", ["ninja"], "build backend", "install Ninja", required=False))
        out.append(_tool(p, "recomp", ["clang", "gcc", "cc"], "host C compiler for tests and tools",
                         "install clang or gcc"))
        free = p.free_gb(work_dir)
        if free is None:
            out.append(Check("recomp", "disk", WARN, "could not measure free space at %s" % work_dir))
        else:
            ok = free >= MIN_FREE_GB
            out.append(Check("recomp", "disk", OK if ok else WARN,
                             "%.1f GB free at %s (estimate: %d GB needed)" % (free, work_dir, MIN_FREE_GB),
                             "" if ok else "free space or set NGB_LOCAL to a larger disk"))

    if "switch" in stages:
        dkp = p.env.get("DEVKITPRO")
        docker = p.which("docker")
        if not dkp:
            hint = ("install devkitPro (https://devkitpro.org/wiki/Getting_Started) and export "
                    "DEVKITPRO=/opt/devkitpro")
            if docker:
                hint += ", or build inside the devkitpro/devkita64 Docker image"
            out.append(Check("switch", "DEVKITPRO", FAIL, "environment variable not set", hint))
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
        out.append(Check("switch", "docker", OK if docker else WARN,
                         docker or "not found (optional: reproducible devkitPro image)"))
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
