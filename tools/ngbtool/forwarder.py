"""`ngb package --forwarder`: a home-menu forwarder NSP that starts ngb-switch.nro in application mode.

The forwarder is the small hbloader-derived program nro-forwarder (ISC, pinned in forwarder.lock.json). It is fetched at
build time by commit and SHA-256, built in the same devkitPro toolchain as the game NRO, and packed into an NSP with
hacBrewPack (GPL-2.0, a separate program built from source on this machine, never copied into the repository). Nothing
of either project is vendored; no Nintendo logo, game data or prebuilt binary is involved.

Steps (all cached under <cache>/forwarder/):
  1. inputs   exefs/main + main.npdm (built), control/control.nacp + icon_<language>.dat (all 16), romfs/nextNroPath and
              romfs/nextArgv. These need no keys and are always produced.
  2. pack     needs YOUR prod.keys (--prod-keys, NGB_PROD_KEYS or ~/.switch/prod.keys), dumped from your own console.
              The keys are read in place by hacBrewPack: never copied, logged, put in the package or the manifest.
              Without them the NSP is skipped with one warning and the package step still succeeds.
Title ID: 0x01 + 11 hex digits of sha256("ngb-switch-title:v1") + 000 (a fixed ID in the application range).
Not legal advice; see docs/OPEN_QUESTIONS.md and docs/FINAL_BUILD.md.
"""
from __future__ import annotations

import base64
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tarfile
import urllib.request
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple

from . import paths, titleprofile

_PROFILE = titleprofile.load()         # per-title strings are data (tools/ngbtool/title_profile.json), not constants here
NSP_NAME = _PROFILE["nsp_name"]
NRO_PATH = _PROFILE["nro_path"]
TITLE_NAME = _PROFILE["title_name"]
AUTHOR = _PROFILE["author"]
DEFAULT_VERSION = "0.9.0-rc11"
TITLE_SEED = _PROFILE["title_seed"]
KEYGENERATION = 1                      # master_key_00: the NSP then loads on every firmware that has the title's SDK
NO_KEYS_WARNING = ("warning: no prod.keys: NSP not built; dump keys with Lockpick_RCM to ~/.switch/prod.keys, or "
                   "create the forwarder on the console with Sphaira")
LOCK_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "forwarder.lock.json")
ENV_KEYS, ENV_ICON = "NGB_PROD_KEYS", "NGB_NSP_ICON"
DEFAULT_KEYS = "~/.switch/prod.keys"
REPO_ICON = _PROFILE["icon"]
# Allowed members of the forwarder tarball; nothing else (no exe, logo, movie or default.*) is ever extracted.
USE_PREFIXES = ("source/", "Makefile", "hbl.json", "LICENSE.md")
# A plain dark 256x256 baseline JPEG (original, generated for this project, no EXIF): the icon when none is given.
PLAIN_ICON_B64 = (
    "/9j/wAARCAEAAQADASIAAhEBAxEB/8QAHwAAAQUBAQEBAQEAAAAAAAAAAAECAwQFBgcICQoL/8QAtRAAAgEDAwIEAwUFBAQAAAF9AQIDAAQRBR"
    "IhMUEGE1FhByJxFDKBkaEII0KxwRVS0fAkM2JyggkKFhcYGRolJicoKSo0NTY3ODk6Q0RFRkdISUpTVFVWV1hZWmNkZWZnaGlqc3R1dnd4eXqD"
    "hIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXGx8jJytLT1NXW19jZ2uHi4+Tl5ufo6erx8vP09fb3+Pn6/8QAHwEAAwEBAQ"
    "EBAQEBAQAAAAAAAAECAwQFBgcICQoL/8QAtREAAgECBAQDBAcFBAQAAQJ3AAECAxEEBSExBhJBUQdhcRMiMoEIFEKRobHBCSMzUvAVYnLRChYk"
    "NOEl8RcYGRomJygpKjU2Nzg5OkNERUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6goOEhYaHiImKkpOUlZaXmJmaoqOkpaanqKmqsrO0tb"
    "a3uLm6wsPExcbHyMnK0tPU1dbX2Nna4uPk5ebn6Onq8vP09fb3+Pn6/9sAQwACAgICAgIEAgIEBgQEBAYIBgYGBggKCAgICAgKDAoKCgoKCgwM"
    "DAwMDAwMDg4ODg4OEBAQEBASEhISEhISEhIS/9sAQwEDAwMFBAUIBAQIEw0LDRMTExMTExMTExMTExMTExMTExMTExMTExMTExMTExMTExMTEx"
    "MTExMTExMTExMTExMT/90ABAAQ/9oADAMBAAIRAxEAPwD8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooo"
    "oAKKKKACiiigAooooAKKKKAP/9D8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooA"
    "KKKKAP/9H8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9L8S6KKK6AC"
    "iiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9P8S6KKK6ACiiigAooooAKKKKACii"
    "igAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9T8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiig"
    "AooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9X8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAo"
    "oooAKKKKACiiigAooooAKKKKAP/9b8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooo"
    "oAKKKKAP/9f8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9D8S6KKK6"
    "ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9H8S6KKK6ACiiigAooooAKKKKAC"
    "iiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9L8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACii"
    "igAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9P8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiig"
    "AooooAKKKKACiiigAooooAKKKKAP/9T8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAo"
    "oooAKKKKAP/9X8S6KKK6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9b8S6KK"
    "K6ACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKACiiigAooooAKKKKAP/9k=")


