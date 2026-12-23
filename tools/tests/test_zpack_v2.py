"""zpack v2 reference blocks (ADR 0034). Synthetic data only. The API under test is the one the ADR fixes:

    zpack.pack_tree(src, dst, backend, level, jobs=..., shift=..., keep_raw=..., version=2) -> stats dict with
        "ref_blocks", "dup_blocks", "base_files"
    zpack.pack_file(...)                                     stays v1 (one file cannot reference another)
    zpack.Reader(path, backend, root=<game root>)           resolves base files below `root`
    zpack.read_header(path).version / .bases / .table       table rows: (offset, stored, crc, kind, span, slot, block)
    zpack.verify_file(container, backend, original=None, root=None)
    Backend.compress(data, level, prefix=None) / Backend.decompress(frame, size, prefix=None)
"""
import hashlib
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

from ngbtool import zpack  # noqa: E402

SHIFT = 14                      # 16 KiB blocks keep the synthetic files small and fit zlib's window; format: 12..24
BS = 1 << SHIFT
KIND_RAW, KIND_ZSTD, KIND_REF, KIND_DUP = 0, 1, 2, 3
SELF = 0xFFFF


class ZlibPrefixBackend(zpack.Backend):
    """Stand-in codec: zlib, with the prefix as a zlib preset dictionary (zlib's window is 32 KiB and a match may reach
    back about 32 KiB, so the whole prefix is usable only when a block is at most 16 KiB: SHIFT 14). The container does
    not care which bytes a frame holds."""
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
                out = os.path.join(self.dst, rel)
                if zpack.is_container(out):
                    got = zpack.verify_file(out, self.backend, root=self.dst)
                else:                       # a keep_raw file is copied as it is
                    with open(out, "rb") as fh:
                        got = hashlib.sha256(fh.read()).hexdigest()
                self.assertEqual(got, want, rel)

    def kinds(self, rel):
        return [row[3] for row in zpack.read_header(os.path.join(self.dst, rel)).table]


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


class Packer(V2Base):
    def test_variant_uses_ref_blocks_and_roundtrips(self):
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        st = self.pack()
        self.assertGreater(st["ref_blocks"], 0)
        self.assertTrue(all(k in (KIND_RAW, KIND_ZSTD) for k in self.kinds("movie/a.sfd")))
        self.assertGreaterEqual(self.kinds("movie/b.sfd").count(KIND_REF), 10)
        # a quarter of every block is fresh random 'audio' (incompressible), so the floor is len(var) / 4
        self.assertLess(os.path.getsize(os.path.join(self.dst, "movie/b.sfd")), len(var) * 3 // 8)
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
        first = {}
        for f in ("movie/a.sfd", "movie/b.sfd", "z.afs"):
            with open(os.path.join(self.dst, f), "rb") as fh:
                first[f] = fh.read()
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

    def test_self_reference_inside_one_file(self):
        base, var = variant_pair(6)
        self.put("s.bin", base + var)          # the second half is a variant of the first half of the same file
        st = self.pack()
        h = zpack.read_header(os.path.join(self.dst, "s.bin"))
        refs = [row for row in h.table if row[3] == KIND_REF]
        self.assertGreaterEqual(len(refs), 5)
        self.assertTrue(all(row[5] == SELF for row in refs))
        self.assertEqual(h.bases, [])
        self.assertGreater(st["ref_blocks"], 0)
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


class LatencyPolicy(V2Base):
    """RC12 5.1: listed latency-critical files are stored with independent (or raw) blocks, byte-identical after decode."""

    def test_independent_file_has_no_reference_and_raw_file_no_compression(self):
        base, var = variant_pair()
        shared = os.urandom(BS)
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)                       # would reference a.sfd
        self.put("snd/x.afs", shared + os.urandom(BS))
        self.put("snd/y.afs", shared + bytes(BS))          # would be a cross-file duplicate; the zero block compresses
        rules = zpack.parse_policy("# comment\nindependent movie/b.*\nraw SND/Y.AFS  # case-insensitive\n")
        st = zpack.pack_tree(self.src, self.dst, self.backend, 9, jobs=2, shift=SHIFT, version=2, policy=tuple(rules))
        self.assertEqual(st["policy_files"], 2)
        self.assertTrue(all(k in (KIND_RAW, KIND_ZSTD) for k in self.kinds("movie/b.sfd")))
        self.assertEqual(self.kinds("snd/y.afs"), [KIND_RAW, KIND_RAW])
        self.assertEqual(zpack.read_header(os.path.join(self.dst, "snd/y.afs")).bases, [])
        self.assert_roundtrip()

    def test_no_policy_output_is_unchanged(self):
        base, var = variant_pair()
        self.put("movie/a.sfd", base)
        self.put("movie/b.sfd", var)
        self.pack()
        before = {}
        for rel in ("movie/a.sfd", "movie/b.sfd"):
            with open(os.path.join(self.dst, rel), "rb") as fh:
                before[rel] = fh.read()
        shutil.rmtree(self.dst)
        zpack.pack_tree(self.src, self.dst, self.backend, 9, jobs=2, shift=SHIFT, version=2,
                        policy=tuple(zpack.parse_policy("raw nothing/*\n")))
        for rel, data in before.items():
            with open(os.path.join(self.dst, rel), "rb") as fh:
                self.assertEqual(fh.read(), data, rel)

    def test_v1_raw_policy_and_bad_lines(self):
        self.put("a.bin", bytes(4 * BS))
        zpack.pack_tree(self.src, self.dst, self.backend, 9, jobs=2, shift=SHIFT, version=1,
                        policy=(("raw", "a.bin"),))
        self.assertEqual(self.kinds("a.bin"), [KIND_RAW] * 4)   # zero blocks would compress; raw keeps them as they are
        self.assert_roundtrip()
        with self.assertRaises(zpack.ZpackError):
            zpack.parse_policy("fast *.afs\n")
        with self.assertRaises(zpack.ZpackError):
            zpack.parse_policy("raw\n")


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


