"""zpack v2 reference blocks (ADR 0034): acceptance skeletons. Synthetic data only.

PENDING: every class below is skipped until the implementation steps of ADR 0034 ("Implementation plan") land. The
implementer removes the skip of a class in the same PR as the step it names, and the test must then pass unchanged
unless the ADR is amended. The API used here is the one the ADR fixes:

    zpack.pack_tree(src, dst, backend, level, jobs=..., shift=..., keep_raw=..., version=2) -> stats dict with
        "ref_blocks", "dup_blocks", "base_files"
    zpack.pack_file(...)                                     stays v1 (one file cannot reference another)
    zpack.Reader(path, backend, root=<game root>)           resolves base files below `root`
    zpack.read_header(path).version / .bases / .table       table rows: (offset, stored, crc, kind, span, slot, block)
    zpack.verify_file(container, backend, original=None, root=None)
    Backend.compress(data, level, prefix=None) / Backend.decompress(frame, size, prefix=None)
"""
import hashlib
import os
import random
import shutil
import struct
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import zpack  # noqa: E402

PENDING = "pending: ADR 0034 implementation step %d"
SHIFT = 15                      # 32 KiB blocks keep the synthetic files small; the format allows 12..24
BS = 1 << SHIFT
KIND_RAW, KIND_ZSTD, KIND_REF, KIND_DUP = 0, 1, 2, 3
SELF = 0xFFFF


class ZlibPrefixBackend(zpack.Backend):
    """Stand-in codec: zlib, with the prefix as a zlib preset dictionary (zlib keeps its last 32 KiB, which is the whole
    prefix at SHIFT 15). The container does not care which bytes a frame holds."""
    name = "zlib-prefix-test"

    def compress(self, data, level, prefix=None):
        c = zlib.compressobj(9, zdict=prefix) if prefix else zlib.compressobj(9)
        return c.compress(data) + c.flush()

    def decompress(self, frame, size, prefix=None):
        d = zlib.decompressobj(zdict=prefix) if prefix else zlib.decompressobj()
        return d.decompress(frame) + d.flush()


def packs(seed, n, size=2048):
    r = random.Random(seed)
    return [r.randbytes(size) for _ in range(n)]


