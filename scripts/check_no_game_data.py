#!/usr/bin/env python3
"""Game-data guard (ADR 0013, closes RECOMP-10). Run through scripts/check-no-game-data.sh.

Blocks anything that looks like game data, dumps, keys, recompiler output or game-derived blobs, by pattern. It never
contains or needs a game hash. Modes:
  (default)        files changed vs origin/main plus the index
  --all            every tracked file
  --dir DIR        every file under DIR (release artifacts; implies --artifacts)
  --artifacts      allow our own NRO/NSO/ELF/PE binaries, still block game magic, names, tables, hashes
  --files F...     explicit files
  --self-test      run built-in tests on synthetic fixtures generated on the fly
Archives (.zip, .tar, .tar.gz, .tgz) are scanned member by member. Exit: 0 ok, 1 blocked, 2 usage/config error.
"""
import fnmatch
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
ALLOW_FILE = os.path.join(HERE, "no-game-data.allow")
DENY_FILE = os.path.join(HERE, "denylist.sha256")

BAD_EXT = re.compile(r"\.(iso|xiso|xbe|xbx|xpr|xmv|xwb|xsb|xip|nro|nsp|xci|nca|keys?"
                     r"|bin|cue|img|mdf|mds|nrg|ccd|cso|7z|rar|log|ngbcap|ngbcap\.zst)$", re.I)
# Folders of disc dumps and of `ngb build` outputs (ADR 0010: gen/, gen-raw/, analysis/, game_files/, logs/).
BAD_DIR = re.compile(r"(^|/)(disc|game|gamedata|game_files|firmware|shader-cache|shadercache|recomp-out|generated"
                     r"|gen|gen-raw|analysis|lifted|logs|ngb-local|keys)/", re.I)
# Files known (from public ngbrecomp layout) to be game-derived or recorded from play.
BAD_NAME = re.compile(
    r"(^|/)(d3d_orig[^/]*|dsound_orig[^/]*|[^/]*native_model[^/]*\.inc|d3d-seed[^/]*|[^/]*(shader|pipeline)[-_]?seed[^/]*"
    r"|[^/]*\.seed"
    # `ngb build` / toolkit outputs (RECOMP_PIPELINE.md stages 5-8, ADR 0010): lifted code, analysis, manifests that
    # embed the input hash.
    r"|recomp_[^/]*\.(c|h)|hooks_(orig|table)\.c|[^/]*_analysis\.json|xbe_summary\.json"
    r"|state\.json|MANIFEST\.json|SOURCE\.txt)$", re.I)
# `ngb profile --order` outputs name the player's functions (ADR 0030 item 7): never in the repo, whatever their
# content. The synthetic CI fixture under tests/fixtures/ is the one exception. PGO training profiles (ADR 0042:
# .gcda/.gcno, the profile's pgo.json) are execution counts of the player's game: blocked by name everywhere and by
# their magic under any name (PGO_MAGIC).
BAD_ORDER = re.compile(r"^(?!tests/fixtures/)(?:.*/)?(?:func_order[^/]*\.(?:ld|ld64|tsv)|samples-\d{8}-\d{6}\.txt"
                       r"|ngb-io-prefetch[^/]*)$|(?:^|/)(?:[^/]*\.gcda|[^/]*\.gcno|pgo\.json)$", re.I)
PGO_MAGIC = (b"adcg", b"oncg")   # GCC's 'gcda' / 'gcno' magic, little-endian
# Pipeline cache files (src/gfx/pipeline_cache.hpp): shader modules, the VkPipelineCache blob, recipe lists. Recorded
# from the player's game (the shipped shader-recipes.bin too): blocked by name and by magic under any name, never waived.
CACHE_MAGIC = (b"NGB" + b"M", b"NGB" + b"P", b"NGB" + b"R")
CACHE_NAMES = ("pipelines.bin", "modules.bin", "prewarmed.bin", "pipeline-seed.bin")


# Console key material under any file name (a pasted prod.keys / title.keys): "name = <32+ hex digits>" lines.
KEY_LINE = re.compile(rb"^\s*(?:master_key_[0-9a-f]{2}|titlekek_source|key_area_key_\w+|aes_kek_generation_source"
                      rb"|aes_key_generation_source|header_key|package[12]_key_\w+|eticket_rsa_\w+|rights_id_[0-9a-f]+)"
                      rb"\s*=\s*[0-9a-f]{32,}\s*$", re.I | re.M)
