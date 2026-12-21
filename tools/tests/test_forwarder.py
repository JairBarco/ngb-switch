"""Forwarder NSP inputs, title ID, romfs, PFS0 parser, keyless behaviour and verify. Synthetic data only (no keys, no
network, no toolchain: the build steps are replaced by fakes)."""
import base64
import hashlib
import io
import os
import shutil
import struct
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import forwarder as fw, install, package, pkgverify  # noqa: E402
from tests.test_install import fake_nro  # noqa: E402
from tests.test_pkgverify import BIG  # noqa: E402


def make_pfs0(entries):
    names = b"".join(n.encode() + b"\0" for n, _ in entries)
    hdr = b"PFS0" + struct.pack("<II", len(entries), len(names)) + b"\0" * 4
    off, tab = 0, b""
    noff = 0
    for n, d in entries:
        tab += struct.pack("<QQII", off, len(d), noff, 0)
        off += len(d)
        noff += len(n.encode()) + 1
    return hdr + tab + names + b"".join(d for _, d in entries)


NSP_ENTRIES = [("a.nca", b"x" * 40), ("b.nca", b"y" * 40), ("c.cnmt.nca", b"z" * 40), ("c.tik", b"t")]


class Units(unittest.TestCase):
    def test_title_id(self):
        t = fw.title_id()
        self.assertEqual(len(t), 16)
        self.assertTrue(t.startswith("01") and t.endswith("000"))
        self.assertEqual(t[2:13], hashlib.sha256(b"ngb-switch-title:v1").hexdigest()[:11])

    def test_nacp_and_romfs(self):
        n = fw.make_nacp(version="1.2.3")
        self.assertEqual(len(n), 0x4000)
        self.assertEqual(fw.read_nacp(n), {"name": "Ninja Gaiden Black", "author": "ngb-switch contributors", "version": "1.2.3"})
        self.assertEqual(struct.unpack_from("<I", n, 0x302C)[0], 0xFFFF)   # every language supported
        self.assertEqual(len(fw.LANGUAGES), 16)
        for i in range(16):
            self.assertEqual(n[i * 0x300:i * 0x300 + 18], b"Ninja Gaiden Black")
        self.assertEqual(fw.romfs_files()["nextNroPath"], b"sdmc:/switch/ngb-switch/ngb-switch.nro")
        self.assertEqual(fw.romfs_files()["nextArgv"], fw.romfs_files()["nextNroPath"])

    def test_icon_checks(self):
        data = base64.b64decode(fw.PLAIN_ICON_B64)
        fw.check_icon(data)
        self.assertEqual(fw.jpeg_info(data)[:2], (256, 256))
        with self.assertRaises(fw.ForwarderError):
            fw.check_icon(data[:2] + b"\xff\xe1\x00\x08Exif\0\0" + data[2:])
        with self.assertRaises(fw.ForwarderError):
            fw.check_icon(b"notajpeg")

    def test_pfs0(self):
        got = fw.pfs0_parse(make_pfs0(NSP_ENTRIES))
        self.assertEqual([g[0] for g in got], [n for n, _ in NSP_ENTRIES])
        with self.assertRaises(fw.ForwarderError):
            fw.pfs0_parse(b"XXXX" + b"\0" * 30)
        with self.assertRaises(fw.ForwarderError):
            fw.pfs0_parse(make_pfs0(NSP_ENTRIES)[:-10])

    def test_npdm_patch(self):
        out = fw.patch_npdm_json('{"title_id":"0x1","title_id_range_min":"0x1","title_id_range_max":"0x1",'
                                 '"kernel_capabilities":[{"type":"debug_flags","value":{"allow_debug":true,"force_debug":true}}]}')
        self.assertIn("program_id_range_max", out)
        self.assertNotIn('"force_debug": true', out)

    def test_write_inputs(self):
        d = tempfile.mkdtemp()
        try:
            h = fw.write_inputs(os.path.join(d, "in"), b"M", b"N", b"I", "1.0")
            self.assertEqual(set(h), {"exefs/main", "exefs/main.npdm", "control/control.nacp", "romfs/nextNroPath",
                                      "romfs/nextArgv"} | {"control/icon_%s.dat" % lang for lang in fw.LANGUAGES})
            with open(os.path.join(d, "in", "romfs", "nextNroPath"), "rb") as fh:
                self.assertEqual(fh.read(), b"sdmc:/switch/ngb-switch/ngb-switch.nro")
        finally:
            shutil.rmtree(d)

    def test_extract_only_allowed(self):
        d = tempfile.mkdtemp()
        try:
            tgz = os.path.join(d, "t.tgz")
            with tarfile.open(tgz, "w:gz") as tf:
                for n in ("p/source/main.c", "p/Makefile", "p/logo/NintendoLogo.png", "p/Windows/x.exe", "p/../evil"):
                    ti = tarfile.TarInfo(n)
                    ti.size = 1
                    tf.addfile(ti, io.BytesIO(b"x"))
            fw.extract(tgz, os.path.join(d, "o"), fw.USE_PREFIXES)
            self.assertEqual(sorted(os.listdir(os.path.join(d, "o"))), ["Makefile", "source"])
        finally:
            shutil.rmtree(d)

    def test_fetch_checks_hash(self):
        d = tempfile.mkdtemp()
        try:
            entry = {"name": "x", "commit": "c" * 40, "url": "http://example.invalid/x", "sha256": hashlib.sha256(b"ok").hexdigest()}
            opener = lambda url, timeout=0: io.BytesIO(b"bad")      # noqa: E731
            with self.assertRaises(fw.ForwarderError):
                fw.fetch_pinned(entry, d, opener=opener)
            fw.fetch_pinned(entry, d, opener=lambda url, timeout=0: io.BytesIO(b"ok"))
            self.assertTrue(fw.fetch_pinned(entry, d, offline=True).endswith(".tar.gz"))
        finally:
            shutil.rmtree(d)

    def test_find_keys(self):
        d = tempfile.mkdtemp()
        try:
            k = os.path.join(d, ".switch", "prod.keys")
            os.makedirs(os.path.dirname(k))
            self.assertIsNone(fw.find_keys(None, {}, home=d))
            open(k, "w").close()
            self.assertEqual(fw.find_keys(None, {}, home=d), k)
            self.assertEqual(fw.find_keys(None, {"NGB_PROD_KEYS": k}), k)
        finally:
            shutil.rmtree(d)