class ForwarderError(RuntimeError):
    pass


@dataclass
class ForwarderResult:
    title_id: str
    inputs_dir: str
    nsp: Optional[str] = None            # path of the built NSP (None: skipped)
    skipped: Optional[str] = None
    warnings: List[str] = field(default_factory=list)
    info: Dict = field(default_factory=dict)      # goes into MANIFEST.json (never keys)


# ---- pure helpers (tested with synthetic data) ---------------------------------------------------------------------

def title_id(seed: str = TITLE_SEED) -> str:
    """0x01 + 11 hex digits of sha256(seed) + 000, as 16 lower-case hex digits (no 0x)."""
    return "01" + hashlib.sha256(seed.encode()).hexdigest()[:11] + "000"


def read_lock(path: str = LOCK_PATH) -> dict:
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def read_version(repo_root: str = paths.REPO_ROOT) -> str:
    try:
        with open(os.path.join(repo_root, "VERSION"), "r", encoding="utf-8") as fh:
            v = fh.read().strip()
        if v and len(v.encode()) < 16 and "\n" not in v:
            return v
    except OSError:
        pass
    return DEFAULT_VERSION


# The 16 NACP language slots, in slot and SupportedLanguageFlag bit order; hacBrewPack reads control/icon_<name>.dat.
LANGUAGES = ("AmericanEnglish", "BritishEnglish", "Japanese", "French", "German", "LatinAmericanSpanish", "Spanish",
             "Italian", "Dutch", "CanadianFrench", "Portuguese", "Russian", "Korean", "TraditionalChinese",
             "SimplifiedChinese", "BrazilianPortuguese")
ALL_LANGUAGES_FLAG = (1 << len(LANGUAGES)) - 1


def icon_files(icon: bytes) -> Dict[str, bytes]:
    """The same icon for every language, so HOME shows it whatever the console language is."""
    return {"control/icon_%s.dat" % lang: icon for lang in LANGUAGES}


def make_nacp(name: str = TITLE_NAME, author: str = AUTHOR, version: str = DEFAULT_VERSION) -> bytes:
    """A 0x4000-byte NACP: the same name and author in all 16 language slots, DisplayVersion at 0x3060."""
    if len(name.encode()) > 0x200 or len(author.encode()) > 0x100 or len(version.encode()) > 0x0F:
        raise ForwarderError("NACP name/author/version too long")
    b = bytearray(0x4000)
    for i in range(16):
        o = i * 0x300
        b[o:o + len(name.encode())] = name.encode()
        b[o + 0x200:o + 0x200 + len(author.encode())] = author.encode()
    struct.pack_into("<I", b, 0x302C, ALL_LANGUAGES_FLAG)     # supported language flag: all 16 languages
    b[0x3060:0x3060 + len(version.encode())] = version.encode()
    return bytes(b)