KEY_LINE_TITLE = re.compile(rb"^[0-9a-f]{32}\s*=\s*[0-9a-f]{32}\s*$", re.I | re.M)   # title.keys: rights id = key


def bad_cache_name(rel):
    name = rel.rsplit("/", 1)[-1].lower()
    return name in CACHE_NAMES or (name.endswith(".bin") and "recipes" in name)
# The I/O trace (NGB_IO_TRACE) and the recorded prefetch list (`ngb io-prefetch-list`, ADR 0030 item (m)) name game files
# and their access order. The trace's name is the player's choice, so both are also recognised by their first line.
IO_HEADS = (b"# ngb io trace v1", b"# ngb io prefetch list v1")
# `ngb icall-sites` outputs (ADR 0030 item d): indirect-call target sets name game code addresses. Blocked by name
# (any extension, including the runtime's .run/.tmp files) and by the header the runtime writes on the first line,
# under any name; neither can be waived.
BAD_ICALL_NAME = re.compile(r"(?:^|/)icall_sites[^/]*\.(?:txt|tsv|run|tmp|json)$", re.I)
ICALL_HEADER = b"# ngb-icall" + b"-sites "
SRC_EXT = re.compile(r"\.(c|cc|cpp|cxx|h|hh|hpp|inc|inl|s|asm)$", re.I)
# Lifted-code markers. Written so this file does not match its own patterns.
MARK_ENTRY = re.compile(rb"RECOMP_ENTRY\(0x")
MARK_LABEL = re.compile(rb"^[ \t]*loc_[0-9A-Fa-f]{8}:", re.M)
MARK_SUB = re.compile(rb"\bsub_[0-9A-Fa-f]{8}\b")
MARK_SUBDEF = re.compile(rb"^[ \t]*(?:static[ \t]+)?void[ \t]+sub_[0-9A-Fa-f]{8}[ \t]*\([^)]*\)[ \t]*(?:\r?\n[ \t]*)?\{", re.M)
# apply-annotations outputs (tools/ngbtool/hooksplit.py) under any file name: renamed lifted bodies, the toolkit's
# per-function header comment, and the banner hooksplit writes into hooks_orig.c and hooks_table.c.
MARK_ORIG = re.compile(rb"^[ \t]*void[ \t]+ngb_orig_[0-9A-Fa-f]{8}[ \t]*\([^)]*\)[ \t]*(?:\r?\n[ \t]*)?\{", re.M)
MARK_HEADER = re.compile(rb"^ \* Original: 0x[0-9A-Fa-f]{8} - 0x[0-9A-Fa-f]{8}", re.M)
MARK_BANNER = re.compile(rb"stage apply-annotations from the player" + rb"'s own lift")
HEX_BYTE = re.compile(rb"0x[0-9A-Fa-f]{2}\b")
HEX_RUN = re.compile(rb"[0-9A-Fa-f]{1024,}")
ESC_RUN = re.compile(rb"(?:\\x[0-9A-Fa-f]{2}){512,}")

MAX_BYTES = 2_000_000          # any file
MAX_SRC_BYTES = 1_000_000      # one generated-looking source file
MAX_BIN_BYTES = 65_536         # PE/ELF/NRO/NSO above this need an allow-list entry
MAX_ARTIFACT_BIN = 64 * 1024 * 1024
HEX_BYTE_LIMIT = 2048
SUB_LIMIT = 20
SCAN_LIMIT = 4 * 1024 * 1024


def load_allow(path):
    pats = []
    if not os.path.exists(path):
        return pats
    for n, line in enumerate(open(path, encoding="utf-8"), 1):
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        pat, sep, why = s.partition("#")
        if not sep or not why.strip():
            raise SystemExit("%s:%d: allow-list entry needs a '# reason' comment" % (path, n))
        pats.append(pat.strip())
    return pats


def load_deny(path):
    out = set()
    if os.path.exists(path):
        for line in open(path, encoding="utf-8"):
            tok = line.split("#", 1)[0].strip().split()
            if tok:
                if not re.fullmatch(r"[0-9a-fA-F]{64}", tok[0]):
                    raise SystemExit("%s: not a sha256: %r" % (path, tok[0]))
                out.add(tok[0].lower())
    return out


