"""`ngb package --verify`: check a console package (package.assemble_console) before it goes on an SD card.

    tools/ngb package --verify --package-dir <dir> [--deep] [--dry-run]

Checks, each problem reported as one line (exit 1 when there is any, 0 and "package OK" otherwise):
  - the paths the NRO resolves exist under switch-sd/ (package.REQUIRED_DIRS, settings.toml, ngb-switch.nro,
    game/default.xbe), and default.xbe is a plain file (the NRO reads it outside the VFS);
  - the top-level ngb-switch.nro is byte-identical to the switch-sd copy and has the NRO0 magic;
  - every file in MANIFEST.json's file_list exists with the listed size and SHA-256, and nothing else is in the package;
  - with zpack game files, each container's header and block table validate (zpack.parse, the checks ZpackVfs makes),
    the decoded size and SHA-256 recorded in its header match the manifest's original size and hash, and the NRO
    carries the `NGB-ZPACK-READER v1` marker; --deep also decodes every block and checks the whole-file SHA-256;
  - settings.toml parses and equals the default (src/settings/default_settings.toml);
  - --dry-run: builds tests/kshim/pkg_dryrun (host compiler and libzstd needed) and opens a sample of game files through
    the kernel shim's file layer, path mapper and ZpackVfs, reading them to the end, including default.xbe raw.
Only reads the package; writes nothing there. Contains no game data.
"""
from __future__ import annotations

import json
import os
import re
import subprocess
import zlib
from typing import Callable, Dict, List, Optional

from . import forwarder, package, paths, zpack

APP = "/".join(("switch-sd",) + package.APP_DIR)        # switch-sd/switch/ngb-switch
GAME = APP + "/game"


def _p(root: str, rel: str) -> str:
    return os.path.join(root, *rel.split("/"))


def _toml_parses(path: str) -> Optional[str]:
    try:
        import tomllib  # type: ignore  # Python 3.11+
    except ImportError:
        return None      # Python 3.9/3.10: equality with the default file (which a test keeps valid) is the check
    try:
        with open(path, "rb") as fh:
            tomllib.load(fh)
    except (OSError, ValueError) as e:
        return "settings.toml does not parse: %s" % e
    return None


