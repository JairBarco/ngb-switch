"""Package smoke run (PKG-6): boot the package's game files on the host harness built from the SAME lift as the NRO.

The console package rc1 was built from a lift without the annotation set; it crashed with SIGBUS 0.26 s after boot.
`ngb package --verify --smoke` (and `ngb install`, by default) catches that on the computer: it

1. checks provenance: the package's MANIFEST.json records the annotation set and the lift hash, the lift folder in the
   build state hashes to the same value, and the state's NRO is the package's NRO;
2. builds the host harness (tools/host-boot/build.sh) from that lift folder (cached per lift hash, local only);
3. runs it on `switch-sd/switch/ngb-switch` (the package's own game files, zpack containers included) for N seconds of
   guest time with a no-input script (the title runs its boot logos and attract sequence by itself), with
   NGB_ICALL_STRICT=1 so a missed indirect call aborts instead of being skipped;
4. judges the harness report (`evaluate`) and stores the evidence under `smoke` in MANIFEST.json.

Console-faithful by default (MEMORY_MODES): the harness is built with NGB_CONSOLE_MEM=1 and run with --console-memory,
so it has the Switch's memory layout (kshim's window only, no reserved 4 GiB space, no MMIO fault handler; every guest
access bounds-checked as in the NRO, src/recomp_rt/ngb_gen_prelude.h). A lift that needs the host's fault handler
then fails here instead of on the console. `memory="host"` (NGB_SMOKE_MEMORY=host) runs the host layout instead.

Pass criteria (all must hold): the process exits 0 (no signal, no abort), `end=time-limit`, guest time within 2 % of
the requested seconds, `icall_misses=0`, `console_stray=0` (no guest access outside the window and the RAM alias), no strict-miss abort text, at least 90 % of the nominal 60 Hz vblanks, at
least MIN_FLIPS_PER_S flips per guest second (the title is presenting, not stalled), and at least one game file
opened. Only counts are recorded (no game data). Local only: the harness never runs in CI (tools/host-boot/build.sh).
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from typing import Callable, Dict, List, Optional

from . import paths

DEFAULT_SECONDS = 120
VBLANK_HZ = 60
MIN_VBLANK_FRACTION = 0.90      # of seconds * 60
MIN_FLIPS_PER_S = 20.0          # a 120 s no-input run on a real lift measured 7,181 flips (about 60/s) and 7,200 vblanks
GUEST_TOLERANCE = 0.02
NO_INPUT_SCRIPT = "# no input\n"
# ADR 0040: the runtime's boot line when the game-speed controller found the title's variables in the annotation set
# (the smoke run asks for --game-speed measure, which reads them without changing the game). A console package whose
# lift lacks them would run in slow motion whenever the console is slower than 60 fps: a failed smoke, never a pass.
GAME_SPEED_ON = "game speed (ADR 0040): controller on"
GAME_SPEED_OFF = "game speed (ADR 0040): off"
MEMORY_MODES = ("console", "host")


class SmokeError(Exception):
    """The smoke run could not be set up (not a failed run)."""


@dataclass
class SmokeResult:
    ok: bool
    guest_s: float = 0.0
    frames: int = 0
    vblanks: int = 0
    flips: int = 0
    faults: int = 0
    files_opened: int = 0
    end: str = ""
    seconds_requested: int = 0
    memory: str = ""  # memory layout of the run (MEMORY_MODES)
    game_speed: str = ""  # "on" when the ADR 0040 controller found the title's variables, else "off"
    problems: List[str] = field(default_factory=list)

    def evidence(self) -> str:
        return ("smoke %s: guest_s=%.1f frames=%d vblanks=%d flips=%d faults=%d files_opened=%d end=%s"
                % ("PASS" if self.ok else "FAIL", self.guest_s, self.frames, self.vblanks, self.flips, self.faults,
                   self.files_opened, self.end or "-"))

    def to_json(self) -> Dict:
        return {"ok": self.ok, "seconds_requested": self.seconds_requested, "guest_s": round(self.guest_s, 1),
                "frames": self.frames, "vblanks": self.vblanks, "flips": self.flips, "faults": self.faults,
                "files_opened": self.files_opened, "end": self.end, "memory": self.memory, "game_speed": self.game_speed,
                "problems": list(self.problems),
                "evidence": self.evidence(), "at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())}


def tree_sha256(root: str) -> str:
    """Content hash of a lift folder (file names, sizes and bytes; never stored with the bytes)."""
    h = hashlib.sha256()
    for dirpath, dirnames, files in os.walk(root):
        dirnames.sort()
        for f in sorted(files):
            p = os.path.join(dirpath, f)
            h.update(("%s\0%d\0" % (os.path.relpath(p, root).replace(os.sep, "/"), os.path.getsize(p))).encode())
            fh_hash = hashlib.sha256()
            with open(p, "rb") as fh:
                for chunk in iter(lambda: fh.read(1 << 20), b""):
                    fh_hash.update(chunk)
            h.update(fh_hash.digest())
    return h.hexdigest()


_KV = re.compile(r"(?<!\w)(\w+)=(-?\d+)")


def _kv(line: str) -> Dict[str, int]:
    return {k: int(v) for k, v in _KV.findall(line)}


def parse_report(stdout: str) -> Dict:
    """Pull the counts out of the harness's stdout (rt_boot format_report + nv2a line + optional pgraph line)."""
    rep: Dict = {"found": False, "end": "", "guest_ms": 0, "icall_misses": 0, "files_opened": 0, "flips": 0,
                 "vblanks": 0, "frames": None, "console_stray": 0}
    for line in stdout.splitlines():
        if line.startswith("stage=") and "guest_ms=" in line:
            kv = _kv(line)
            m = re.search(r"\bend=(\S+)", line)
            rep.update(found=True, end=m.group(1) if m else "", guest_ms=kv.get("guest_ms", 0),
                       icall_misses=kv.get("icall_misses", 0), files_opened=kv.get("files_opened", 0),
                       console_stray=kv.get("console_stray", 0))
        elif line.startswith("nv2a:"):
            kv = _kv(line)
            rep["flips"], rep["vblanks"] = kv.get("flips", 0), kv.get("vblanks", 0)
        elif line.startswith("pgraph: frames="):
            rep["frames"] = _kv(line).get("frames")
    return rep