class Cfg:
    def __init__(self, allow, deny, artifacts):
        self.allow, self.deny, self.artifacts = allow, deny, artifacts


def binary_kind(f, head, size):
    if head[:4] == b"\x7fELF":
        return "ELF"
    if head[:4] == b"NSO0":
        return "NSO"
    if head[16:20] == b"NRO0":
        return "NRO"
    if head[:2] == b"MZ" and size >= 0x40:
        off = int.from_bytes(head[0x3C:0x40], "little") if len(head) >= 0x40 else 0
        if 0 < off < size - 4:
            f.seek(off)
            if f.read(4) == b"PE\0\0":
                return "PE"
    return None


def scan(rel, size, opener, cfg):
    """Return a list of reasons this file is blocked (empty if fine)."""
    why = []
    allowed = any(fnmatch.fnmatch(rel, p) for p in cfg.allow)
    # Rules that an allow-list entry may NOT waive: game formats, names that are game-derived, deny-listed hashes,
    # and (repo mode) blocked extensions and folders (REV-2: an allow entry must never waive these).
    if BAD_NAME.search(rel) or BAD_ORDER.search(rel) or BAD_ICALL_NAME.search(rel) or bad_cache_name(rel):
        why.append("game-derived filename")
    if not cfg.artifacts:
        if BAD_EXT.search(rel):
            why.append("blocked extension")
        if BAD_DIR.search(rel):
            why.append("blocked directory")
    with opener() as f:
        head = f.read(8192)
        if head[:4] == b"XBEH":
            why.append("Xbox executable (XBE) magic")
        if head[:4] in (b"XPR0", b"XPR1"):
            why.append("Xbox XPR resource magic")
        if head[:3] == b"XIP":
            why.append("Xbox XIP resource magic")
        if head[:8] == b"NGBCAP01":
            why.append("frame capture (guest RAM, game data; keep it local)")
        if head.lstrip(b"\xef\xbb\xbf \t\r\n").startswith(ICALL_HEADER):
            why.append("indirect-call target sets (ngb icall-sites output)")
        if head.startswith(IO_HEADS):
            why.append("I/O trace or prefetch list (game file names)")
        if head[:4] in PGO_MAGIC:
            why.append("GCC profile data (.gcda/.gcno, ADR 0042)")
        if head[:4] in CACHE_MAGIC:
            why.append("pipeline cache or recipe list (game-derived)")
        if size >= 0x10000 + 20:
            f.seek(0x10000)
            if f.read(20) == b"MICROSOFT*XBOX*MEDIA":
                why.append("Xbox XISO volume descriptor")
        if size >= 0x8000 + 6:
            f.seek(0x8000)
            if f.read(6)[1:] == b"CD001":
                why.append("ISO9660 volume descriptor")
        if cfg.deny and size <= 512 * 1024 * 1024:
            f.seek(0)
            h = hashlib.sha256()
            for chunk in iter(lambda: f.read(1 << 20), b""):
                h.update(chunk)
            if h.hexdigest() in cfg.deny:
                why.append("sha256 on deny-list")
        if why or allowed:
            return why
        kind = binary_kind(f, head, size)
        if not cfg.artifacts:
            if size > MAX_BYTES:
                why.append("size %dB > %dB (binary or data?)" % (size, MAX_BYTES))
            if kind and size > MAX_BIN_BYTES:
                why.append("%s binary %dB > %dB" % (kind, size, MAX_BIN_BYTES))
        else:
            if kind and size > MAX_ARTIFACT_BIN:
                why.append("%s binary too large" % kind)
            if not kind and size > MAX_BYTES * 20:
                why.append("size %dB unexpectedly large for an artifact member" % size)
        if kind is None and b"\0" not in head:  # text
            f.seek(0)
            data = f.read(SCAN_LIMIT)
            if SRC_EXT.search(rel):
                if size > MAX_SRC_BYTES:
                    why.append("huge source file %dB (generated code?)" % size)
                if (MARK_ENTRY.search(data) or MARK_LABEL.search(data) or MARK_SUBDEF.search(data)
                        or MARK_ORIG.search(data) or MARK_HEADER.search(data) or MARK_BANNER.search(data)):
                    why.append("lifted-code marker")
                elif len(MARK_SUB.findall(data)) > SUB_LIMIT:
                    why.append("many sub_XXXXXXXX symbols (lifted code?)")
            if KEY_LINE.search(data) or KEY_LINE_TITLE.search(data):
                why.append("console key material (prod.keys / title.keys lines)")
            if len(HEX_BYTE.findall(data)) > HEX_BYTE_LIMIT or HEX_RUN.search(data) or ESC_RUN.search(data):
                why.append("long hex table / embedded blob")
    return why


