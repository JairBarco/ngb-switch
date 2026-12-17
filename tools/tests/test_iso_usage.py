"""The "ISO usage pass": every input layout a player may hold, through verify-input, xbe-info, extract --list and
build --dry-run, plus the damaged and truncated cases they must explain.

Synthetic data only: the images are built by synthetic_xiso.py around the synthetic XBE of synthetic_xbe.py, and
written to a temporary folder (full-disc layouts as sparse files, so they cost a few kilobytes of real disk).
"""
import contextlib
import hashlib
import io
import json
import os
import shutil
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, cli, inputs, known_hashes as kh, xiso  # noqa: E402
from tests import synthetic_toolkit as tk, synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402

XGD1 = 0x18300000
HEADER = ("| Region | Title ID | Version | Disc | File | Size (bytes) | SHA-256 | Sections SHA-256 | Source | Notes |\n"
          "|---|---|---|---|---|---|---|---|---|---|\n")
EMPTY_ROW = "| NTSC-U | TODO | v1 | 1 | default.xbe | TODO | TODO | TODO | - | - |\n"


def entry_offset(img: bytes, name: bytes) -> int:
    """Byte offset of the directory entry for `name` (synthetic images have unique names)."""
    i = img.find(bytes([len(name)]) + name)
    assert i > 0, name
    return i - 13


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-iso-usage-")
        self.xbe = sxbe.build()
        self.image = sx.build(sx.sample_tree(self.xbe))
        self.hashes = self.write("hashes.md", (HEADER + EMPTY_ROW).encode())

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def write(self, rel, data, offset=0):
        p = os.path.join(self.tmp, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as fh:
            if offset:
                fh.seek(offset)     # sparse: the gap costs no disk
            fh.write(data)
        return p

    def cli(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = cli.main(list(argv))
        return code, out.getvalue() + err.getvalue()

    # every layout the user guide promises, keyed by a short name
    def layouts(self):
        L = {}
        L["trimmed"] = self.write("trimmed/NGB.iso", self.image)
        L["full-disc"] = self.write("full/NGB.iso", self.image, offset=XGD1)
        L["xiso-ext-upper"] = self.write("upper/NGB.XISO", self.image)
        self.write("extracted/default.xbe", self.xbe)
        self.write("extracted/media/intro.txt", b"synthetic\n")
        L["folder"] = os.path.join(self.tmp, "extracted")
        self.write("holder/NGB.iso", self.image)
        L["folder-with-iso"] = os.path.join(self.tmp, "holder")
        # A Windows-written cue: byte-order mark, CRLF, a backslash path, and letter case that differs from disk.
        self.write("cue/ngb.bin", self.image)
        L["cue"] = self.write("cue/NGB.cue", b'\xef\xbb\xbfFILE "C:\\dumps\\NGB.BIN" BINARY\r\n'
                                             b'  TRACK 01 MODE1/2048\r\n    INDEX 01 00:00:00\r\n')
        self.write("cuefold/NGB.bin", self.image)
        self.write("cuefold/NGB.cue", b"FILE NGB.bin BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n")
        L["folder-with-cue"] = os.path.join(self.tmp, "cuefold")
        return L


class EveryLayout(Base):
    def test_verify_input(self):
        sha = hashlib.sha256(self.xbe).hexdigest()
        for name, path in self.layouts().items():
            with self.subTest(layout=name):
                code, text = self.cli("verify-input", path, "--hashes", self.hashes)
                self.assertEqual(code, kh.UNVERIFIABLE, text)
                self.assertIn("4E470001", text)
                self.assertIn(sha, text)
                code, text = self.cli("verify-input", path, "--hashes", self.hashes, "--json")
                doc = json.loads(text)
                self.assertEqual((doc["sha256"], doc["size"]), (sha, len(self.xbe)))
                self.assertEqual(doc["source"], "xbe" if name == "folder" else "image")
                self.assertEqual(self.cli("verify-input", path, "--hashes", self.hashes, "--accept-unknown")[0], 0)

    def test_xbe_info(self):
        for name, path in self.layouts().items():
            with self.subTest(layout=name):
                code, text = self.cli("xbe-info", path)
                self.assertEqual(code, 0, text)
                self.assertIn("4E470001", text)
                self.assertIn("kernel    3 ordinal import(s)", text)

    def test_extract_list(self):
        for name, path in self.layouts().items():
            with self.subTest(layout=name):
                code, text = self.cli("extract", path, "--list")
                self.assertEqual(code, 0, text)
                self.assertIn("default.xbe", text)
                if name == "full-disc":
                    self.assertIn("full disc image (XGD1), partition at 0x18300000", text)
                elif name not in ("folder",):
                    self.assertIn("partition at 0x0", text)
                    self.assertIn("media/deep/level3/note.bin", text)

    def test_build_dry_run(self):
        out = os.path.join(self.tmp, "work")
        for name, path in self.layouts().items():
            with self.subTest(layout=name):
                code, text = self.cli("build", "--input", path, "--out", out, "--dry-run")
                self.assertEqual(code, 0, text)
                self.assertFalse(os.path.exists(out))
                self.assertIn("switch-build", text)
                if name == "folder":
                    self.assertIn("extracted disc folder", text)
                else:
                    self.assertIn("default.xbe %d bytes" % len(self.xbe), text)
                if name == "full-disc":
                    self.assertIn("XGD1", text)
                if name in ("cue", "folder-with-cue"):
                    self.assertIn("image file", text)


class RealRun(Base):
    """`ngb build` (not a dry run) on the full-disc and .cue layouts reaches switch-build (not wired yet) with the disc files
    unpacked, exactly like the trimmed image in test_build.py."""

    def run_build(self, path):
        archive = os.path.join(self.tmp, tk.archive_name())
        sha = tk.build_tarball(archive, extra=tk.fake_toolkit_members())
        lock = tk.write_lock(os.path.join(self.tmp, "recompiler.lock"), tk.lock_doc(archive, sha))
        out = os.path.join(self.tmp, "work-" + os.path.basename(os.path.dirname(path)))
        opts = build.Options(input=path, out=out, hashes=self.hashes, lock=lock, cache=os.path.join(self.tmp, "c"),
                             annotations_root=os.path.join(self.tmp, "ann"), allow_no_annotations=True, accept_unknown=True,
                             env={"NGB_LOCAL": os.path.join(self.tmp, "local"), "NGB_TOOLKIT_PYTHON": sys.executable, "NGB_SWITCH_TOOLCHAIN": "wrapper",
                                  "PATH": os.environ.get("PATH", "")})
        buf = io.StringIO()
        code = build.run(opts, out=buf)
        return code, buf.getvalue(), out

    def test_full_disc_and_cue_reach_switch_build(self):
        L = self.layouts()
        for name in ("full-disc", "cue"):
            with self.subTest(layout=name):
                code, text, out = self.run_build(L[name])
                self.assertEqual(code, build.EXIT_TOOLCHAIN, text)
                with open(os.path.join(out, "game_files", "default.xbe"), "rb") as fh:
                    self.assertEqual(fh.read(), self.xbe)
                with open(os.path.join(out, "game_files", "media", "deep", "level3", "note.bin"), "rb") as fh:
                    self.assertEqual(fh.read(), bytes(range(256)) * 9)


class Failures(Base):
    def test_dry_run_checks_the_input(self):
        out = os.path.join(self.tmp, "work")
        code, text = self.cli("build", "--input", os.path.join(self.tmp, "nope.iso"), "--out", out, "--dry-run")
        self.assertEqual(code, build.EXIT_FAILED)
        self.assertIn("input not usable", text)
        self.assertIn("does not exist", text)
        noxbe = self.write("noxbe.iso", sx.build({"readme.txt": b"hi"}))
        code, text = self.cli("build", "--input", noxbe, "--out", out, "--dry-run")
        self.assertEqual(code, build.EXIT_FAILED)
        self.assertIn("no default.xbe", text)
        self.assertFalse(os.path.exists(out))

    def test_full_disc_image_cut_before_the_game_partition(self):
        # 0x10000000 bytes: past the start of where a full disc has data, short of the XGD1 game partition.
        p = self.write("cut/NGB.iso", b"\0", offset=0x10000000 - 1)
        for argv in (["xbe-info", p], ["extract", p, "--list"]):
            code, text = self.cli(*argv)
            self.assertEqual(code, 2)
            self.assertIn("ends before byte 0x18300000", text)
            self.assertIn("truncated", text)
        code, text = self.cli("verify-input", p, "--hashes", self.hashes)
        self.assertEqual(code, kh.ERROR)
        self.assertIn("truncated", text)

    def test_trimmed_image_cut_short(self):
        img = self.image[:len(self.image) - 3000]        # the tail (here the root directory table) is gone
        p = self.write("short/NGB.iso", img)
        code, text = self.cli("extract", p, "--list")
        self.assertEqual(code, 2)
        self.assertIn("is outside the image", text)
        self.assertIn("truncated", text)
        # A file whose data would end past the image (its tables intact) says the same.
        big = bytearray(sx.build({"default.xbe": self.xbe, "zz_last.bin": b"\x01" * 9000}))
        struct.pack_into("<I", big, entry_offset(big, b"zz_last.bin") + 8, len(big) * 2)
        code, text = self.cli("xbe-info", self.write("short2/NGB.iso", bytes(big)))
        self.assertEqual(code, 2)
        self.assertIn("runs past the end of the image", text)
        self.assertIn("truncated", text)
        self.assertIn("not a whole number of 2048-byte sectors", inputs_error(self.write("odd.iso", b"\0" * 5000)))
        self.assertIn("ends before byte 0x10800", inputs_error(self.write("head.iso", self.image[:0x10000])))

    def test_verify_explains_a_non_image(self):
        p = self.write("junk.iso", b"\0" * 4096)
        code, text = self.cli("verify-input", p, "--hashes", self.hashes)
        self.assertIn("not an Xbox executable", text)
        self.assertIn("not a readable Xbox disc image either", text)
        self.assertIn("--accept-unknown does not apply", text)

    def test_verify_folder_and_cue_errors_are_errors(self):
        os.mkdir(os.path.join(self.tmp, "empty"))
        code, text = self.cli("verify-input", os.path.join(self.tmp, "empty"), "--hashes", self.hashes)
        self.assertEqual(code, kh.ERROR)
        self.assertIn("no default.xbe directly inside", text)
        self.write("bad/x.bin", b"\0" * 4096)
        cue = self.write("bad/x.cue", b'FILE "x.bin" BINARY\n  TRACK 01 MODE1/2048\n')
        code, text = self.cli("verify-input", cue, "--hashes", self.hashes)
        self.assertEqual(code, kh.ERROR)
        self.assertIn("is not a plain Xbox disc image", text)

    def test_cue_file_type(self):
        self.write("w/a.wav", b"\0")
        cue = self.write("w/a.cue", b'FILE "a.wav" WAVE\n  TRACK 01 AUDIO\n')
        with self.assertRaisesRegex(inputs.InputError, "only BINARY"):
            inputs.classify(cue)


def inputs_error(path):
    try:
        inputs.classify(path)
    except inputs.InputError as e:
        return str(e)
    raise AssertionError("no error for %s" % path)


class ReaderEdgeCases(Base):
    def test_zero_length_file_with_any_sector(self):
        # Trimming tools may leave any sector number in a zero-length file's entry; it has no data to bound-check.
        img = bytearray(sx.build({"default.xbe": self.xbe, "zero.dat": b""}))
        struct.pack_into("<I", img, entry_offset(img, b"zero.dat") + 4, 0x7FFFFF)
        p = self.write("z.iso", bytes(img))
        with xiso.Image(p) as im:
            e = im.find("zero.dat")
            self.assertEqual(im.read_file(e), b"")
        dest = os.path.join(self.tmp, "zx")
        self.assertEqual(xiso.extract(p, dest)["files"], 2)
        self.assertEqual(os.path.getsize(os.path.join(dest, "zero.dat")), 0)

    def test_empty_folders_may_share_one_table(self):
        img = bytearray(sx.build({"default.xbe": self.xbe, "emptya": {}, "emptyb": {}}))
        a, b = entry_offset(img, b"emptya"), entry_offset(img, b"emptyb")
        sec_a = struct.unpack_from("<I", img, a + 4)[0]
        struct.pack_into("<I", img, b + 4, sec_a)
        p = self.write("shared-empty.iso", bytes(img))
        with xiso.Image(p) as im:
            self.assertEqual(sorted(e.path for e in im.walk()), ["default.xbe", "emptya", "emptyb"])


class FounderLayout(Base):
    """The exact paths of the user guide: ~/ngb-local/disc/NGB.iso and ~/ngb-local/build (under a fake home)."""

    def test_guide_commands(self):
        local = os.path.join(self.tmp, "home", "ngb-local")
        iso = self.write(os.path.join("home", "ngb-local", "disc", "NGB.iso"), self.image, offset=XGD1)
        self.assertEqual(inputs.classify(iso).detail, "full disc image (XGD1)")
        self.assertEqual(self.cli("verify-input", iso, "--hashes", self.hashes)[0], kh.UNVERIFIABLE)
        self.assertEqual(self.cli("verify-input", iso, "--hashes", self.hashes, "--accept-unknown")[0], 0)
        self.assertEqual(self.cli("xbe-info", iso)[0], 0)
        self.assertEqual(self.cli("extract", iso, "--list")[0], 0)
        code, text = self.cli("build", "--input", iso, "--out", os.path.join(local, "build"), "--dry-run")
        self.assertEqual(code, 0, text)
        self.assertFalse(os.path.exists(os.path.join(local, "build")))


if __name__ == "__main__":
    unittest.main()