FAULT_MARKERS = ("NGB_ICALL_STRICT", "SIGBUS", "SIGSEGV", "Bus error", "Segmentation fault", "wall limit reached")


def evaluate(stdout: str, stderr: str, returncode: int, seconds: int) -> SmokeResult:
    """Judge one harness run. `frames` is the renderer's frame count when the run had one, else the flips (frames
    the guest presented); faults counts a non-zero exit, strict-miss/signal text and every missed indirect call."""
    rep = parse_report(stdout)
    res = SmokeResult(ok=False, seconds_requested=seconds, end=rep["end"], guest_s=rep["guest_ms"] / 1000.0,
                      vblanks=rep["vblanks"], flips=rep["flips"], files_opened=rep["files_opened"])
    res.frames = rep["frames"] if rep["frames"] is not None else rep["flips"]
    faults = rep["icall_misses"]
    p = res.problems
    if returncode != 0:
        faults += 1
        p.append("the harness exited with %s" % ("signal %d" % -returncode if returncode < 0 else "code %d" % returncode))
    text = stdout + "\n" + stderr
    for mk in FAULT_MARKERS:
        if mk in text:
            faults += 1
            p.append("the run output mentions %r" % mk)
    res.faults = faults
    res.game_speed = "on" if GAME_SPEED_ON in text else "off"
    if res.game_speed != "on":
        why = ("the runtime says it is off" if GAME_SPEED_OFF in text else "no game-speed line in the run output")
        p.append("the game-speed controller (ADR 0040) is off: %s. The annotation set must name game_ticks_next_frame, "
                 "game_ticks_this_frame and game_present_request (data.json); without them the console runs in slow "
                 "motion below 60 fps" % why)
    if not rep["found"]:
        p.append("no boot report in the harness output (it died before the end of the run)")
    else:
        if rep["end"] != "time-limit":
            p.append("the run ended with end=%s, not time-limit" % (rep["end"] or "-"))
        if res.guest_s < seconds * (1 - GUEST_TOLERANCE):
            p.append("only %.1f s of guest time ran, %d s were requested" % (res.guest_s, seconds))
        if rep["icall_misses"]:
            p.append("%d missed indirect call(s)" % rep["icall_misses"])
        if rep["console_stray"]:
            p.append("%d guest access(es) outside the window and the RAM alias (console layout; see the "
                     "console-mem log lines)" % rep["console_stray"])
        if res.vblanks < seconds * VBLANK_HZ * MIN_VBLANK_FRACTION:
            p.append("%d vblanks, need at least %d" % (res.vblanks, int(seconds * VBLANK_HZ * MIN_VBLANK_FRACTION)))
        if res.flips < seconds * MIN_FLIPS_PER_S:
            p.append("%d flips, need at least %d (the title is not presenting)" % (res.flips, int(seconds * MIN_FLIPS_PER_S)))
        if res.files_opened < 1:
            p.append("no game file was opened")
    res.ok = not p
    return res


