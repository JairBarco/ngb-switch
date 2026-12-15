import contextlib
import io
import os
import shutil
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import cli, inputs, xiso  # noqa: E402
from tests import synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402


def flatten(tree, prefix=""):
    out = {}
    for k, v in tree.items():
        p = prefix + k
        if isinstance(v, dict):
            out[p + "/"] = None
            out.update(flatten(v, p + "/"))
        else:
            out[p] = v
    return out


class XisoBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-xiso-")
        self.xbe = sxbe.build()
        self.tree = sx.sample_tree(self.xbe)
        self.iso = self.write("game.iso", sx.build(self.tree))

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def write(self, name, data, offset=0):
        p = os.path.join(self.tmp, name)
        with open(p, "wb") as fh:
            if offset:
                fh.seek(offset)
            fh.write(data)
        return p


class Read(XisoBase):
    def test_image_is_small(self):
        self.assertLess(os.path.getsize(self.iso), 128 * 1024)

    def test_tree_matches(self):
        with xiso.Image(self.iso) as img:
            self.assertEqual(img.volume.partition_offset, 0)
            got = {}
            for e in img.walk():
                got[e.path + ("/" if e.is_dir else "")] = None if e.is_dir else img.read_file(e)
        self.assertEqual(got, flatten(self.tree))

    def test_find_is_case_insensitive_and_reads_xbe(self):
        with xiso.Image(self.iso) as img:
            self.assertEqual(img.read_file(img.find("DEFAULT.XBE")), self.xbe)
            self.assertEqual(img.find("Media\\Deep/LEVEL3/note.bin").size, 2304)
            self.assertIsNone(img.find("missing.txt"))
            self.assertTrue(img.find("empty").is_dir)
            self.assertEqual(img.find("empty").children, [])
            with self.assertRaises(xiso.XisoError):
                img.read_file(img.find("media"))
            with self.assertRaises(xiso.XisoError):
                img.read_file(img.find("default.xbe"), max_bytes=10)

    def test_totals(self):
        with xiso.Image(self.iso) as img:
            files, dirs, nbytes = img.totals()
        flat = flatten(self.tree)
        self.assertEqual(files, sum(v is not None for v in flat.values()))
        self.assertEqual(dirs, sum(v is None for v in flat.values()))
        self.assertEqual(nbytes, sum(len(v) for v in flat.values() if v is not None))

    def test_full_disc_offset(self):
        # XGD1 full-disc layout: the game partition starts at 0x18300000. Sparse file, so it costs little disk.
        p = self.write("full.iso", sx.build(self.tree), offset=0x18300000)
        with xiso.Image(p) as img:
            self.assertEqual(img.volume.partition_offset, 0x18300000)
            self.assertEqual(img.read_file(img.find("default.xbe")), self.xbe)

    def test_extract(self):
        dest = os.path.join(self.tmp, "out")
        counts = xiso.extract(self.iso, dest)
        for rel, data in flatten(self.tree).items():
            p = os.path.join(dest, *rel.rstrip("/").split("/"))
            if data is None:
                self.assertTrue(os.path.isdir(p), rel)
            else:
                with open(p, "rb") as fh:
                    self.assertEqual(fh.read(), data, rel)
        self.assertEqual(counts["files"], sum(v is not None for v in flatten(self.tree).values()))
        self.assertFalse([f for f in os.listdir(dest) if f.endswith(".part")])

    def test_copy_tree(self):
        src = os.path.join(self.tmp, "src")
        xiso.extract(self.iso, src)
        counts = xiso.copy_tree(src, os.path.join(self.tmp, "copy"))
        self.assertEqual(counts["files"], sum(v is not None for v in flatten(self.tree).values()))


