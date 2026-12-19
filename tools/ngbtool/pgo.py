"""Profile-guided optimisation of the lifted C (ADR 0042): a local training profile and the switch-build hook.

A profile is a folder of GCC `.gcda` files from a training run of the console-layout host harness, built on Linux
arm64 with devkitA64's GCC version (15.2.0) and the Switch build's flags and container paths
(tools/host-boot/pgo-train.sh), plus `pgo.json`, which names what it was trained on:

    {"schema": 1, "gcc": "15.2.0", "gen_sha256": ..., "prelude_sha256": ..., "toolkit_commit": ..., "gcda": N,
     "window": "..."}

switch-build uses a profile only when it matches the lift it compiles (same generated C, same prelude headers, same
GCC version): GCC identifies functions and checks their control-flow graphs by checksums of exactly these, and a
mismatch is a compile error (-Wcoverage-mismatch is an error by default). A profile is game-derived (execution
counts per lifted function): local only, never committed, uploaded or shared (AGENTS.md, RECOMP-3).

`ngb pgo check --profile <dir> --out <build folder>` says whether a profile matches a build folder's lift;
`ngb pgo manifest --profile <dir> --gen <lift>` writes pgo.json after a training run.
"""
from __future__ import annotations

import hashlib
import json
import os
from typing import Callable, Dict, List, Optional

from . import paths
from .smoke import tree_sha256

MANIFEST = "pgo.json"
SCHEMA = 1
# devkitA64's GCC in the pinned toolchain image (docker/Dockerfile, ADR 0006). The .gcda format and GCC's checksums
# are tied to the compiler version, so a profile records the GCC it was trained with and must equal this.
GCC_VERSION = "15.2.0"
# Every header the lifted C includes from this repository (ngb_gen_prelude.h and what it includes).
PRELUDE_HEADERS = ("ngb_gen_prelude.h", "ngb_perf.h", "ngb_gen_mmx.h", "ngb_gen_sse.h")
ORDER_FILE = "func_order.ld"
ENV = "NGB_PGO"   # off | <profile folder>; --pgo / --no-pgo override it
DEFAULT_DIR = "pgo"   # <out>/pgo: used by default when it holds a matching profile (pgo-train.sh writes it there)


class PgoError(Exception):
    pass


def prelude_sha256(switch_src: str) -> str:
    h = hashlib.sha256()
    for name in PRELUDE_HEADERS:
        p = os.path.join(switch_src, "src", "recomp_rt", name)
        h.update(name.encode() + b"\0")
        try:
            with open(p, "rb") as fh:
                h.update(hashlib.sha256(fh.read()).digest())
        except OSError:
            h.update(b"missing")
    return h.hexdigest()


def gcda_files(profile: str) -> List[str]:
    try:
        return sorted(f for f in os.listdir(profile) if f.endswith(".gcda"))
    except OSError:
        return []


def describe(gen: str, switch_src: str, toolkit_commit: Optional[str], gcc: str = GCC_VERSION) -> Dict:
    return {"schema": SCHEMA, "gcc": gcc, "gen_sha256": tree_sha256(gen), "prelude_sha256": prelude_sha256(switch_src),
            "toolkit_commit": toolkit_commit}


def write_manifest(profile: str, gen: str, switch_src: str, toolkit_commit: Optional[str], gcc: str = GCC_VERSION,
                   window: Optional[str] = None) -> Dict:
    profile = paths.require_outside_repo(profile, "--profile")
    m = describe(gen, switch_src, toolkit_commit, gcc)
    m["gcda"] = len(gcda_files(profile))
    if window:
        m["window"] = window
    with open(os.path.join(profile, MANIFEST), "w", encoding="utf-8") as fh:
        json.dump(m, fh, indent=1, sort_keys=True)
        fh.write("\n")
    return m


def load_manifest(profile: str) -> Dict:
    try:
        with open(os.path.join(profile, MANIFEST), encoding="utf-8") as fh:
            return json.load(fh)
    except (OSError, ValueError) as e:
        raise PgoError("%s has no readable %s (%s); train it with tools/host-boot/pgo-train.sh" % (profile, MANIFEST, e))


def problems(profile: str, gen: str, switch_src: str, toolkit_commit: Optional[str]) -> List[str]:
    """Why `profile` cannot be used for this lift (empty: it matches)."""
    try:
        m = load_manifest(profile)
    except PgoError as e:
        return [str(e)]
    out = []
    if m.get("schema") != SCHEMA:
        out.append("profile schema %r, expected %d" % (m.get("schema"), SCHEMA))
    if m.get("gcc") != GCC_VERSION:
        out.append("trained with GCC %s, the Switch toolchain is GCC %s" % (m.get("gcc"), GCC_VERSION))
    if not gcda_files(profile):
        out.append("no .gcda files")
    if m.get("prelude_sha256") != prelude_sha256(switch_src):
        out.append("the lifted-code prelude headers changed since training (src/recomp_rt/ngb_gen_*.h)")
    if toolkit_commit and m.get("toolkit_commit") and m.get("toolkit_commit") != toolkit_commit:
        out.append("trained on toolkit %s, this lift uses %s" % (m.get("toolkit_commit"), toolkit_commit))
    if not out and m.get("gen_sha256") != tree_sha256(gen):
        out.append("trained on a different lift (generated C changed; retrain after re-lifting)")
    return out