class Package(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-fwd-")
        self.nro = fake_nro(os.path.join(self.tmp, "build", "ngb-switch.nro"))
        self.game = os.path.join(self.tmp, "game_files")
        os.makedirs(self.game)
        with open(os.path.join(self.game, "default.xbe"), "wb") as fh:
            fh.write(b"XBEH synthetic" * 20)
        self.pdir = os.path.join(self.tmp, "pkg")
        self.cache = os.path.join(self.tmp, "cache")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def keyless_build(self):
        with mock.patch.object(fw, "build_exefs", return_value=(b"MAIN", b"NPDM")):
            return fw.build(self.cache, env={"HOME": self.tmp}, repo_root=self.tmp)

    def test_keyless_skips_nsp_and_verifies(self):
        with mock.patch.object(fw, "find_keys", return_value=None):
            res = self.keyless_build()
        self.assertIsNone(res.nsp)
        self.assertEqual(res.warnings, [fw.NO_KEYS_WARNING])
        self.assertTrue(os.path.isfile(os.path.join(res.inputs_dir, "exefs", "main.npdm")))
        rep = package.assemble_console(self.pdir, self.nro, self.game, compress=False, cache_dir=self.cache,
                                       forwarder=res)
        self.assertIn(fw.NO_KEYS_WARNING, rep.warnings)
        self.assertFalse(os.path.exists(os.path.join(self.pdir, "ngb-switch.nsp")))
        self.assertEqual(pkgverify.verify(self.pdir, say=lambda m: None), [])

    def test_nsp_in_package_and_verify(self):
        with mock.patch.object(fw, "find_keys", return_value=None):
            res = self.keyless_build()
        nsp = os.path.join(self.tmp, "f.nsp")
        with open(nsp, "wb") as fh:
            fh.write(make_pfs0(NSP_ENTRIES))
        res.nsp, res.warnings = nsp, []
        res.info["nsp"] = True
        package.assemble_console(self.pdir, self.nro, self.game, compress=False, cache_dir=self.cache, forwarder=res)
        self.assertEqual(pkgverify.verify(self.pdir, say=lambda m: None), [])
        mf = open(os.path.join(self.pdir, "MANIFEST.json")).read()
        self.assertIn("ngb-switch.nsp", mf)
        self.assertNotIn("prod.keys", mf)
        with open(os.path.join(self.pdir, "ngb-switch.nsp"), "ab") as fh:
            fh.write(b"junk")
        self.assertTrue(pkgverify.verify(self.pdir, say=lambda m: None))
        # a package without --forwarder removes the stale NSP it owns
        package.assemble_console(self.pdir, self.nro, self.game, compress=False, cache_dir=self.cache)
        self.assertFalse(os.path.exists(os.path.join(self.pdir, "ngb-switch.nsp")))

    def test_make_nsp_cli_needs_keys_and_outside_repo(self):
        with mock.patch.object(fw, "build", return_value=fw.ForwarderResult(title_id="0x01", inputs_dir="x", warnings=["w"])):
            self.assertEqual(fw.main(["--out", self.tmp]), 2)
        self.assertEqual(fw.main(["--out", os.path.join(fw.paths.REPO_ROOT, "nsp-out")]), 1)
        self.assertTrue(os.access(os.path.join(fw.paths.REPO_ROOT, "scripts", "make-nsp.sh"), os.X_OK))

    def test_checked_path(self):
        d = tempfile.mkdtemp()
        f = os.path.join(d, "x.keys")
        open(f, "w").close()
        self.assertEqual(fw.checked_path(f, "keys"), os.path.realpath(f))
        for bad in ("", "  ", "a\0b"):
            with self.assertRaises(fw.ForwarderError):
                fw.checked_path(bad, "file")
        with self.assertRaises(fw.ForwarderError):
            fw.checked_path(os.path.join(d, "missing.jpg"), "file")
        with self.assertRaises(fw.ForwarderError):
            fw.checked_path(d, "file")                       # a folder is not a file
        inside = os.path.join(fw.paths.REPO_ROOT, "VERSION")
        with self.assertRaises(fw.ForwarderError):
            fw.checked_path(inside, "keys")                  # a keys file inside the repository
        with self.assertRaises(fw.ForwarderError):
            fw.checked_path(os.path.join(fw.paths.REPO_ROOT, "out"), "outdir")
        self.assertTrue(fw.checked_path(os.path.join(d, "new", "sub"), "outdir").endswith("sub"))
        shutil.rmtree(d)

    def test_bad_nsp_reported(self):
        for entries, why in (([("a.nca", b"x" * 8)], "cnmt"), ([("a.cnmt.nca", b"x" * 8)], "two other")):
            m = {"forwarder": {"nsp": True, "title_id": "0x" + fw.title_id()}}
            d = tempfile.mkdtemp()
            try:
                with open(os.path.join(d, "ngb-switch.nsp"), "wb") as fh:
                    fh.write(make_pfs0(entries))
                self.assertTrue(any(why in p for p in pkgverify.verify_forwarder(d, m)), why)
            finally:
                shutil.rmtree(d)


if __name__ == "__main__":
    unittest.main()