def is_archive(rel):
    return re.search(r"\.(zip|tar|tar\.gz|tgz|tar\.xz|tar\.bz2)$", rel, re.I) is not None


def scan_archive(rel, path, cfg):
    bad = []

    def open_zip(zf, info):
        return lambda: zf.open(info)

    try:
        if zipfile.is_zipfile(path):
            with zipfile.ZipFile(path) as zf:
                for i in zf.infolist():
                    if not i.is_dir():
                        bad += [("%s!%s" % (rel, i.filename), w) for w in scan(i.filename, i.file_size, _seekable(zf, i), cfg)]
        else:
            with tarfile.open(path, "r:*") as tf:  # NOSONAR path comes from the walk of the checked tree
                for m in tf:
                    if m.isfile():
                        bad += [("%s!%s" % (rel, m.name), w) for w in scan(m.name, m.size, _seekable_tar(path, m.name), cfg)]
    except (zipfile.BadZipFile, tarfile.TarError, OSError) as e:
        bad.append((rel, "unreadable archive: %s" % e))
    return bad


class _Mem:
    """Seekable wrapper: members are read in a bounded way (first MAX 4 MiB + 0x10000-region probes)."""

    def __init__(self, reader, size):
        self.reader, self.size, self.pos, self.buf = reader, size, 0, {}

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.reader.close()

    def seek(self, p):
        self.pos = p

    def read(self, n=-1):
        # Sequential streams: re-open is expensive; cache whole member up to 64 MiB, else only head.
        if "all" not in self.buf:
            self.buf["all"] = self.reader.read(min(self.size, 64 * 1024 * 1024))
        d = self.buf["all"]
        out = d[self.pos:] if n < 0 else d[self.pos:self.pos + n]
        self.pos += len(out)
        return out


def _seekable(zf, info):
    return lambda: _Mem(zf.open(info), info.file_size)


def _seekable_tar(path, name):
    def op():
        tf = tarfile.open(path, "r:*")
        r = tf.extractfile(name)
        return _Mem(_Closer(r, tf), r.raw.size if hasattr(r, "raw") and hasattr(r.raw, "size") else tf.getmember(name).size)
    return op


class _Closer:
    def __init__(self, r, tf):
        self.r, self.tf = r, tf

    def read(self, n=-1):
        return self.r.read(n)

    def close(self):
        self.r.close()
        self.tf.close()


def run(files, cfg, root):
    """files: list of paths relative to root. Returns number of blocked items."""
    bad = []
    for rel in files:
        p = os.path.join(root, rel)
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        size = os.path.getsize(p)
        bad += [(rel, w) for w in scan(rel, size, lambda p=p: open(p, "rb"), cfg)]
        if is_archive(rel):
            bad += scan_archive(rel, p, cfg)
    for rel, w in bad:
        print("BLOCKED %s: %s" % (w, rel))
    return len(bad)


def git(*a):
    return subprocess.run(["git", *a], check=False, capture_output=True, text=True).stdout


def git_paths(*a):
    """Paths from a git listing, NUL-separated and unquoted: with the default core.quotePath, a name with non-ASCII
    bytes or a newline comes back as "t/caf\\303\\251.xbe", which is not a file, so it was silently skipped."""
    out = subprocess.run(["git", "-c", "core.quotePath=false", *a, "-z"], check=False, capture_output=True).stdout
    return [x for x in out.decode("utf-8", "surrogateescape").split("\0") if x]


def git_ok(*a):
    return subprocess.run(["git", *a], check=False, capture_output=True).returncode == 0