def read_nacp(data: bytes) -> Dict[str, str]:
    z = lambda s: s.split(b"\0", 1)[0].decode("utf-8")      # noqa: E731
    return {"name": z(data[0:0x200]), "author": z(data[0x200:0x300]), "version": z(data[0x3060:0x3070])}


def jpeg_info(data: bytes) -> Tuple[int, int, bool, bool]:
    """(width, height, baseline, has_exif) of a JPEG, or ForwarderError."""
    if data[:2] != b"\xff\xd8":
        raise ForwarderError("not a JPEG")
    i, exif = 2, False
    while i + 4 <= len(data):
        if data[i] != 0xFF:
            raise ForwarderError("corrupt JPEG")
        m = data[i + 1]
        if m == 0xDA:
            break
        n = struct.unpack(">H", data[i + 2:i + 4])[0]
        if m == 0xE1 and data[i + 4:i + 10] == b"Exif\0\0":
            exif = True
        if m in (0xC0, 0xC1, 0xC2):
            h, w = struct.unpack(">HH", data[i + 5:i + 9])
            return w, h, m != 0xC2, exif
        i += 2 + n
    raise ForwarderError("no frame header in the JPEG")


def check_icon(data: bytes) -> None:
    w, h, baseline, exif = jpeg_info(data)
    if (w, h) != (256, 256):
        raise ForwarderError("the NSP icon must be 256x256 (got %dx%d)" % (w, h))
    if not baseline:
        raise ForwarderError("the NSP icon must be a baseline (not progressive) JPEG")
    if exif:
        raise ForwarderError("the NSP icon must not carry EXIF data; re-save it without metadata")


def checked_path(p, kind: str, repo_root: str = paths.REPO_ROOT) -> str:
    """The one place user-supplied paths (CLI args, env) are validated before any file is opened or written.

    kind: "file" an existing regular file (the icon); "dir" an existing folder (input game files); "keys" the same, and not inside the repository (a key file must
    never sit where it could be committed); "outdir" a folder that exists or can be created, outside the repository
    and any git work tree; "cache" the same as "outdir". Returns the real absolute path. Never echoes key contents.
    """
    if not isinstance(p, str) or not p.strip() or "\0" in p:
        raise ForwarderError("empty or invalid %s path" % kind)
    rp = os.path.realpath(os.path.expanduser(p))
    if kind in ("file", "keys"):
        if not os.path.isfile(rp):  # NOSONAR this is the validator itself; it only answers ok or refused
            raise ForwarderError("%s is not a file" % ("the keys path" if kind == "keys" else rp))
        if kind == "keys" and paths.is_within(rp, repo_root):
            raise ForwarderError("refusing a keys file inside the repository; keep prod.keys outside it")
        return rp
    if kind == "dir":
        if not os.path.isdir(rp):  # NOSONAR this is the validator itself; it only answers ok or refused
            raise ForwarderError("%s is not a folder" % rp)
        return rp
    if kind in ("outdir", "cache"):
        if os.path.exists(rp) and not os.path.isdir(rp):  # NOSONAR this is the validator itself; it only answers ok or refused
            raise ForwarderError("%s is not a folder" % rp)
        try:
            return paths.require_outside_repo(rp, "the " + kind + " folder", repo_root)
        except paths.OutsideRepoError as e:
            raise ForwarderError(str(e))
    raise ForwarderError("unknown path kind %r" % kind)