def verify(package_dir: str, deep: bool = False, say: Callable[[str], None] = lambda m: None) -> List[str]:
    """All problems found in the package folder (empty list = OK)."""
    problems: List[str] = []
    root = os.path.abspath(os.path.expanduser(package_dir))
    mpath = os.path.join(root, "MANIFEST.json")
    try:
        with open(mpath, "r", encoding="utf-8") as fh:
            m = json.load(fh)
    except (OSError, ValueError) as e:
        return ["MANIFEST.json missing or unreadable in %s: %s" % (root, e)]
    if not isinstance(m, dict) or m.get("kind") != package.CONSOLE_KIND:
        return ["%s is not a console package manifest (kind != %s)" % (mpath, package.CONSOLE_KIND)]
    files = m.get("file_list")
    if not isinstance(files, list) or not files:
        problems.append("MANIFEST.json has no file_list (package written by an older ngb; rebuild it)")
        files = []

    # 1. layout as the NRO resolves it
    app = _p(root, APP)
    for d in package.REQUIRED_DIRS:
        if not os.path.isdir(os.path.join(app, d)):
            problems.append("missing directory %s/%s" % (APP, d))
    for name in (package.NRO_NAME, package.SETTINGS_NAME):
        if not os.path.isfile(os.path.join(app, name)):
            problems.append("missing file %s/%s" % (APP, name))
    for name in (package.NRO_NAME, "INSTALL.txt", "TEST-CHECKLIST.txt"):
        if not os.path.isfile(os.path.join(root, name)):
            problems.append("missing top-level file %s" % name)
    xbe = os.path.join(app, "game", *package.RAW_GAME_FILES[0].split("/"))
    if not os.path.isfile(xbe):
        problems.append("missing %s/game/default.xbe" % APP)
    elif zpack.is_container(xbe):
        problems.append("%s/game/default.xbe is a zpack container; the NRO reads it raw" % APP)

    # 2. NRO
    top, sd = os.path.join(root, package.NRO_NAME), os.path.join(app, package.NRO_NAME)
    nro_sha = None
    if os.path.isfile(top) and os.path.isfile(sd):
        nro_sha = package._sha256(top)
        if package._sha256(sd) != nro_sha:
            problems.append("top-level ngb-switch.nro differs from %s/ngb-switch.nro" % APP)
        try:
            package.check_nro(top)
        except package.PackageError as e:
            problems.append(str(e))
        if m.get("nro_sha256") != nro_sha or m.get("nro_bytes") != os.path.getsize(top):
            problems.append("ngb-switch.nro does not match nro_sha256/nro_bytes in MANIFEST.json")

    # 3. every manifest file, and nothing else
    listed = set()
    for e in files:
        rel = e.get("path", "") if isinstance(e, dict) else ""
        if not rel or rel.startswith("/") or ".." in rel.split("/"):
            problems.append("bad path in the manifest file_list: %r" % (rel,))
            continue
        listed.add(rel)
        fp = _p(root, rel)
        if not os.path.isfile(fp):
            problems.append("missing: %s" % rel)
        elif os.path.getsize(fp) != e.get("size"):
            problems.append("size differs: %s (%d on disk, %s in the manifest)" % (rel, os.path.getsize(fp), e.get("size")))
        elif package._sha256(fp) != e.get("sha256"):
            problems.append("sha256 differs: %s" % rel)
    present = set()
    for dirpath, _, fs in os.walk(os.path.join(root, "switch-sd")):
        for f in fs:
            present.add(os.path.relpath(os.path.join(dirpath, f), root).replace(os.sep, "/"))
    for rel in sorted(present - listed):
        problems.append("not in the manifest: %s" % rel)

    # 3b. optional home-menu forwarder
    problems += verify_forwarder(root, m)

    # 4. settings
    sp = os.path.join(app, package.SETTINGS_NAME)
    if os.path.isfile(sp):
        why = _toml_parses(sp)
        if why:
            problems.append(why)
        try:
            with open(sp, "rb") as a, open(package.DEFAULT_SETTINGS, "rb") as b:
                if a.read() != b.read():
                    problems.append("settings.toml is not the default (src/settings/default_settings.toml)")
        except OSError as e:
            problems.append("cannot compare settings.toml with the default: %s" % e)

    # 5. zpack containers
    if m.get("game_files") == "zpack":
        if os.path.isfile(top) and not package.nro_reads_zpack(top):
            problems.append("game files are zpack but ngb-switch.nro has no %s marker"
                            % package.ZPACK_MARKER.decode())
        backend = None
        if deep:
            backend = zpack.find_backend()
            if backend is None:
                problems.append("--deep needs a zstd decoder (Python 3.14, the zstandard module or the zstd tool)")
                deep = False
        raw = {r.lower() for r in m.get("raw_game_files", package.RAW_GAME_FILES)}
        n = 0
        for e in files:
            rel = e.get("path", "")
            if not rel.startswith(GAME + "/"):
                continue
            fp = _p(root, rel)
            sub = rel[len(GAME) + 1:]
            if not os.path.isfile(fp) or sub.lower() in raw:
                continue
            n += 1
            try:
                h = zpack.read_header(fp)
            except (zpack.ZpackError, OSError) as ex:
                problems.append("zpack %s: %s" % (rel, ex))
                continue
            if e.get("original_size") != h.size:
                problems.append("zpack %s: decodes to %d bytes, the manifest says %s" % (rel, h.size, e.get("original_size")))
            if e.get("original_sha256") != h.sha256.hex():
                problems.append("zpack %s: header hash differs from the manifest's original_sha256" % rel)
            if deep and backend is not None:
                try:
                    if zpack.verify_file(fp, backend) != e.get("original_sha256"):
                        problems.append("zpack %s: decoded content differs from the manifest hash" % rel)
                except (zpack.ZpackError, OSError) as ex:
                    problems.append("zpack %s: %s" % (rel, ex))
        say("zpack containers checked: %d%s" % (n, " (decoded in full)" if deep else " (headers and index)"))
    return problems