def walk(d):
    for dp, _, fns in os.walk(d):
        for fn in fns:
            yield os.path.relpath(os.path.join(dp, fn), d).replace(os.sep, "/")


def main(argv):
    if "--self-test" in argv:
        return self_test()
    artifacts = "--artifacts" in argv
    allow = load_allow(ALLOW_FILE)
    deny = load_deny(DENY_FILE)
    if "--dir" in argv:
        i = argv.index("--dir") + 1
        d = argv[i] if i < len(argv) else ""
        if not os.path.isdir(d):
            # A typo in a workflow must not turn into "ok" after scanning nothing.
            print("error: --dir needs an existing directory, got %r" % d)
            return 2
        cfg = Cfg(allow, deny, True)
        n = run(sorted(walk(d)), cfg, d)
        root = d
    else:
        root = git("rev-parse", "--show-toplevel").strip()
        os.chdir(root)
        cfg = Cfg(allow, deny, artifacts)
        if "--files" in argv:
            files = argv[argv.index("--files") + 1:]
        elif "--all" in argv:
            files = git_paths("ls-files")
        elif not git_ok("rev-parse", "--verify", "-q", "origin/main^{commit}"):
            # Without origin/main the branch diff is empty and everything committed would pass unseen.
            print("note: origin/main not found (no remote, or a fork named differently); scanning all tracked files")
            files = git_paths("ls-files")
        else:
            files = sorted(set(git_paths("diff", "--name-only", "--cached")
                               + git_paths("diff", "--name-only", "origin/main...HEAD")))
        n = run(files, cfg, root)
    if n:
        print("Game data and anything generated from it must stay out of the repository and release artifacts.")
        print("Allow-listing needs a reasoned entry in scripts/no-game-data.allow (never for game formats).")
        return 1
    print("ok: no game data, keys, recompiler output or oversized files")
    return 0