def real_backends():
    out = []
    for cls in (zpack.StdlibBackend, zpack.ZstandardBackend):
        try:
            out.append(cls())
        except ImportError:
            pass
    exe = shutil.which("zstd")
    if exe:
        out.append(zpack.CliBackend(exe))
    return out


@unittest.skipIf(not real_backends(), "no zstd backend on this machine")
class RealZstd(unittest.TestCase):
    """Frames made against a prefix decode with every other available backend (ADR 0034 section 6; the C++ reader uses
    ZSTD_DCtx_refPrefix, the same semantics)."""

    def test_prefix_frames_cross_decode(self):
        prefix = random.Random(5).randbytes(1 << 17)
        data = prefix[: 1 << 16] + random.Random(6).randbytes(1 << 15) + prefix[(1 << 16) + 9: (1 << 16) + 9 + 4096]
        bes = real_backends()
        for enc in bes:
            frame = enc.compress(data, 9, prefix)
            self.assertLess(len(frame), len(data) // 2 + 2048, enc.name)
            for dec in bes:
                self.assertEqual(dec.decompress(frame, len(data), prefix), data, "%s -> %s" % (enc.name, dec.name))

    def test_pack_tree_v2_real_zstd(self):
        tmp = tempfile.mkdtemp(prefix="ngb-zpack2-real-")
        try:
            src, dst = os.path.join(tmp, "s"), os.path.join(tmp, "d")
            os.makedirs(os.path.join(src, "m"))
            r = random.Random(11)
            video = r.randbytes(3 << 17)
            for name, tail in (("a", 1), ("b", 2)):
                with open(os.path.join(src, "m", name + ".bin"), "wb") as fh:
                    fh.write(video + random.Random(tail).randbytes(1 << 15))
            be = real_backends()[0]
            st = zpack.pack_tree(src, dst, be, 3, jobs=2, version=2)
            self.assertGreaterEqual(st["ref_blocks"] + st["dup_blocks"], 3)
            for n in ("a", "b"):
                got = zpack.verify_file(os.path.join(dst, "m", n + ".bin"), be, os.path.join(src, "m", n + ".bin"), root=dst)
                self.assertEqual(len(got), 64)
        finally:
            shutil.rmtree(tmp)


class PackageVerify(V2Base):
    """A console package built with --zpack-version 2 (tests/test_install.fake_nro with the v2 marker)."""

    def setUp(self):
        super().setUp()
        from ngbtool import package
        from tests.test_install import fake_nro
        self.package = package
        self.nro = fake_nro(os.path.join(self.tmp, "work", "build", "ngb-switch.nro"))
        self.game = os.path.join(self.tmp, "work", "game_files")
        base, var = variant_pair()
        for rel, data in (("default.xbe", b"XBEH synthetic" * 50), ("Media/a.sfd", base), ("Media/b.sfd", var),
                          ("Media/small.txt", b"tiny")):
            p = os.path.join(self.game, *rel.split("/"))
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as fh:
                fh.write(data)
        self.pdir = os.path.join(self.tmp, "Test Package")
        self.cache = os.path.join(self.tmp, "cache")
        self._pta, self._fb = zpack.pack_tree_any, zpack.find_backend
        be = self.backend

        def pack_tree_any(src, dst, cache, offline=False, level=9, log=lambda m: None, keep_raw=(), version=1):
            return zpack.pack_tree(src, dst, be, level, shift=SHIFT, keep_raw=keep_raw, version=version)

        zpack.pack_tree_any = pack_tree_any
        zpack.find_backend = lambda which=None: be

    def tearDown(self):
        zpack.pack_tree_any, zpack.find_backend = self._pta, self._fb
        super().tearDown()

    def make(self, version=2):
        return self.package.assemble_console(self.pdir, self.nro, self.game, compress=True, cache_dir=self.cache,
                                             zpack_version=version)

    def app(self, *rel):
        return os.path.join(self.pdir, "switch-sd", "switch", "ngb-switch", *rel)

    def test_default_is_v2_and_version_1_switches_it_off(self):
        self.assertEqual(self.package.ZPACK_DEFAULT_VERSION, 2)
        self.make(version=None)
        self.assertEqual(zpack.read_header(self.app("game", "Media", "b.sfd")).version, 2)

    def test_explicit_version_1_and_v1_only_nro(self):
        self.make(version=1)
        self.assertEqual(zpack.read_header(self.app("game", "Media", "b.sfd")).version, 1)
        # a v1-only NRO: the default falls back to v1 with a warning, an explicit 2 is refused
        old = os.path.join(self.tmp, "old", "ngb-switch.nro")
        os.makedirs(os.path.dirname(old))
        with open(old, "wb") as fh:
            fh.write(b"\0" * 16 + b"NRO0" + b"x" * 1000 + b"NGB-ZPACK-READER v1\0")
        rep = self.package.assemble_console(self.pdir, old, self.game, compress=True, cache_dir=self.cache)
        self.assertEqual(zpack.read_header(self.app("game", "Media", "b.sfd")).version, 1)
        self.assertTrue(any("reads zpack v1 only" in w for w in rep.warnings), rep.warnings)
        with self.assertRaises(self.package.PackageError):
            self.package.assemble_console(self.pdir, old, self.game, compress=True, cache_dir=self.cache, zpack_version=2)

    def test_verify_deep_decodes_v2_and_reports_missing_base(self):
        from ngbtool import pkgverify
        self.make()
        h = zpack.read_header(self.app("game", "Media", "b.sfd"))
        self.assertEqual((h.version, [b[0] for b in h.bases]), (2, ["Media/a.sfd"]))
        with open(os.path.join(self.pdir, "MANIFEST.json")) as fh:
            self.assertEqual(json.load(fh)["zpack_version"], 2)
        self.assertEqual(pkgverify.verify(self.pdir), [])
        self.assertEqual(pkgverify.verify(self.pdir, deep=True), [])
        os.unlink(self.app("game", "Media", "a.sfd"))
        problems = pkgverify.verify(self.pdir, deep=True)
        self.assertTrue(any("Media/b.sfd" in p and "Media/a.sfd" in p for p in problems), problems)
        self.assertTrue(any("Media/a.sfd" in p for p in pkgverify.verify(self.pdir)))      # the static check too

    def test_replaced_base_is_a_static_problem(self):
        from ngbtool import pkgverify
        self.make()
        shutil.copyfile(self.app("game", "Media", "b.sfd"), self.app("game", "Media", "a.sfd"))
        problems = pkgverify.verify(self.pdir)
        self.assertTrue(any("Media/b.sfd" in p and "base" in p for p in problems), problems)

    def test_v1_marker_nro_cannot_carry_a_v2_package(self):
        from ngbtool import pkgverify
        self.make()
        with open(self.nro, "rb") as fh:
            raw = fh.read()
        old, new = self.package.ZPACK_MARKERS[2], self.package.ZPACK_MARKERS[1]
        self.assertIn(old, raw)
        with open(self.nro, "wb") as fh:
            fh.write(raw.replace(old, new))
        shutil.copyfile(self.nro, self.app("ngb-switch.nro"))
        mp = os.path.join(self.pdir, "MANIFEST.json")
        with open(mp) as fh:
            m = json.load(fh)
        m["nro_sha256"], m["nro_bytes"] = self.package._sha256(self.nro), os.path.getsize(self.nro)
        for e in m["file_list"]:
            if e["path"].endswith("ngb-switch.nro"):
                e["sha256"], e["size"] = m["nro_sha256"], m["nro_bytes"]
        with open(mp, "w") as fh:
            json.dump(m, fh)
        problems = pkgverify.verify(self.pdir)
        self.assertEqual(len(problems), 1, problems)
        self.assertIn("NGB-ZPACK-READER v2", problems[0])
        with self.assertRaises(self.package.PackageError):          # and the packer refuses to write one
            shutil.rmtree(self.pdir)
            self.make()


if __name__ == "__main__":
    unittest.main()