def variant_pair(n_blocks=12):
    """A 'movie' and its language variant: the same 'video' packs, different 'audio' packs every 4th pack, so no
    block is identical but every block shares most of its bytes with the same-index base block."""
    video = packs(1, n_blocks * (BS // 2048))
    a1, a2 = packs(2, len(video)), packs(3, len(video))
    base = b"".join(a1[i] if i % 4 == 3 else v for i, v in enumerate(video))
    var = b"".join(a2[i] if i % 4 == 3 else v for i, v in enumerate(video))
    return base, var


class V2Base(unittest.TestCase):
    backend = ZlibPrefixBackend()

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-zpack2-")
        self.src = os.path.join(self.tmp, "src")
        self.dst = os.path.join(self.tmp, "dst")
        os.makedirs(self.src)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def put(self, rel, data):
        p = os.path.join(self.src, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as fh:
            fh.write(data)

    def pack(self, version=2, jobs=2, keep_raw=()):
        return zpack.pack_tree(self.src, self.dst, self.backend, 9, jobs=jobs, shift=SHIFT, keep_raw=keep_raw,
                               version=version)

    def assert_roundtrip(self):
        for dp, _, fn in os.walk(self.src):
            for f in fn:
                rel = os.path.relpath(os.path.join(dp, f), self.src)
                with open(os.path.join(dp, f), "rb") as fh:
                    want = hashlib.sha256(fh.read()).hexdigest()
                got = zpack.verify_file(os.path.join(self.dst, rel), self.backend, root=self.dst)
                self.assertEqual(got, want, rel)

    def kinds(self, rel):
        return [row[3] for row in zpack.read_header(os.path.join(self.dst, rel)).table]


@unittest.skip(PENDING % 1)
class Format(V2Base):
    def test_v1_container_still_reads(self):
        self.put("a.bin", os.urandom(3 * BS + 5))
        self.pack(version=1)
        h = zpack.read_header(os.path.join(self.dst, "a.bin"))
        self.assertEqual(h.version, 1)
        self.assert_roundtrip()

    def test_header_v2_fields(self):
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        self.pack()
        with open(os.path.join(self.dst, "movie/b.sfd"), "rb") as fh:
            head = fh.read(96)
        self.assertEqual(head[:4], b"NGBZ")
        self.assertEqual(struct.unpack_from("<H", head, 4)[0], 2)
        self.assertEqual(struct.unpack_from("<H", head, 10)[0] & 1, 1)        # flags bit 0: has references
        self.assertEqual(struct.unpack_from("<H", head, 78)[0], 24)           # block entry size
        self.assertEqual(head[80:92], b"\0" * 12)
        self.assertEqual(zlib.crc32(head[:92]) & 0xFFFFFFFF, struct.unpack_from("<I", head, 92)[0])
        h = zpack.read_header(os.path.join(self.dst, "movie/b.sfd"))
        self.assertEqual([b[0] for b in h.bases], ["movie/a.sfd"])           # path below the game root, '/'-separated

    def test_container_without_references_has_flag_clear(self):
        self.put("a.bin", os.urandom(2 * BS))
        self.pack()
        with open(os.path.join(self.dst, "a.bin"), "rb") as fh:
            head = fh.read(96)
        self.assertEqual(struct.unpack_from("<H", head, 10)[0], 0)
        self.assertEqual(zpack.read_header(os.path.join(self.dst, "a.bin")).bases, [])


@unittest.skip(PENDING % 2)
class Packer(V2Base):
    def test_variant_uses_ref_blocks_and_roundtrips(self):
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        st = self.pack()
        self.assertGreater(st["ref_blocks"], 0)
        self.assertTrue(all(k in (KIND_RAW, KIND_ZSTD) for k in self.kinds("movie/a.sfd")))
        self.assertGreaterEqual(self.kinds("movie/b.sfd").count(KIND_REF), 10)
        self.assertLess(os.path.getsize(os.path.join(self.dst, "movie/b.sfd")), len(var) // 4)
        self.assert_roundtrip()

    def test_cross_file_identical_block_is_dup(self):
        shared = os.urandom(BS)
        self.put("x.afs", os.urandom(BS) + shared)
        self.put("y.afs", shared + os.urandom(BS))
        st = self.pack()
        self.assertEqual(st["dup_blocks"], 1)
        row = zpack.read_header(os.path.join(self.dst, "y.afs")).table[0]
        self.assertEqual((row[1], row[3]), (0, KIND_DUP))                  # no stored bytes
        self.assert_roundtrip()

    def test_dependency_rule_one_level(self):
        # c is a variant of b, b a variant of a: every reference must land on a plain (raw or zstd) block.
        base, var = variant_pair()
        third = bytearray(var)
        for k in range(0, len(third), 2048 * 8):
            third[k:k + 64] = os.urandom(64)
        self.put("m/a.sfd", base)
        self.put("m/b.sfd", var)
        self.put("m/c.sfd", bytes(third))
        self.pack()
        for rel in ("m/a.sfd", "m/b.sfd", "m/c.sfd"):
            h = zpack.read_header(os.path.join(self.dst, rel))
            for off, stored, crc, kind, span, slot, blk in h.table:
                if kind in (KIND_REF, KIND_DUP):
                    target = rel if slot == SELF else h.bases[slot][0]
                    tk = zpack.read_header(os.path.join(self.dst, target)).table[blk][3]
                    self.assertIn(tk, (KIND_RAW, KIND_ZSTD), "%s -> %s:%d" % (rel, target, blk))
        self.assert_roundtrip()

    def test_deterministic_output(self):
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        self.put("z.afs", var[:BS] + os.urandom(BS))
        self.pack(jobs=1)
        first = {f: open(os.path.join(self.dst, f), "rb").read() for f in ("movie/a.sfd", "movie/b.sfd", "z.afs")}
        shutil.rmtree(self.dst)
        self.pack(jobs=4)
        for f, b in first.items():
            with open(os.path.join(self.dst, f), "rb") as fh:
                self.assertEqual(fh.read(), b, f)

    def test_no_gain_falls_back_to_plain(self):
        self.put("a.bin", os.urandom(4 * BS))
        self.put("b.bin", os.urandom(4 * BS))
        st = self.pack()
        self.assertEqual((st["ref_blocks"], st["dup_blocks"]), (0, 0))
        self.assert_roundtrip()

    def test_keep_raw_file_is_never_a_base(self):
        base, var = variant_pair(4)
        self.put("default.xbe", base)
        self.put("b.bin", var)
        self.pack(keep_raw=("default.xbe",))
        self.assertNotIn(KIND_REF, self.kinds("b.bin"))
        self.assertNotIn(KIND_DUP, self.kinds("b.bin"))
        self.assert_roundtrip()

    def test_short_last_block_dup(self):
        tail = os.urandom(BS // 3)
        self.put("p.bin", os.urandom(BS) + tail)        # short last block
        self.put("q.bin", os.urandom(BS) + tail)        # same short last block: a dup of equal length
        self.put("r.bin", tail)                          # one short block, the same bytes: also a dup
        self.pack()
        self.assertEqual(self.kinds("q.bin")[-1], KIND_DUP)
        self.assertEqual(self.kinds("r.bin"), [KIND_DUP])
        self.assert_roundtrip()


@unittest.skip(PENDING % 3)
class Failures(V2Base):
    def setUp(self):
        super().setUp()
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        self.pack()
        self.b = os.path.join(self.dst, "movie/b.sfd")

    def test_missing_base_is_loud(self):
        os.unlink(os.path.join(self.dst, "movie/a.sfd"))
        with self.assertRaisesRegex(zpack.ZpackError, "movie/a.sfd"):
            zpack.verify_file(self.b, self.backend, root=self.dst)

    def test_replaced_base_is_detected(self):
        a = os.path.join(self.dst, "movie/a.sfd")
        shutil.copyfile(self.b, a)                       # a container, but not the one the reference was made against
        with self.assertRaisesRegex(zpack.ZpackError, "base"):
            zpack.verify_file(self.b, self.backend, root=self.dst)

    def test_bad_reference_fields_rejected(self):
        # Each edit is resealed (table, base table and header CRCs recomputed) so the field itself is what fails.
        for field, value in (("slot", 7), ("block", 10 ** 6), ("kind", 9), ("span", 3), ("dup_stored", 5),
                             ("base_path", b"../escape"), ("base_path", b"/abs"), ("base_path", b"movie/b.sfd")):
            with self.subTest(field=field, value=value):
                bad = zpack._test_corrupt_v2(self.b, field, value)    # helper the implementer adds next to the writer
                with self.assertRaises(zpack.ZpackError):
                    zpack.verify_file(bad, self.backend, root=self.dst)

    def test_reference_to_a_reference_rejected(self):
        bad = zpack._test_corrupt_v2(self.b, "point_at_ref", None)
        with self.assertRaisesRegex(zpack.ZpackError, "reference"):
            zpack.verify_file(bad, self.backend, root=self.dst)


@unittest.skip(PENDING % 6)
class PackageVerify(V2Base):
    def test_default_stays_v1_until_switched(self):
        from ngbtool import package
        self.assertEqual(package.ZPACK_DEFAULT_VERSION, 1)

    def test_verify_deep_decodes_v2_and_reports_missing_base(self):
        from ngbtool import pkgverify
        self.assertTrue(hasattr(pkgverify, "verify"))
        # Build a package with --zpack-version 2 (tests/test_package.fake_nro with the v2 marker), run
        # pkgverify.verify(deep=True): no problems; delete a base container: one problem naming the referring file
        # and the missing base; an NRO with only the "NGB-ZPACK-READER v1" marker: one problem (v2 needs the v2 marker).
        self.fail("write with step 6")


if __name__ == "__main__":
    unittest.main()