class Hostile(XisoBase):
    def image(self, tree=None):
        return bytearray(sx.build(tree if tree is not None else {"a.txt": b"x", "b.txt": b"y", "c.txt": b"z"}))

    def root_table(self, img):
        sec, size = struct.unpack_from("<II", img, 32 * 2048 + 20)
        return sec * 2048, size

    def test_not_an_image(self):
        p = self.write("zero.iso", b"\0" * 70000)
        with self.assertRaises(xiso.XisoError):
            xiso.Image(p)
        self.assertFalse(xiso.is_xiso(p))
        self.assertFalse(xiso.is_xiso(os.path.join(self.tmp, "missing.iso")))

    def test_missing_trailing_magic(self):
        img = self.image()
        img[32 * 2048 + 0x7EC] = 0
        with self.assertRaisesRegex(xiso.XisoError, "trailing"):
            xiso.Image(self.write("t.iso", bytes(img)))

    def test_loop_is_detected(self):
        img = bytearray(sx.build({"a.txt": b"x", "b.txt": b"y"}))
        off, _ = self.root_table(img)
        left, right = struct.unpack_from("<HH", img, off)
        child = (left or right) * 4
        self.assertGreater(child, 0)
        struct.pack_into("<HH", img, off + child, 0, child // 4)   # child.right -> child itself
        with self.assertRaisesRegex(xiso.XisoError, "loop"):
            xiso.Image(self.write("loop.iso", bytes(img)))

    def test_unsafe_name(self):
        img = self.image({"ab": b"x"})
        off, _ = self.root_table(img)
        img[off + 14:off + 16] = b".."
        with self.assertRaisesRegex(xiso.XisoError, "unsafe"):
            xiso.Image(self.write("dots.iso", bytes(img)))
        img[off + 14:off + 16] = b"a/"
        with self.assertRaisesRegex(xiso.XisoError, "unsafe"):
            xiso.Image(self.write("slash.iso", bytes(img)))

    def test_file_past_end(self):
        img = self.image({"a.bin": b"x"})
        off, _ = self.root_table(img)
        struct.pack_into("<I", img, off + 8, 1 << 30)
        with self.assertRaisesRegex(xiso.XisoError, "past the end"):
            xiso.Image(self.write("big.iso", bytes(img)))

    def test_directory_loop(self):
        img = self.image({"d": {"x": b"1"}})
        off, _ = self.root_table(img)
        root_sec = off // 2048
        struct.pack_into("<I", img, off + 4, root_sec)    # folder "d" points at the root table
        with self.assertRaisesRegex(xiso.XisoError, "loop"):
            xiso.Image(self.write("dirloop.iso", bytes(img)))

    def test_truncated(self):
        img = bytes(self.image())
        p = self.write("short.iso", img[:32 * 2048 + 2048])
        with self.assertRaises(xiso.XisoError):
            xiso.Image(p)

    def test_bad_name_length(self):
        img = self.image({"a": b"1"})
        off, size = self.root_table(img)
        img[off + 13] = 0
        with self.assertRaisesRegex(xiso.XisoError, "name length"):
            xiso.Image(self.write("nl.iso", bytes(img)))


    def entry_offsets(self, img):
        """Byte offset of each root entry, by name (the synthetic tables are small and contiguous)."""
        off, size = self.root_table(img)
        out, pos = {}, off
        while pos + 14 <= off + size and img[pos:pos + 2] != b"\xff\xff":
            nlen = img[pos + 13]
            out[bytes(img[pos + 14:pos + 14 + nlen]).decode("latin-1")] = pos
            pos += (14 + nlen + 3) & ~3
        return out

    def test_shared_directory_table(self):
        img = self.image({"d1": {"x": b"1"}, "d2": {"y": b"2"}})
        ents = self.entry_offsets(img)
        sec = struct.unpack_from("<I", img, ents["d1"] + 4)[0]
        struct.pack_into("<I", img, ents["d2"] + 4, sec)    # both folders now read the same table
        with self.assertRaisesRegex(xiso.XisoError, "shared"):
            xiso.Image(self.write("shared.iso", bytes(img)))

    def test_overlapping_files_refused_before_extract(self):
        img = self.image({"a.bin": b"1", "b.bin": b"2", "c.bin": b"3"})
        for pos in self.entry_offsets(img).values():
            struct.pack_into("<II", img, pos + 4, 0, len(img))    # every file claims the whole image
        p = self.write("bomb.iso", bytes(img))
        with xiso.Image(p) as im:                                  # listing still works
            self.assertEqual(im.totals()[2], 3 * len(img))
        out = os.path.join(self.tmp, "out")
        with self.assertRaisesRegex(xiso.XisoError, "overlapping"):
            xiso.extract(p, out)
        self.assertEqual(os.listdir(out), [])

class Cli(XisoBase):
    def test_list_and_extract(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["extract", self.iso, "--list"]), 0)
        self.assertIn("media/deep/level3/note.bin", out.getvalue())
        work = os.path.join(self.tmp, "work")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(cli.main(["extract", self.iso, "--out", work]), 0)
        self.assertTrue(os.path.isfile(os.path.join(work, "game_files", "default.xbe")))

    def test_extract_refuses_repo(self):
        from ngbtool import paths
        with contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(cli.main(["extract", self.iso, "--out", os.path.join(paths.REPO_ROOT, "x")]), 5)
        self.assertIn("inside the ngb-switch repository", err.getvalue())
        self.assertFalse(os.path.exists(os.path.join(paths.REPO_ROOT, "x")))

    def test_xbe_info_reads_from_image(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["xbe-info", self.iso]), 0)
        self.assertIn("4E470001", out.getvalue())

    def test_list_folder(self):
        d = os.path.join(self.tmp, "folder")
        os.makedirs(os.path.join(d, "media"))
        with open(os.path.join(d, "default.xbe"), "wb") as fh:
            fh.write(self.xbe)
        with open(os.path.join(d, "media", "a.txt"), "wb") as fh:
            fh.write(b"abc")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["extract", d, "--list"]), 0)
        self.assertIn("default.xbe", out.getvalue())
        self.assertIn("media/a.txt", out.getvalue())
        self.assertIn("2 files, 1 folders, %d bytes" % (len(self.xbe) + 3), out.getvalue())

if __name__ == "__main__":
    unittest.main()