# ---- provenance ---------------------------------------------------------------------------------------------------

def check_provenance(manifest: Dict, state_stages: Dict, hash_tree: Callable[[str], str] = tree_sha256) -> str:
    """Returns the lift folder to build the harness from, or raises SmokeError when the package, the build state and
    the lift do not agree."""
    from . import build  # late: build imports this module
    prov = manifest.get("provenance") or {}
    ann = prov.get("annotation_set")
    if not ann or not ann.get("sha256"):
        raise SmokeError("MANIFEST.json records no annotation set (a package built without one, or before PKG-6): "
                         "rebuild it with NGB_ANNOTATIONS_ROOT set (docs/FINAL_BUILD.md section 4)")
    lift = prov.get("lift") or {}
    if not lift.get("sha256"):
        raise SmokeError("MANIFEST.json records no lift hash (built before PKG-6): rebuild and repackage")
    gen = build.lift_dir(state_stages)
    if not gen or not os.path.isdir(gen):
        raise SmokeError("the build state names no lift folder (or it is gone): pass the --out folder the package "
                         "was built in")
    sw = state_stages.get("switch-build", {}).get("outputs", {})
    nro = sw.get("nro")
    if not nro or not os.path.isfile(nro):
        raise SmokeError("the build state has no NRO (--out is not the folder this package was built in)")
    with open(nro, "rb") as fh:
        nro_sha = hashlib.sha256(fh.read()).hexdigest()
    if nro_sha != manifest.get("nro_sha256"):
        raise SmokeError("the build state's NRO is not the package's NRO (sha256 differs): the build folder was "
                         "rebuilt after this package was made, or it is another build")
    if hash_tree(gen) != lift["sha256"]:
        raise SmokeError("the lift folder %s no longer matches the lift hash in MANIFEST.json: the harness would not "
                         "be built from the lift that produced the package's NRO" % gen)
    return gen


# ---- harness -----------------------------------------------------------------------------------------------------

def harness_dir(cache_dir: str, lift_sha: str, memory: str = "console") -> str:
    return os.path.join(cache_dir, "smoke-host-boot", lift_sha[:16] + ("-console" if memory == "console" else ""))


def memory_mode(env: Dict[str, str]) -> str:
    m = (env.get("NGB_SMOKE_MEMORY") or "console").strip()
    if m not in MEMORY_MODES:
        raise SmokeError("NGB_SMOKE_MEMORY must be one of %s, got %r" % (", ".join(MEMORY_MODES), m))
    return m