def pick_icon(arg: Optional[str] = None, env=None, repo_icon: str = REPO_ICON) -> Tuple[bytes, str]:
    env = os.environ if env is None else env
    p = arg or env.get(ENV_ICON)
    if p:
        p = checked_path(p, "file")
        try:
            with open(p, "rb") as fh:  # NOSONAR path built under a folder validated by checked_path
                data = fh.read()
        except OSError as e:
            raise ForwarderError("cannot read the NSP icon %s: %s" % (p, e))
        src = "--nsp-icon"
    elif os.path.isfile(repo_icon):
        with open(repo_icon, "rb") as fh:
            data = fh.read()
        src = "assets/icon/ngb-icon.jpg"
    else:
        data, src = base64.b64decode(PLAIN_ICON_B64), "generated plain icon"
    check_icon(data)
    return data, src


def find_keys(arg: Optional[str] = None, env=None, home: Optional[str] = None) -> Optional[str]:
    env = os.environ if env is None else env
    for c in (arg, env.get(ENV_KEYS), os.path.join(home or "~", ".switch", "prod.keys") if home else DEFAULT_KEYS):
        if c:
            p = os.path.abspath(os.path.expanduser(c))
            if os.path.isfile(p):
                checked_path(p, "keys")     # NUL, not a file, inside the repository: refused
                return p
            if c is arg:
                raise ForwarderError("--prod-keys %s is not a file" % p)
    return None


def pfs0_parse(data: bytes) -> List[Tuple[str, int, int]]:
    """[(name, offset, size)] of a PFS0 image (offset from the start of the image). ForwarderError when malformed."""
    if len(data) < 16 or data[:4] != b"PFS0":
        raise ForwarderError("not a PFS0 (bad magic)")
    count, strsize = struct.unpack("<II", data[4:12])
    table = 16 + 24 * count
    base = table + strsize
    if count == 0 or base > len(data):
        raise ForwarderError("PFS0 header is truncated or empty")
    out = []
    for i in range(count):
        off, size, noff = struct.unpack("<QQI", data[16 + 24 * i:16 + 24 * i + 20])
        end = data.find(b"\0", table + noff, base)
        if end < 0:
            raise ForwarderError("PFS0 entry %d has an unterminated name" % i)
        name = data[table + noff:end].decode("utf-8", "replace")
        if base + off + size > len(data):
            raise ForwarderError("PFS0 entry %s runs past the end of the file" % name)
        out.append((name, base + off, size))
    return out


def romfs_files() -> Dict[str, bytes]:
    return {"nextNroPath": NRO_PATH.encode(), "nextArgv": NRO_PATH.encode()}      # no trailing newline


def patch_npdm_json(text: str) -> str:
    """hbl.json uses the old npdmtool keys; the pinned devkitPro image wants program_id* and one debug flag."""
    j = json.loads(text)
    for old, new in (("title_id", "program_id"), ("title_id_range_min", "program_id_range_min"),
                     ("title_id_range_max", "program_id_range_max")):
        if old in j:
            j[new] = j.pop(old)
    for c in j.get("kernel_capabilities", []):
        if c.get("type") == "debug_flags":
            c["value"] = {"allow_debug": True, "force_debug": False, "force_debug_prod": False}
    return json.dumps(j, indent=2)