def requested(option: Optional[str], env: Dict[str, str], auto_dir: Optional[str] = None) -> Optional[str]:
    """The profile folder asked for (--pgo <dir>, else NGB_PGO=<dir>), else `auto_dir` (<out>/pgo) when it exists;
    None when off (--no-pgo, NGB_PGO=off, or nothing asked and no <out>/pgo)."""
    v = option if option is not None else env.get(ENV)
    if v is None or not v.strip():
        return auto_dir if auto_dir and os.path.isdir(auto_dir) else None
    v = v.strip()
    if v.lower() in ("0", "off", "no", "none"):
        return None
    return os.path.abspath(os.path.expanduser(v))


def explicit(option: Optional[str], env: Dict[str, str]) -> bool:
    v = option if option is not None else env.get(ENV)
    return bool(v and v.strip())


def resolve(option: Optional[str], gen: str, switch_src: str, toolkit_commit: Optional[str],
            env: Dict[str, str], auto_dir: Optional[str] = None,
            log: Callable[[str], None] = lambda m: None) -> Optional[str]:
    """The profile folder switch-build passes as NGB_PGO_USE, or None. Default (nothing asked): `auto_dir` when it
    holds a profile that matches the lift; one that does not match is left out with a log line saying why. An
    explicitly requested profile that does not match raises PgoError (never a silent fallback to a non-PGO build)."""
    d = requested(option, env, auto_dir)
    if d is None:
        return None
    if not explicit(option, env):
        why = problems(d, gen, switch_src, toolkit_commit)
        if why:
            log("PGO off: the profile in %s does not match this lift (%s); retrain it with "
                "tools/host-boot/pgo-train.sh" % (d, "; ".join(why)))
            return None
        return d
    if not os.path.isdir(d):
        raise PgoError("PGO profile folder %s does not exist" % d)
    why = problems(d, gen, switch_src, toolkit_commit)
    if why:
        raise PgoError("PGO profile %s does not match this lift: %s. Retrain it (tools/host-boot/pgo-train.sh) or "
                       "build without it (--no-pgo)" % (d, "; ".join(why)))
    return d


def fingerprint(profile: Optional[str]) -> Optional[str]:
    """Content hash of the profile folder for switch-build's fingerprint (None when off)."""
    return tree_sha256(profile) if profile else None


def order_file(profile: Optional[str]) -> Optional[str]:
    """A hot-function order (`func_order.ld`, ngb profile --order) kept in the profile folder, used with it."""
    if not profile:
        return None
    p = os.path.join(profile, ORDER_FILE)
    return p if os.path.isfile(p) else None


def cmd_pgo(a) -> int:
    if a.action == "manifest":
        m = write_manifest(a.profile, a.gen, a.switch_src, a.toolkit_commit, a.gcc, a.window)
        print("pgo: wrote %s (%d .gcda files)" % (os.path.join(a.profile, MANIFEST), m["gcda"]))
        return 0
    from . import build
    state = build._load_state(os.path.join(a.out, build.STATE_FILE))["stages"]
    gen = build.lift_dir(state)
    kit = state.get("fetch-recompiler", {}).get("outputs", {}).get("commit")
    if not gen:
        print("pgo: %s records no lift" % a.out)
        return 2
    why = problems(a.profile, gen, a.switch_src, kit)
    if why:
        print("pgo: does not match: " + "; ".join(why))
        return 1
    print("pgo: %s matches the lift in %s (%d .gcda files)" % (a.profile, gen, len(gcda_files(a.profile))))
    return 0


def register(sub) -> None:
    s = sub.add_parser("pgo", help="PGO profile of the lifted C: write its manifest, or check it against a build",
                       description=__doc__.split("\n\n")[0])
    s.add_argument("action", choices=("manifest", "check"))
    s.add_argument("--profile", required=True, help="the profile folder (.gcda files; outside every repository)")
    s.add_argument("--gen", help="manifest: the lift the profile was trained on")
    s.add_argument("--out", help="check: the build folder (state.json) to check against")
    s.add_argument("--switch-src", default=paths.REPO_ROOT, help="the repository the NRO is built from")
    s.add_argument("--toolkit-commit", help="manifest: the recompiler commit of the lift")
    s.add_argument("--gcc", default=GCC_VERSION, help="manifest: GCC version of the training build")
    s.add_argument("--window", help="manifest: free-text description of the training run")
    s.set_defaults(func=cmd_pgo)