def self_test():
    """Synthetic fixtures only; every byte is generated here."""
    def put(root, rel, data=b"", at=0, size=None):
        p = os.path.join(root, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.seek(at)
            f.write(data)
            if size and size > at + len(data):
                f.truncate(size)

    fails = []

    def expect(name, cond):
        print(("pass " if cond else "FAIL ") + name)
        if not cond:
            fails.append(name)

    with tempfile.TemporaryDirectory() as t:
        put(t, "ok/readme.md", b"hello\n")
        put(t, "ok/small.c", b"int main(void){return 0;}\n")
        put(t, "bad/xbe.dat", b"XBEH" + b"\0" * 100)
        put(t, "bad/xiso.dat", b"MICROSOFT*XBOX*MEDIA", at=0x10000)
        put(t, "bad/iso.dat", b"\x01CD001", at=0x8000)
        put(t, "bad/tex.dat", b"XPR0" + b"\0" * 64)
        put(t, "bad/res.dat", b"XIP0" + b"\0" * 64)
        put(t, "bad/d3d_orig.c", b"/* x */\n")
        put(t, "bad/dsound_orig_x.c", b"/* x */\n")
        put(t, "bad/a_native_model.inc", b"\n")
        put(t, "bad/d3d-seed.bin", b"\0")
        put(t, "bad/huge.dat", b"\0", size=MAX_BYTES + 10)
        put(t, "bad/pasted-keys.txt", b"master_key_00 = " + b"ab" * 16 + b"\n")
        put(t, "bad/pasted-titlekeys.txt", b"cd" * 16 + b" = " + b"ef" * 16 + b"\n")
        put(t, "ok/key-names.md", b"prod.keys has master_key_00 = <32 hex digits>; never commit it.\n")
        put(t, "bad/big.elf", b"\x7fELF" + b"\0" * (MAX_BIN_BYTES + 10))
        put(t, "bad/lift1.c", b"void f(){\n" + b"RECOMP" + b"_ENTRY(" + b"0x1000)\n}\n")
        put(t, "bad/lift2.c", b"f:\n" + b"loc_" + b"0012AB34:\n  ret\n")
        put(t, "bad/hex.h", b"const unsigned char t[]={" + b"0x1f," * 2500 + b"};\n")
        put(t, "bad/hexrun.txt", b"A" * 2000 + b"\n")
        put(t, "bad/subs.c", b"".join(b"void sub_%08X(void);\n" % i for i in range(30)))
        put(t, "bad/xbe.nro", b"x")
        put(t, "bad/frame.dat", b"NGBCAP01" + b"\0" * 16)
        put(t, "bad/frame.ngbcap.zst", b"x")
        put(t, "ok2/okelf.elf", b"\x7fELF" + b"\0" * (MAX_BIN_BYTES + 10))
        put(t, "ok2/dir/note.md", b"RECOMP_ENTRY(0x mentioned in docs is fine\n")
        pe = bytearray(b"MZ" + b"\0" * 0x3E)
        pe[0x3C:0x40] = (0x80).to_bytes(4, "little")
        put(t, "bad/pe.exe", bytes(pe) + b"\0" * 0x40 + b"PE\0\0" + b"\0" * MAX_BIN_BYTES)
        nro = b"\0" * 16 + b"NRO0" + b"\0" * (MAX_BIN_BYTES + 100)
        put(t, "bad/x.bin", nro)
        put(t, "art/ngb-diag.nro", nro)
        put(t, "art/tool.py", b"print(1)\n")
        put(t, "art/bundle/default.xbe.txt", b"XBEH0000")
        # archive with a game magic member and a clean one
        import io
        bio = io.BytesIO()
        with zipfile.ZipFile(bio, "w") as zf:
            zf.writestr("inner/a.txt", b"hi")
            zf.writestr("inner/b.dat", b"XBEH" + b"\0" * 10)
        put(t, "bad/pack.zip", bio.getvalue())
        bio = io.BytesIO()
        with tarfile.open(fileobj=bio, mode="w:gz") as tf:
            ti = tarfile.TarInfo("m/d.dat")
            data = b"XPR0" + b"\0" * 8
            ti.size = len(data)
            tf.addfile(ti, io.BytesIO(data))
        put(t, "bad/pack.tgz", bio.getvalue())
        put(t, "art2/clean.tgz", _tgz({"ngb/tool.py": b"print(1)\n"}))
        # M3 outputs someone might stage by mistake (all synthetic; names and markers only).
        m3 = {
            "m3/gen/recomp_0001.c": b"/* x */\n",
            "m3/gen/small.c": b"int x;\n",
            "m3/src/one.c": b"void sub_" + b"0001ABCD(void) {\n}\n",
            "m3/src/two.c": b"void sub_" + b"0001ABCD(void)\n{\n}\n",
            "m3/src/three.c": b"void ngb_" + b"orig_0001ABCD(void)\n{\n}\n",
            "m3/src/four.c": b"/**\n * f\n * Orig" + b"inal: 0x0001ABCD - 0x0001ABDD (16 bytes)\n */\n",
            "m3/src/five.c": b"/* Generated on this machine by `ngb build` stage apply-" + b"annotations from the "
                             b"player's own lift. */\n",
            "m3/analysis/notes.json": b"{}\n",
            "m3/x/default_analysis.json": b"{}\n",
            "m3/x/xbe_summary.json": b"{}\n",
            "m3/x/functions_from_run.log": b"ok\n",
            "m3/x/state.json": b"{}\n",
            "m3/x/MANIFEST.json": b"{}\n",
            "m3/x/SOURCE.txt": b"input_sha256 0\n",
            "m3/x/hooks_orig.c": b"\n",
            "m3/game_files/readme.txt": b"x\n",
            "m3/logs/build-1.txt": b"x\n",
            "m3/x/track.bin": b"x",
            "m3/x/track.cue": b"x\n",
            "m3/x/pack.7z": b"x",
        }
        for rel, data in m3.items():
            put(t, rel, data)
        for rel in ("x/func_order.tsv", "func_order.ld64", "samples-20260101-120000.txt", "tests/fixtures/func_order.ld"):
            put(t, rel, b"1 plain_name\n")
        for rel in ("x/icall_sites.txt", "icall_sites.txt.run", "y/icall_sites-merged.tsv"):
            put(t, rel, b"plain\n")
        for rel in ("p/recomp_0000.gcda", "p/recomp_0000.gcno", "p/pgo.json"):
            put(t, rel, b"plain\n")
        put(t, "p/renamed.bin", b"adcg" + b"\0" * 12)
        put(t, "p/list.dat", b"NGB" + b"R" + b"\1\0" + b"\0" * 26)
        put(t, "p/shader-recipes.bin", b"\0" * 8)
        put(t, "z/renamed.dat", ICALL_HEADER + b"1\n0002000b 0 00010010 3 1\n")
        put(t, "ok/devirt-notes.md", b"The file starts with a header line; see tools/ngbtool/devirt.py.\n")
        known = b"synthetic-denylist-content-not-game-data"
        put(t, "bad/denied.txt", known)

        def blocked(rel, **kw):
            cfg = Cfg(kw.get("allow", []), kw.get("deny", set()), kw.get("artifacts", False))
            return bool(run([rel], cfg, t) if False else _quiet(rel, cfg, t))

        for rel in sorted(os.listdir(os.path.join(t, "bad"))):
            if rel in ("denied.txt", "x.bin"):
                continue
            expect("blocks " + rel, blocked("bad/" + rel))
        expect("blocks NRO-by-magic as binary", blocked("bad/x.bin"))
        expect("passes clean readme", not blocked("ok/readme.md"))
        expect("passes small source", not blocked("ok/small.c"))
        expect("passes docs mentioning markers", not blocked("ok2/dir/note.md"))
        expect("big elf blocked w/o allow", blocked("ok2/okelf.elf"))
        expect("big elf ok with allow", not blocked("ok2/okelf.elf", allow=["ok2/*.elf"]))
        expect("allow cannot waive XBE", blocked("bad/xbe.dat", allow=["bad/*"]))
        expect("allow cannot waive game filename", blocked("bad/d3d_orig.c", allow=["bad/*"]))
        expect("profile order file blocked", blocked("x/func_order.tsv") and blocked("func_order.ld64", allow=["*"]))
        expect("profile sample file blocked", blocked("samples-20260101-120000.txt"))
        expect("synthetic order fixture ok", not blocked("tests/fixtures/func_order.ld"))
        for rel in ("p/recomp_0000.gcda", "p/recomp_0000.gcno", "p/pgo.json"):
            expect("PGO profile file blocked by name " + rel, blocked(rel) and blocked(rel, allow=["*"]))
        expect("PGO profile data blocked by magic", blocked("p/renamed.bin"))
        expect("recipe list blocked by magic", blocked("p/list.dat"))
        expect("recipe list blocked by name", blocked("p/shader-recipes.bin"))
        expect("recipe list blocked by magic in artifacts mode", blocked("p/list.dat", artifacts=True))
        for rel in ("x/icall_sites.txt", "icall_sites.txt.run", "y/icall_sites-merged.tsv"):
            expect("icall target-set file blocked by name " + rel, blocked(rel) and blocked(rel, allow=["*"]))
        expect("icall target-set header blocked under any name",
               blocked("z/renamed.dat") and blocked("z/renamed.dat", allow=["*"]))
        expect("notes about the devirtualise stage pass", not blocked("ok/devirt-notes.md"))
        put(t, "x/ngb-io-prefetch.txt", b"a\t0\n")
        put(t, "x/run1.trace", b"# ngb io trace v1 (local only)\nF 1 a\n")
        put(t, "x/mylist.txt", b"# ngb io prefetch list v1: x\na\t0\n")
        put(t, "x/io.cpp", b'const char* h = "# ngb io trace v1";\n')
        expect("prefetch list blocked by name", blocked("x/ngb-io-prefetch.txt", allow=["*"]))
        expect("io trace blocked by header", blocked("x/run1.trace", allow=["*"]))
        expect("prefetch list blocked by header", blocked("x/mylist.txt"))
        expect("source quoting the io header ok", not blocked("x/io.cpp"))
        expect("allow waives hex table", not blocked("bad/hex.h", allow=["bad/hex.h"]))
        expect("allow cannot waive blocked extension (REV-2)", blocked("bad/xbe.nro", allow=["bad/*"]))
        expect("allow cannot waive blocked folder (REV-2)", blocked("m3/gen/small.c", allow=["m3/*"]))
        for rel in sorted(m3):
            expect("blocks M3 output " + rel, blocked(rel))
            if not rel.startswith("m3/src/"):  # content markers stay waivable by design (allow-file header)
                expect("allow cannot waive M3 output " + rel, blocked(rel, allow=["m3/*"]))
        put(t, "ok/annotations/x/functions.json", b'{"functions": [{"va": "0x00011000"}]}\n')
        expect("passes annotation-style functions.json", not blocked("ok/annotations/x/functions.json"))
        expect("artifacts mode allows NRO", not blocked("art/ngb-diag.nro", artifacts=True))
        expect("repo mode blocks NRO", blocked("art/ngb-diag.nro"))
        expect("artifacts mode still blocks XBE magic", blocked("art/bundle/default.xbe.txt", artifacts=True))
        expect("artifacts mode blocks zip member", blocked("bad/pack.zip", artifacts=True))
        expect("artifacts mode blocks tgz member", blocked("bad/pack.tgz", artifacts=True))
        expect("clean tgz passes", not blocked("art2/clean.tgz", artifacts=True))
        digest = hashlib.sha256(known).hexdigest()
        expect("passes without deny entry", not blocked("bad/denied.txt"))
        expect("deny-list hash blocks", blocked("bad/denied.txt", deny={digest}))
        expect("allow cannot waive deny-list", blocked("bad/denied.txt", deny={digest}, allow=["bad/*"]))
        al = os.path.join(t, "a1")
        open(al, "w").write("path/x  # because reasons\n")
        expect("allow-file with reason loads", load_allow(al) == ["path/x"])
        open(al, "w").write("path/x\n")
        try:
            load_allow(al)
            expect("allow-file without reason rejected", False)
        except SystemExit:
            expect("allow-file without reason rejected", True)
        open(al, "w").write("# only a comment\n\n")
        expect("denylist file comments ok", load_deny(al) == set())
        expect("--dir on a missing folder is an error", _quiet_main(["--dir", os.path.join(t, "nope")]) == 2)
        expect("--dir without a value is an error", _quiet_main(["--dir"]) == 2)
        if shutil.which("git"):
            _git_self_test(t, expect)
    print("self-test: %s" % ("FAILED %d" % len(fails) if fails else "ok"))
    return 1 if fails else 0


def _tgz(members):
    import io
    bio = io.BytesIO()
    with tarfile.open(fileobj=bio, mode="w:gz") as tf:
        for n, d in members.items():
            ti = tarfile.TarInfo(n)
            ti.size = len(d)
            tf.addfile(ti, io.BytesIO(d))
    return bio.getvalue()


def _quiet_main(argv):
    import contextlib
    cwd = os.getcwd()
    try:
        with contextlib.redirect_stdout(open(os.devnull, "w")):
            return main(argv)
    finally:
        os.chdir(cwd)


def _git_self_test(t, expect):
    """Repo modes on a throwaway git repo: non-ASCII and newline names, and a clone with no origin/main."""
    repo = os.path.join(t, "repo")
    os.makedirs(os.path.join(repo, "t"))
    env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", HOME=t)

    def g(*a):
        subprocess.run(["git", "-C", repo, *a], check=True, capture_output=True, env=env)

    g("init", "-q")
    g("config", "user.email", "selftest@example.invalid")
    g("config", "user.name", "selftest")
    with open(os.path.join(repo, "t", "ok.md"), "wb") as f:
        f.write(b"hello\n")
    g("add", "-A")
    g("commit", "-q", "-m", "clean")
    cwd = os.getcwd()
    os.chdir(repo)
    try:
        expect("git --all passes a clean repo", _quiet_main(["--all"]) == 0)
        for name in ("caf\u00e9.dat", "new\nline.dat"):
            p = os.path.join(repo, "t", name)
            with open(p, "wb") as f:
                f.write(b"XBEH" + b"\0" * 16)
            g("add", "-A")
            g("commit", "-q", "-m", "x")
            expect("git --all blocks %r" % name, _quiet_main(["--all"]) == 1)
            expect("default mode without origin/main blocks %r" % name, _quiet_main([]) == 1)
            g("rm", "-q", os.path.join("t", name))
            g("commit", "-q", "-m", "rm")
    finally:
        os.chdir(cwd)


def _quiet(rel, cfg, root):
    import contextlib
    with contextlib.redirect_stdout(open(os.devnull, "w")):
        return run([rel], cfg, root)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