def write_inputs(inputs: str, main: bytes, npdm: bytes, icon: bytes, version: str) -> Dict[str, str]:
    """Lay out exefs/, control/, romfs/ under `inputs`; returns the sha256 of each file."""
    shutil.rmtree(inputs, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    files = {"exefs/main": main, "exefs/main.npdm": npdm, "control/control.nacp": make_nacp(version=version)}
    files.update(icon_files(icon))
    files.update({"romfs/" + k: v for k, v in romfs_files().items()})
    out = {}
    for rel, data in files.items():
        p = os.path.join(inputs, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
        with open(p, "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
            fh.write(data)
        out[rel] = hashlib.sha256(data).hexdigest()
    return out


# ---- fetching and building (needs network, docker or devkitPro, a C compiler) ----------------------------------------

def _sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:  # NOSONAR path built under a folder validated by checked_path
        for b in iter(lambda: fh.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def fetch_pinned(entry: dict, cache: str, offline: bool = False, opener=urllib.request.urlopen) -> str:
    """The tarball for a lock entry, verified against its SHA-256 (downloaded once into `cache`)."""
    os.makedirs(cache, exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
    dest = os.path.join(cache, "%s-%s.tar.gz" % (entry["name"], entry["commit"][:12]))
    if not (os.path.isfile(dest) and _sha256_file(dest) == entry["sha256"]):  # NOSONAR path built under a folder validated by checked_path
        if offline:
            raise ForwarderError("%s is not cached at %s and --offline is set" % (entry["name"], dest))
        tmp = dest + ".part"
        try:
            with opener(entry["url"], timeout=120) as r, open(tmp, "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
                shutil.copyfileobj(r, fh)
        except OSError as e:
            raise ForwarderError("cannot download %s: %s" % (entry["url"], e))
        if _sha256_file(tmp) != entry["sha256"]:
            os.unlink(tmp)  # NOSONAR path built under a folder validated by checked_path
            raise ForwarderError("%s: SHA-256 does not match forwarder.lock.json; refusing it" % entry["url"])
        os.replace(tmp, dest)  # NOSONAR path built under a folder validated by checked_path
    return dest


def extract(tarball: str, dest: str, only: Optional[Tuple[str, ...]] = None) -> None:
    """Unpack a GitHub tarball (one top folder) into dest; `only` limits it to those path prefixes."""
    shutil.rmtree(dest, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    os.makedirs(dest)  # NOSONAR path built under a folder validated by checked_path
    with tarfile.open(tarball, "r:gz") as tf:  # NOSONAR tarball is a pinned, SHA-256-verified download
        for m in tf.getmembers():
            parts = m.name.split("/", 1)
            rel = parts[1] if len(parts) == 2 else ""
            if not rel or not m.isfile() or ".." in rel.split("/") or rel.startswith("/"):
                continue
            if only and not any(rel == p or rel.startswith(p) for p in only):
                continue
            p = os.path.join(dest, *rel.split("/"))
            os.makedirs(os.path.dirname(p), exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
            with tf.extractfile(m) as src, open(p, "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
                shutil.copyfileobj(src, fh)


def _make_cmd(tc, tree: str, env: Dict[str, str]) -> List[str]:
    from . import switchbuild
    if tc.kind == "docker":
        image = env.get("NGB_DEVKIT_DOCKER_IMAGE") or env.get("NGB_DEVKITA64_IMAGE") or switchbuild.DOCKER_IMAGE
        return tc.argv_prefix + switchbuild._user_args() + switchbuild.bind_mount(tree, "/work") + \
            ["-w", "/work", "-e", "DEVKITPRO=/opt/devkitpro", "-e", "RELEASE=1",
             "-e", "DEFINES=-DNORETURN=_Noreturn", image, "make"]
    if tc.kind == "native":
        return ["make"]
    raise ForwarderError("the forwarder needs the docker or native devkitPro toolchain (got %s)" % tc.kind)


def build_exefs(lock: dict, cache: str, env: Dict[str, str], offline: bool, log) -> Tuple[bytes, bytes]:
    """(main, main.npdm) of the forwarder, built once per pinned commit and cached."""
    from . import switchbuild
    fw = lock["forwarder"]
    root = os.path.join(cache, "forwarder", fw["commit"][:12])
    cm, cn = os.path.join(root, "main"), os.path.join(root, "main.npdm")
    if os.path.isfile(cm) and os.path.isfile(cn):  # NOSONAR path built under a folder validated by checked_path
        with open(cm, "rb") as a, open(cn, "rb") as b:  # NOSONAR path built under a folder validated by checked_path
            return a.read(), b.read()
    tar = fetch_pinned(fw, os.path.join(cache, "forwarder", "dl"), offline)
    src = os.path.join(root, "src")
    extract(tar, src, USE_PREFIXES)
    with open(os.path.join(src, "hbl.json"), "r", encoding="utf-8") as fh:  # NOSONAR path built under a folder validated by checked_path
        patched = patch_npdm_json(fh.read())
    with open(os.path.join(src, "hbl.json"), "w", encoding="utf-8") as fh:  # NOSONAR path built under a folder validated by checked_path
        fh.write(patched)
    try:
        tc = switchbuild.find_toolchain(env)
    except switchbuild.ToolchainMissing as e:
        raise ForwarderError(str(e))
    log("forwarder: building with the %s toolchain (%s)" % (tc.kind, tc.detail))
    cenv = dict(tc.env)
    cenv.update(RELEASE="1", DEFINES="-DNORETURN=_Noreturn")
    r = subprocess.run(_make_cmd(tc, src, env), cwd=src, env=cenv, capture_output=True, text=True)  # NOSONAR path built under a folder validated by checked_path
    nsp = os.path.join(src, "hbl.nsp")
    if r.returncode != 0 or not os.path.isfile(nsp):  # NOSONAR path built under a folder validated by checked_path
        raise ForwarderError("building the forwarder failed (exit %d): %s" % (r.returncode, (r.stdout + r.stderr)[-800:]))
    with open(nsp, "rb") as fh:  # NOSONAR path built under a folder validated by checked_path
        data = fh.read()
    ent = {n: data[o:o + s] for n, o, s in pfs0_parse(data)}
    if "main" not in ent or "main.npdm" not in ent:
        raise ForwarderError("the forwarder build has no main/main.npdm")
    with open(cm, "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
        fh.write(ent["main"])
    with open(cn, "wb") as fh:  # NOSONAR path built under a folder validated by checked_path
        fh.write(ent["main.npdm"])
    shutil.rmtree(src, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    return ent["main"], ent["main.npdm"]


def build_packer(lock: dict, cache: str, offline: bool, log) -> str:
    hb = lock["hacbrewpack"]
    root = os.path.join(cache, "forwarder", "hacbrewpack-" + hb["commit"][:12])
    exe = os.path.join(root, "hacbrewpack")
    if os.path.isfile(exe):  # NOSONAR path built under a folder validated by checked_path
        return exe
    extract(fetch_pinned(hb, os.path.join(cache, "forwarder", "dl"), offline), root)
    shutil.copyfile(os.path.join(root, "config.mk.template"), os.path.join(root, "config.mk"))  # NOSONAR path built under a folder validated by checked_path
    log("forwarder: building hacBrewPack %s from source" % hb["version"])
    r = subprocess.run(["make"], cwd=root, capture_output=True, text=True)  # NOSONAR path built under a folder validated by checked_path
    if r.returncode != 0 or not os.path.isfile(exe):  # NOSONAR path built under a folder validated by checked_path
        raise ForwarderError("building hacBrewPack failed (needs make and a C compiler): " + (r.stdout + r.stderr)[-600:])
    return exe


def pack(exe: str, inputs: str, keys: str, tid: str, workdir: str) -> str:
    """Run hacBrewPack on the inputs with the user's keys read in place. Returns the NSP path."""
    shutil.rmtree(workdir, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    os.makedirs(workdir)  # NOSONAR path built under a folder validated by checked_path
    cmd = [exe, "--nologo", "--titleid", tid, "-k", keys, "--keygeneration", str(KEYGENERATION),
           "--exefsdir", os.path.join(inputs, "exefs"), "--romfsdir", os.path.join(inputs, "romfs"),
           "--controldir", os.path.join(inputs, "control"),
           "--nspdir", os.path.join(workdir, "nsp"), "--ncadir", os.path.join(workdir, "nca"),
           "--tempdir", os.path.join(workdir, "tmp"), "--backupdir", os.path.join(workdir, "bak")]
    r = subprocess.run(cmd, cwd=workdir, capture_output=True, text=True)  # NOSONAR path built under a folder validated by checked_path
    nsp = os.path.join(workdir, "nsp", tid + ".nsp")
    if r.returncode != 0 or not os.path.isfile(nsp):
        # Only error lines are shown, and never anything that could carry key material.
        errs = [l for l in (r.stdout + r.stderr).splitlines() if re.search(r"error|fail|invalid|not (found|present)", l, re.I)]
        raise ForwarderError("hacBrewPack failed (exit %d): %s" % (r.returncode, "; ".join(errs[:3]) or "no details"))
    return nsp


def build(cache: Optional[str] = None, keys_arg: Optional[str] = None, icon_arg: Optional[str] = None,
          env=None, offline: bool = False, log=lambda m: None, repo_root: str = paths.REPO_ROOT) -> ForwarderResult:
    """Build and cache the inputs; build the NSP too when prod.keys are found."""
    env = dict(os.environ if env is None else env)
    cache = checked_path(cache or paths.default_cache_dir(env), "cache")
    lock = read_lock()
    tid = title_id()
    icon, icon_src = pick_icon(icon_arg, env)
    version = read_version(repo_root)
    main, npdm = build_exefs(lock, cache, env, offline, log)
    inputs = os.path.join(cache, "forwarder", "inputs-" + tid)
    hashes = write_inputs(inputs, main, npdm, icon, version)
    res = ForwarderResult(title_id="0x" + tid, inputs_dir=inputs)
    res.info = {"title_id": "0x" + tid, "next_nro_path": NRO_PATH, "title": TITLE_NAME, "author": AUTHOR,
                "display_version": version, "icon_source": icon_src, "inputs_dir": inputs, "inputs_sha256": hashes,
                "sources": {"nro-forwarder": {"commit": lock["forwarder"]["commit"], "tag": lock["forwarder"]["tag"],
                                              "sha256": lock["forwarder"]["sha256"]},
                            "hacbrewpack": {"commit": lock["hacbrewpack"]["commit"], "sha256": lock["hacbrewpack"]["sha256"],
                                            "version": lock["hacbrewpack"]["version"]}}}
    keys = find_keys(keys_arg, env)
    if not keys:
        res.skipped = "no prod.keys"
        res.warnings.append(NO_KEYS_WARNING)
        res.info["nsp"] = False
        return res
    exe = build_packer(lock, cache, offline, log)
    work = os.path.join(cache, "forwarder", "pack-tmp-%d" % os.getpid())
    try:
        res.nsp = pack(exe, inputs, keys, tid, work)
        final = os.path.join(cache, "forwarder", NSP_NAME)
        shutil.copyfile(res.nsp, final)  # NOSONAR path built under a folder validated by checked_path
        res.nsp = final
    finally:
        shutil.rmtree(work, ignore_errors=True)  # NOSONAR path built under a folder validated by checked_path
    res.info["nsp"] = True
    return res


def main(argv=None) -> int:
    """`python3 -I -m ngbtool.forwarder --out DIR [--keys FILE] [--icon JPG] [--cache DIR]`: the launcher NSP only (scripts/make-nsp.sh)."""
    import argparse
    ap = argparse.ArgumentParser(prog="make-nsp")
    ap.add_argument("--out", required=True, help="directory that receives ngb-switch.nsp (outside the repository)")
    ap.add_argument("--keys")
    ap.add_argument("--icon")
    ap.add_argument("--cache")
    a = ap.parse_args(argv)
    try:
        out = checked_path(a.out, "outdir")
        res = build(cache=a.cache, keys_arg=a.keys, icon_arg=a.icon, log=lambda m: print(m, flush=True))
    except (ForwarderError, paths.OutsideRepoError) as e:
        print("error: %s" % e)
        return 1
    for w in res.warnings:
        print(w)
    if not res.nsp:
        return 2
    os.makedirs(out, exist_ok=True)  # NOSONAR path built under a folder validated by checked_path
    dst = os.path.join(out, NSP_NAME)
    shutil.copyfile(res.nsp, dst)  # NOSONAR path built under a folder validated by checked_path
    print("nsp: %s title_id: %s" % (dst, res.title_id))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
