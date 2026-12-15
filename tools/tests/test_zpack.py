"""zpack container (ADR 0020): format, writer, reader, corruption handling, package integration. Synthetic data only.

Format tests run with a stand-in codec (zlib wrapped as a "frame"), so they need no zstd; the real-codec tests run
with whichever zstd backend this machine has (Python 3.14 standard library, zstandard, or the zstd tool) and are
skipped when there is none.
"""
import contextlib
import hashlib
import io
import json
import os
import random
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import package, zpack  # noqa: E402
from tests.test_package import fake_nro  # noqa: E402

BS = 1 << zpack.DEFAULT_SHIFT


class ZlibBackend(zpack.Backend):
    """Stand-in codec for format tests (the container does not care which bytes a frame holds)."""
    name = "zlib-test"

    def compress(self, data, level):
        return zlib.compress(data, 9)

    def decompress(self, frame, size):
        return zlib.decompress(frame)


def synthetic(n, kind, seed=1):
    r = random.Random(seed)
    if kind == "zero":
        return b"\0" * n
    if kind == "random":
        return r.randbytes(n)   # Python 3.9+
    # "text": compressible but not trivial
    words = [b"alpha", b"beta", b"gamma", b"delta", b"epsilon", b"zeta", b"eta", b"theta"]
    out = bytearray()
    while len(out) < n:
        out += r.choice(words) + b" " + str(r.randint(0, 999)).encode() + b"\n"
    return bytes(out[:n])


class Base(unittest.TestCase):
    backend = ZlibBackend()

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-zpack-")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def roundtrip(self, data, name="f.bin"):
        src = os.path.join(self.tmp, name)
        dst = src + ".z"
        with open(src, "wb") as fh:
            fh.write(data)
        orig, stored = zpack.pack_file(src, dst, self.backend)
        self.assertEqual(orig, len(data))
        self.assertEqual(stored, os.path.getsize(dst))
        with zpack.Reader(dst, self.backend) as r:
            self.assertEqual(r.size, len(data))
            self.assertEqual(r.read(0, len(data) + 10), data)
        self.assertEqual(zpack.verify_file(dst, self.backend, src), hashlib.sha256(data).hexdigest())
        return dst


class Format(Base):
    def test_sizes(self):
        for n in (0, 1, 4095, BS - 1, BS, BS + 1, 3 * BS + 77):
            with self.subTest(n=n):
                self.roundtrip(synthetic(n, "text", n), "f%d" % n)

    def test_header_fields(self):
        data = synthetic(2 * BS + 5, "text")
        dst = self.roundtrip(data)
        with open(dst, "rb") as fh:
            head = fh.read(zpack.HEADER_SIZE)
        magic, ver, hsize, codec, shift, flags, count, size, data_off = struct.unpack_from("<4sHHBBHIQQ", head)
        self.assertEqual((magic, ver, hsize, codec, shift, flags), (b"NGBZ", 1, 96, 1, 17, 0))
        self.assertEqual((count, size, data_off), (3, len(data), 96 + 16 * 3))
        self.assertEqual(head[32:64], hashlib.sha256(data).digest())
        self.assertEqual(head[68:92], b"\0" * 24)

    def test_incompressible_blocks_are_raw(self):
        data = synthetic(BS, "random") + synthetic(BS, "zero") + synthetic(1000, "random", 2)
        dst = self.roundtrip(data)
        with zpack.Reader(dst, self.backend) as r:
            flags = [bool(w & zpack.RAW_FLAG) for _, w, _ in r.h.table]
        self.assertEqual(flags, [True, False, True])

    def test_duplicate_blocks_stored_once(self):
        a, b = synthetic(BS, "random", 7), synthetic(BS, "text", 8)
        dst = self.roundtrip(a + b + a + a + b)
        with zpack.Reader(dst, self.backend) as r:
            offs = [o for o, _, _ in r.h.table]
        self.assertEqual(offs[0], offs[2])
        self.assertEqual(offs[0], offs[3])
        self.assertEqual(offs[1], offs[4])
        self.assertLess(os.path.getsize(dst), 2 * BS + 2048)

    def test_random_access(self):
        data = synthetic(5 * BS + 1234, "text", 3)
        dst = self.roundtrip(data)
        r0 = random.Random(5)
        with zpack.Reader(dst, self.backend) as r:
            for _ in range(200):
                off = r0.randrange(0, len(data) + 50)
                n = r0.choice((1, 17, 4096, BS, BS + 1, 3 * BS))
                self.assertEqual(r.read(off, n), data[off:off + n])

    def test_unpack(self):
        data = synthetic(2 * BS + 3, "text")
        dst = self.roundtrip(data)
        out = dst + ".out"
        self.assertEqual(zpack.unpack_file(dst, out, self.backend), len(data))
        with open(out, "rb") as fh:
            self.assertEqual(fh.read(), data)