def verify_forwarder(root: str, m: dict) -> List[str]:
    """ngb-switch.nsp, when there is one: PFS0 layout, NCA entries, title ID form, and the unencrypted inputs cached at
    build time (NACP fields and nextNroPath). NCAs are encrypted with the owner's keys, so their contents are not read."""
    problems: List[str] = []
    fw = m.get("forwarder") or {}
    nsp = os.path.join(root, package.NSP_NAME)
    if not os.path.isfile(nsp):
        if fw.get("nsp"):
            problems.append("MANIFEST.json says ngb-switch.nsp was built but the file is missing")
        return problems
    tid = fw.get("title_id", "")
    if not re.fullmatch(r"0x05[0-9a-f]{11}000", tid) or tid != "0x" + forwarder.title_id():
        problems.append("ngb-switch.nsp: title id %r is not the forwarder's (0x05 + 11 hex + 000)" % (tid,))
    try:
        with open(nsp, "rb") as fh:
            data = fh.read()
        ents = forwarder.pfs0_parse(data)
    except (OSError, forwarder.ForwarderError) as e:
        return problems + ["ngb-switch.nsp: %s" % e]
    names = [n for n, _, _ in ents]
    if len(set(names)) != len(names):
        problems.append("ngb-switch.nsp: duplicate entry names")
    if sum(1 for n in names if n.endswith(".cnmt.nca")) != 1:
        problems.append("ngb-switch.nsp: expected exactly one .cnmt.nca entry")
    if sum(1 for n in names if n.endswith(".nca") and not n.endswith(".cnmt.nca")) < 2:
        problems.append("ngb-switch.nsp: expected at least two other .nca entries (program, control)")
    for n, off, size in ents:
        if size == 0 or off + size > len(data):
            problems.append("ngb-switch.nsp: entry %s has a bad size" % n)
    if names and max(o + s for _, o, s in ents) != len(data):
        problems.append("ngb-switch.nsp: entry sizes do not add up to the file size")
    inp = fw.get("inputs_dir")
    if inp and os.path.isdir(inp):
        try:
            with open(os.path.join(inp, "romfs", "nextNroPath"), "rb") as fh:
                if fh.read() != forwarder.NRO_PATH.encode():
                    problems.append("forwarder input romfs/nextNroPath is not exactly %s" % forwarder.NRO_PATH)
            with open(os.path.join(inp, "romfs", "nextArgv"), "rb") as fh:
                if fh.read() != forwarder.NRO_PATH.encode():
                    problems.append("forwarder input romfs/nextArgv is not exactly %s" % forwarder.NRO_PATH)
            with open(os.path.join(inp, "control", "control.nacp"), "rb") as fh:
                nacp = forwarder.read_nacp(fh.read())
            if nacp != {"name": forwarder.TITLE_NAME, "author": forwarder.AUTHOR, "version": fw.get("display_version")}:
                problems.append("forwarder input control.nacp fields differ from the expected title/author/version")
        except OSError as e:
            problems.append("forwarder inputs unreadable: %s" % e)
    return problems


# ---- host dry run of the loader ----------------------------------------------------------------------------------

DRYRUN_TARGET = "pkg_dryrun"