def build_harness(gen: str, toolkit: Optional[str], out: str, env: Dict[str, str], log: Callable[[str], None],
                  run=subprocess.run, repo: str = paths.REPO_ROOT, memory: str = "console") -> str:
    script = os.path.join(repo, "tools", "host-boot", "build.sh")
    if not os.path.isfile(script):
        raise SmokeError("%s is missing" % script)
    if any(c.isspace() for c in out):
        raise SmokeError("the harness folder %s contains a space; set NGB_CACHE to a path without spaces" % out)
    os.makedirs(out, exist_ok=True)
    e = dict(env)
    e.update(NGB_GEN_DIR=gen, NGB_HOST_OUT=out)
    if toolkit:
        e["NGB_TOOLKIT_DIR"] = toolkit
    e.pop("CI", None)
    e.pop("GITHUB_ACTIONS", None)
    e["NGB_CONSOLE_MEM"] = "1" if memory == "console" else "0"
    log("building the host harness from the package's lift (cached in %s; the first build takes a while)" % out)
    r = run(["sh", script], env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode != 0:
        tail = "\n".join((r.stdout or "").splitlines()[-15:])
        raise SmokeError("the host harness did not build (exit %d):\n%s" % (r.returncode, tail))
    exe = os.path.join(out, "ngb-host-boot")
    if not os.path.isfile(exe):
        raise SmokeError("build.sh finished but %s is missing" % exe)
    return exe


def run_harness(exe: str, app_dir: str, seconds: int, env: Dict[str, str], run=subprocess.run,
                scratch_dir: Optional[str] = None, memory: str = "console"):
    """Runs the harness on a throwaway root: `game/` is a symlink to the package's game files (read only use), while
    saves/, cache/ and logs/ live in a temp folder under `scratch_dir` ($NGB_CACHE) that is deleted afterwards. Nothing
    is ever written inside the package. Returns (stdout, stderr, returncode)."""
    if scratch_dir:
        os.makedirs(scratch_dir, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="ngb-smoke-", dir=scratch_dir) as td:
        root = os.path.join(td, "root")
        os.makedirs(root)
        os.symlink(os.path.realpath(os.path.join(app_dir, "game")), os.path.join(root, "game"))
        for d in ("saves", "cache", "logs"):
            os.makedirs(os.path.join(root, d))
        script = os.path.join(td, "none.txt")
        with open(script, "w") as fh:
            fh.write(NO_INPUT_SCRIPT)
        e = dict(env)
        e["NGB_ICALL_STRICT"] = "1"
        # Wall watchdog: generous (the harness is slower than the console), only there so a hang cannot block forever.
        cmd = [exe, "--xbe", os.path.join(root, "game", "default.xbe"), "--root", root,
               "--time-limit-ms", str(seconds * 1000), "--input-script", script,
               "--wall-limit-s", str(max(900, seconds * 20)), "--game-speed", "measure"]
        if memory == "console":
            cmd.append("--console-memory")
        r = run(cmd, env=e, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
        return r.stdout or "", r.stderr or "", r.returncode


def run_smoke(package_dir: str, out: str, seconds: int = DEFAULT_SECONDS, cache_dir: Optional[str] = None,
              env: Optional[Dict[str, str]] = None, say=print, build_fn=build_harness, run_fn=run_harness) -> int:
    """Provenance check, harness build, run, judgement, MANIFEST.json `smoke`. 0 = pass, 1 = failed, 2 = cannot run."""
    from . import build
    env = dict(os.environ if env is None else env)
    package_dir = os.path.abspath(os.path.expanduser(package_dir))
    mpath = os.path.join(package_dir, "MANIFEST.json")
    try:
        with open(mpath, encoding="utf-8") as fh:
            manifest = json.load(fh)
        # The host harness cannot show which renderer the console NRO has, so check what the package records: a
        # --vulkan package on the CPU renderer is a failed smoke, never a pass.
        from . import package
        rp = package.renderer_check(manifest.get("provenance"), os.path.join(package_dir, "switch-sd", "switch",
                                                                            "ngb-switch", "ngb-switch.nro"))
        if rp and env.get("NGB_ALLOW_CPU_RENDERER") != "1":
            say("smoke FAIL: %s" % rp)
            return 1
        stages = build._load_state(os.path.join(out, build.STATE_FILE))["stages"]
        gen = check_provenance(manifest, stages)
        cache = cache_dir or paths.default_cache_dir(env)
        toolkit = stages.get("fetch-recompiler", {}).get("outputs", {}).get("toolkit")
        memory = memory_mode(env)
        exe = build_fn(gen, toolkit, harness_dir(cache, manifest["provenance"]["lift"]["sha256"], memory), env,
                       lambda m: say("  " + m), memory=memory)
    except (OSError, ValueError) as e:
        say("smoke: cannot run: %s" % e)
        return 2
    except SmokeError as e:
        say("smoke: cannot run: %s" % e)
        return 2
    app = os.path.join(package_dir, "switch-sd", "switch", "ngb-switch")
    say("  running the package's game files for %d s of guest time (no input, NGB_ICALL_STRICT=1, %s memory layout)"
        % (seconds, memory))
    t0 = time.time()
    stdout, stderr, rc = run_fn(exe, app, seconds, env, scratch_dir=os.path.join(cache, "smoke-run"), memory=memory)
    res = evaluate(stdout, stderr, rc, seconds)
    res.memory = memory
    say("%s (%.0f s wall)" % (res.evidence(), time.time() - t0))
    for p in res.problems:
        say("  - %s" % p)
    manifest["smoke"] = res.to_json()
    manifest.setdefault("provenance", {})["game_speed"] = res.game_speed
    tmp = mpath + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(manifest, fh, indent=2)
    os.replace(tmp, mpath)
    return 0 if res.ok else 1