class Corruption(Base):
    def make(self):
        self.data = synthetic(3 * BS + 100, "text", 11)
        self.dst = self.roundtrip(self.data)
        with open(self.dst, "rb") as fh:
            self.blob = bytearray(fh.read())

    def reject(self, blob, what):
        with open(self.dst, "wb") as fh:
            fh.write(blob)
        with self.assertRaises(zpack.ZpackError, msg=what):
            with zpack.Reader(self.dst, self.backend) as r:
                r.read(0, len(self.data))

    def test_each_failure_is_loud(self):
        self.make()
        b = self.blob
        cases = {
            "magic": lambda x: x.__setitem__(0, ord("X")),
            "header crc": lambda x: x.__setitem__(20, x[20] ^ 1),
            "table crc": lambda x: x.__setitem__(zpack.HEADER_SIZE + 3, x[zpack.HEADER_SIZE + 3] ^ 1),
            "payload": lambda x: x.__setitem__(len(x) - 10, x[len(x) - 10] ^ 0x55),
        }
        for what, mut in cases.items():
            with self.subTest(what=what):
                x = bytearray(b)
                mut(x)
                self.reject(x, what)
        for cut in (10, zpack.HEADER_SIZE + 5, len(b) - 1):
            with self.subTest(truncated=cut):
                self.reject(b[:cut], "truncated at %d" % cut)

    def test_resealed_bad_fields_rejected(self):
        """A header with valid CRCs but impossible fields is still refused (no read past the end)."""
        self.make()

        def reseal(x):
            x[92:96] = struct.pack("<I", zpack.crc32(bytes(x[:92])))
            return x

        def bad_entry(x, off, word):
            t = zpack.HEADER_SIZE
            x[t:t + 12] = struct.pack("<QI", off, word)
            tbl = bytes(x[t:t + 16 * 4])
            x[64:68] = struct.pack("<I", zpack.crc32(tbl))
            return reseal(x)

        for what, mut in {
            "version": lambda x: reseal(x.__setitem__(4, 2) or x),
            "shift": lambda x: reseal(x.__setitem__(9, 30) or x),
            "count": lambda x: reseal(x.__setitem__(12, 9) or x),
            "entry past end": lambda x: bad_entry(x, len(x) - 4, 100),
            "entry in header": lambda x: bad_entry(x, 0, 100),
            "raw with wrong length": lambda x: bad_entry(x, zpack.HEADER_SIZE + 64, zpack.RAW_FLAG | 5),
        }.items():
            with self.subTest(what=what):
                self.reject(mut(bytearray(self.blob)), what)