def pick_sample(files: List[dict], limit: int = 12) -> List[dict]:
    """default.xbe, then the smallest, the largest and evenly spread game files (deterministic)."""
    game = [e for e in files if isinstance(e, dict) and e.get("path", "").startswith(GAME + "/")]
    size = lambda e: e.get("original_size", e.get("size", 0))      # noqa: E731
    game.sort(key=lambda e: e["path"])
    chosen: List[dict] = [e for e in game if e["path"] == GAME + "/default.xbe"]
    rest = [e for e in game if e not in chosen]
    if rest:
        by_size = sorted(rest, key=size)
        picks = [by_size[0], by_size[-1]]
        step = max(1, len(rest) // max(1, limit - 3))
        picks += rest[::step]
        for e in picks:
            if e not in chosen and len(chosen) < limit:
                chosen.append(e)
    return chosen


def build_dryrun(cache_dir: str, say: Callable[[str], None] = lambda m: None) -> str:
    """Compile tests/kshim/pkg_dryrun into <cache>/pkg-dryrun (outside the repository). Returns the binary path."""
    out = os.path.join(paths.require_outside_repo(cache_dir, "the dry-run build folder"), "pkg-dryrun")
    exe = os.path.join(out, DRYRUN_TARGET)
    cmd = ["make", "-C", os.path.join(paths.REPO_ROOT, "src", "kshim"), "BUILD=" + out, "SAN=", exe]
    say("building the host dry run: %s" % " ".join(cmd))
    try:
        r = subprocess.run(cmd, capture_output=True, text=True)
    except OSError as e:
        raise package.PackageError("cannot build the dry run (is make and a C++ compiler installed?): %s" % e)
    if r.returncode != 0 or not os.path.isfile(exe):
        raise package.PackageError("building the dry run failed (needs make, a C++17 compiler and libzstd with "
                                   "headers):\n" + (r.stdout + r.stderr)[-1200:])
    return exe


def _crc32(path: str) -> int:
    c = 0
    with open(path, "rb") as fh:
        for b in iter(lambda: fh.read(1 << 20), b""):
            c = zlib.crc32(b, c)
    return c & 0xFFFFFFFF


def dry_run(package_dir: str, cache_dir: Optional[str] = None, sample: int = 12,
            say: Callable[[str], None] = lambda m: None, exe: Optional[str] = None) -> List[str]:
    """Open a sample of game files through the loader's own code on this machine. Returns the problems."""
    root = os.path.abspath(os.path.expanduser(package_dir))
    try:
        with open(os.path.join(root, "MANIFEST.json"), "r", encoding="utf-8") as fh:
            files = json.load(fh).get("file_list") or []
    except (OSError, ValueError) as e:
        return ["dry run: MANIFEST.json unreadable: %s" % e]
    picks = pick_sample(files, sample)
    if not any(e["path"] == GAME + "/default.xbe" for e in picks):
        return ["dry run: no game/default.xbe in the manifest"]
    exe = exe or build_dryrun(cache_dir or paths.default_cache_dir(), say)
    rels = [e["path"][len(GAME) + 1:] for e in picks]
    args = list(rels)
    # The case-insensitive lookup the guest relies on (the game asks in its own spelling): the same file, upper case.
    upper = rels[0].upper()
    if upper != rels[0]:
        args.append(upper)
    r = subprocess.run([exe, _p(root, APP)] + args, capture_output=True, text=True)
    problems: List[str] = []
    got: Dict[str, str] = {}
    for line in r.stdout.splitlines():
        parts = line.split(" ", 2)
        if parts[0] == "FAIL":
            problems.append("dry run: %s" % line[5:])
        elif parts[0] == "OK" and len(parts) == 3:
            got[parts[1].replace("\\", "/")] = parts[2]
    if r.returncode != 0 and not problems:
        problems.append("dry run exited with %d: %s" % (r.returncode, (r.stdout + r.stderr)[-400:]))
    by_rel = {e["path"][len(GAME) + 1:]: e for e in picks}
    for rel, e in by_rel.items():
        if rel not in got:
            if not any(rel in p for p in problems):
                problems.append("dry run: no result for %s" % rel)
            continue
        fields = dict(kv.split("=", 1) for kv in got[rel].split())
        want = e.get("original_size", e.get("size"))
        if fields.get("size") != str(want):
            problems.append("dry run: %s reads as %s bytes, the manifest says %s" % (rel, fields.get("size"), want))
        elif fields.get("read") != str(want) and fields.get("crc32") != "-":
            problems.append("dry run: %s read %s of %s bytes" % (rel, fields.get("read"), want))
        # a file stored as is must read back to the same bytes (default.xbe always is)
        if "original_size" not in e and fields.get("crc32") not in (None, "-"):
            if int(fields["crc32"], 16) != _crc32(_p(root, e["path"])):
                problems.append("dry run: %s reads back different bytes than the file on disk" % rel)
    if upper != rels[0] and upper not in got and not any(upper in p for p in problems):
        problems.append("dry run: %s (upper case spelling) was not found" % upper)
    say("dry run: %d files opened and read through the loader (kernel file layer, path mapper, zpack reader)" % len(got))
    return problems


def run(package_dir: str, deep: bool = False, dry: bool = False, cache_dir: Optional[str] = None,
        say=print) -> int:
    """CLI body: prints the problems, returns the exit code (0 OK, 1 problems, 2 cannot run the dry run)."""
    problems = verify(package_dir, deep=deep, say=say)
    code = 1
    if dry and not problems:
        try:
            problems += dry_run(package_dir, cache_dir, say=say)
        except package.PackageError as e:
            say("error: %s" % e)
            return 2
    elif dry:
        say("dry run skipped: fix the problems above first")
    if problems:
        say("package has %d problem(s):" % len(problems))
        for p in problems:
            say("  - %s" % p)
        return code
    say("package OK: %s" % os.path.abspath(os.path.expanduser(package_dir)))
    return 0