@unittest.skipIf(zpack.find_backend() is None, "no zstd backend on this machine")
class RealZstd(Base):
    def setUp(self):
        super().setUp()
        self.backend = zpack.find_backend()

    def test_roundtrip_mixed(self):
        data = synthetic(BS + 7, "text") + synthetic(BS, "random", 4) + synthetic(BS // 2, "zero")
        dst = self.roundtrip(data)
        with zpack.Reader(dst, self.backend) as r:
            flags = [bool(w & zpack.RAW_FLAG) for _, w, _ in r.h.table]
        self.assertEqual(flags, [False, True, False])
        self.assertLess(os.path.getsize(dst), len(data))

    def test_frames_are_standalone_zstd(self):
        data = synthetic(BS, "text")
        dst = self.roundtrip(data)
        with zpack.Reader(dst, self.backend) as r:
            off, word, _ = r.h.table[0]
            frame = r._pread(off, word & zpack.LEN_MASK)
        self.assertEqual(frame[:4], b"\x28\xb5\x2f\xfd")   # zstd frame magic


class PackageCompress(Base):
    def test_assemble_compress(self):
        work = os.path.join(self.tmp, "work")
        fake_nro(os.path.join(work, "build", "ngb-switch.nro"))
        g = os.path.join(work, "game_files")
        os.makedirs(os.path.join(g, "media"))
        files = {"default.xbe": synthetic(3000, "text"), "media/a.bin": synthetic(2 * BS + 9, "text", 2),
                 "media/empty": b""}
        for rel, data in files.items():
            with open(os.path.join(g, rel), "wb") as fh:
                fh.write(data)
        orig = zpack.find_backend
        zpack.find_backend = lambda which=None: self.backend   # stand-in codec: no zstd needed here
        try:
            rep = package.assemble(work, game_mode="compress", cache_dir=os.path.join(self.tmp, "cache"))
        finally:
            zpack.find_backend = orig
        game = os.path.join(work, "dist", "sd", "switch", "ngb-switch", "game")
        for rel, data in files.items():
            p = os.path.join(game, rel)
            self.assertTrue(zpack.is_container(p))
            with zpack.Reader(p, self.backend) as r:
                self.assertEqual(r.read(0, len(data)), data)
        with open(os.path.join(work, "dist", "MANIFEST.json")) as fh:
            m = json.load(fh)
        self.assertEqual(m["game_files"], "compress")
        self.assertEqual(m["game_compression"]["files"], 3)
        self.assertEqual(m["game_compression"]["original_bytes"], sum(len(d) for d in files.values()))
        self.assertEqual(rep.files, 4)

    def test_bad_mode(self):
        with self.assertRaises(package.PackageError):
            package.assemble(self.tmp, game_mode="squash")

    def test_venv_offline_message(self):
        with self.assertRaises(zpack.ZpackError) as cm:
            zpack.ensure_venv(os.path.join(self.tmp, "cache"), offline=True)
        self.assertIn("offline", str(cm.exception))

    def test_requirements_hash_locked(self):
        with open(zpack.REQUIREMENTS_FILE) as fh:
            body = fh.read()
        self.assertIn("zstandard==0.25.0", body)
        self.assertGreater(body.count("--hash=sha256:"), 10)

    def test_cli_main(self):
        if zpack.find_backend() is None:
            self.skipTest("no zstd backend")
        src = os.path.join(self.tmp, "in")
        os.makedirs(src)
        with open(os.path.join(src, "x"), "wb") as fh:
            fh.write(synthetic(BS + 1, "text"))
        out = io.StringIO()
        here = os.getcwd()
        os.chdir(self.tmp)
        try:
            with contextlib.redirect_stdout(out):
                self.assertEqual(zpack.main(["pack-tree", "in", "out", "--json", "--level", "3"]), 0)
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(zpack.main(["verify", "../escape"]), 1)   # outside the current folder: refused
        finally:
            os.chdir(here)
        r = json.loads(out.getvalue())
        self.assertEqual((r["files"], r["original_bytes"]), (1, BS + 1))

    def test_confined(self):
        self.assertEqual(zpack.confined("a/b", self.tmp), os.path.join(os.path.realpath(self.tmp), "a", "b"))
        for bad in ("../x", "/etc/passwd", "a/../../x", "a\0b"):
            with self.assertRaises(zpack.ZpackError):
                zpack.confined(bad, self.tmp)


if __name__ == "__main__":
    unittest.main()
