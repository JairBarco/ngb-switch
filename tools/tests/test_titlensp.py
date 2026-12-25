"""titlensp: pure helpers and the no-keys path (no real keys, no docker, no network)."""
import json
import os
import re
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from ngbtool import forwarder as fw  # noqa: E402
from ngbtool import titlensp as t  # noqa: E402

HBL = json.dumps({"name": "hbloader", "title_id": "0x010000000000100D", "title_id_range_min": "0x010000000000100D",
                  "title_id_range_max": "0x010000000000100D", "main_thread_stack_size": "0x100000",
                  "kernel_capabilities": [{"type": "application_type", "value": 2}, {"type": "debug_flags", "value": {"allow_debug": True, "force_debug": True}}]})


class Units(unittest.TestCase):
    def test_title_id_range_and_distinct(self):
        tid = t.title_id()
        self.assertTrue(re.fullmatch(r"01[0-9a-f]{11}000", tid))
        self.assertNotEqual(tid, fw.title_id())

    def test_npdm_json(self):
        j = json.loads(t.npdm_json(HBL, "015f6e3ab03df000"))
        self.assertEqual(j["program_id"], "0x015f6e3ab03df000")
        self.assertEqual(j["program_id_range_min"], j["program_id_range_max"])
        self.assertEqual(j["main_thread_stack_size"], "0x800000")
        self.assertEqual(j["kernel_capabilities"][0]["value"], 1)   # Application, not hbloader's Applet
        self.assertFalse(j["kernel_capabilities"][1]["value"]["force_debug"])

    def test_npdm_keeps_service_access(self):
        # rc10: apm (SetPerformanceConfiguration) and appletOE (SetCpuBoostMode) need no extra entry: hbloader's "*" stays.
        hbl = json.loads(HBL)
        hbl["service_access"] = ["*"]
        j = json.loads(t.npdm_json(json.dumps(hbl), "015f6e3ab03df000"))
        self.assertEqual(j["service_access"], ["*"])

    def test_split_parts(self):
        p = t.split_parts(5 * 2 ** 30)
        self.assertEqual(sum(p), 5 * 2 ** 30)
        self.assertTrue(all(x < 2 ** 32 for x in p))
        self.assertEqual(t.split_parts(0), [])

    def test_needs_keys_and_a_folder(self):
        d = tempfile.mkdtemp()
        elf = os.path.join(d, "g.elf")
        open(elf, "wb").write(b"\x7fELF")
        with mock.patch.object(fw, "find_keys", return_value=None):
            with self.assertRaises(fw.ForwarderError):
                t.build(elf, os.path.join(tempfile.gettempdir(), "ngb-nsp-test-out"), None, None, None, "0.9.0")
        self.assertEqual(t.main(["--elf", os.path.join(d, "none.elf"), "--out", os.path.join(d, "o")]), 1)

    def test_install_text_next_to_the_nsp(self):
        d = tempfile.mkdtemp()
        nsp = os.path.join(d, t.NSP_NAME % "0.9.0-rc10")
        open(nsp, "wb").write(b"x" * 10)
        p = t.write_install(nsp, "ab" * 32, "0.9.0-rc10")
        self.assertEqual(p, os.path.join(d, "INSTALL-NSP.txt"))
        text = open(p, encoding="utf-8").read()
        self.assertNotRegex(text, r"@[A-Z_]+@")
        for needle in ("0.9.0-rc10", "ngb-switch-0.9.0-rc10.nsp", "10 bytes", "ab" * 32, "0x" + t.title_id().upper(),
                       "exFAT", "DBI", "sigpatches", "second time", "sdmc:/switch/ngb-switch", "boot-ui.log", "Fallback"):
            self.assertIn(needle, text)
        self.assertIn(b"\r\n", open(p, "rb").read())

    def test_install_text_states_the_build_id(self):
        # the same "ngb-switch <version> (<short hash>)" text as INSTALL.txt and the NRO's menu footer; never a fixed sha
        text = t.render_install("x.nsp", 1, "ab" * 32, "0.9.0-rc11", "01F2936F41602000",
                                build_id="ngb-switch 0.9.0-rc11 (0123abcd)")
        self.assertIn("Build     ngb-switch 0.9.0-rc11 (0123abcd)", text)
        with mock.patch.object(t.version_mod, "git_short_hash", return_value="fedcba98"):
            text = t.render_install("x.nsp", 1, "ab" * 32, "0.9.0-rc11", "01F2936F41602000")
        self.assertIn("(fedcba98)", text)
        self.assertNotRegex(text, r"@[A-Z_]+@")
        with open(t.TEMPLATE, encoding="utf-8") as fh:
            tmpl = fh.read()
        self.assertIn("@BUILD_ID@", tmpl)
        self.assertNotRegex(tmpl.split("@BUILD_ID@")[0][-80:], r"[0-9a-f]{8}\)")


if __name__ == "__main__":
    unittest.main()


def _write(p, data):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as fh:
        fh.write(data)


def _synthetic_package(root, pack_programs=3):
    """A package-shaped folder with synthetic bytes only: game/, cache/ (recipe list, pipeline seed, combiner pack)."""
    import struct
    import zlib
    from ngbtool import recipes as r
    _write(os.path.join(root, "game", "default.xbe"), b"not a real xbe")
    _write(os.path.join(root, "cache", r.SHIPPED_NAME), r.encode([b"\0" * r.REQ_BYTES]))
    body = b"synthetic pipeline blob"
    _write(os.path.join(root, "cache", r.SEED_NAME),
           r.SEED_MAGIC + struct.pack("<HHQIIQ", r.VERSION, 0, len(body), 1, zlib.crc32(body) & 0xFFFFFFFF, 0) + body)
    _write(os.path.join(root, "cache", "combiner-pack-dk.bin"),
           b"NGBD" + b"\0" * 12 + struct.pack("<I", pack_programs) + b"\0" * 4)
    return os.path.join(root, "game")


def _test_dir(root, captures=("card-3000",), extra=None):
    _write(os.path.join(root, "route.txt"), b"# synthetic route\n")
    _write(os.path.join(root, "defaults.txt"), b"NGB_SELFTEST=1\n")
    for c in captures:
        _write(os.path.join(root, "captures", c + ".ngbcap"), b"cap")
        _write(os.path.join(root, "captures", c + ".ngbcap.ref.pam"), b"ref")
    for rel in extra or ():
        _write(os.path.join(root, rel), b"x")
    return root


class RomfsInputs(unittest.TestCase):
    """RC13: the package's cache/ files and the --test-dir inputs in the RomFS (synthetic bytes, no docker, no keys)."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp()

    def test_package_cache_has_recipes_seed_and_pack(self):
        game = _synthetic_package(os.path.join(self.tmp, "pkg"))
        got = t.package_cache(game, None)
        self.assertEqual(sorted(got), ["combiner-pack-dk.bin", "pipeline-seed.bin", "shader-recipes.bin"])
        self.assertTrue(all(os.path.dirname(p).endswith("cache") for p in got.values()))

    def test_package_cache_skips_missing_and_rejects_an_empty_pack(self):
        game = _synthetic_package(os.path.join(self.tmp, "pkg"))
        os.remove(os.path.join(self.tmp, "pkg", "cache", "combiner-pack-dk.bin"))
        self.assertNotIn("combiner-pack-dk.bin", t.package_cache(game, None))
        game2 = _synthetic_package(os.path.join(self.tmp, "pkg2"), pack_programs=0)
        with self.assertRaises(fw.ForwarderError):
            t.package_cache(game2, None)

    def test_seed_beside_an_explicit_recipe_list_wins(self):
        game = _synthetic_package(os.path.join(self.tmp, "pkg"))
        other = _synthetic_package(os.path.join(self.tmp, "other"))
        got = t.package_cache(game, os.path.join(self.tmp, "other", "cache", "shader-recipes.bin"))
        rp = os.path.realpath
        self.assertEqual(rp(os.path.dirname(got["pipeline-seed.bin"])), rp(os.path.join(os.path.dirname(other), "cache")))
        self.assertEqual(rp(os.path.dirname(got["combiner-pack-dk.bin"])), rp(os.path.join(self.tmp, "pkg", "cache")))

    def test_test_files_layout(self):
        d = _test_dir(os.path.join(self.tmp, "t"), captures=("card-3000", "movie-0600"))
        self.assertEqual(t.test_files(d), ["captures/card-3000.ngbcap", "captures/card-3000.ngbcap.ref.pam",
                                           "captures/movie-0600.ngbcap", "captures/movie-0600.ngbcap.ref.pam",
                                           "defaults.txt", "route.txt"])

    def test_test_files_rejects_bad_folders(self):
        d = _test_dir(os.path.join(self.tmp, "a"))
        os.remove(os.path.join(d, "route.txt"))
        with self.assertRaisesRegex(fw.ForwarderError, "route.txt"):
            t.test_files(d)
        d = _test_dir(os.path.join(self.tmp, "b"))
        os.remove(os.path.join(d, "captures", "card-3000.ngbcap.ref.pam"))
        with self.assertRaisesRegex(fw.ForwarderError, "ref.pam"):
            t.test_files(d)
        d = _test_dir(os.path.join(self.tmp, "c"), extra=("keys/prod.keys",))
        with self.assertRaisesRegex(fw.ForwarderError, "not part of the test layout"):
            t.test_files(d)
        d = _test_dir(os.path.join(self.tmp, "e"))
        os.symlink(os.path.join(d, "route.txt"), os.path.join(d, "captures", "link.ngbcap"))
        with self.assertRaisesRegex(fw.ForwarderError, "symlink"):
            t.test_files(d)

    def test_test_dir_needs_game_dir(self):
        elf = os.path.join(self.tmp, "g.elf")
        _write(elf, b"\x7fELF")
        d = _test_dir(os.path.join(self.tmp, "t"))
        with self.assertRaisesRegex(fw.ForwarderError, "--test-dir needs --game-dir"):
            t.build(elf, os.path.join(self.tmp, "out"), None, None, None, "0.9.0", test_dir=d)

    def test_build_lays_out_romfs(self):
        """build() with the packer and docker steps stubbed: romfs:/game, romfs:/ngb/<cache files>, romfs:/ngb/test/."""
        elf = os.path.join(self.tmp, "g.elf")
        _write(elf, b"\x7fELF")
        game = _synthetic_package(os.path.join(self.tmp, "pkg"))
        tdir = _test_dir(os.path.join(self.tmp, "t"))
        seen = {}

        def fake_docker(image, mount, cmd):
            _write(os.path.join(mount, "main"), b"nso")
            _write(os.path.join(mount, "main.npdm"), b"npdm")

        def fake_extract(tarball, dest, only=None):
            _write(os.path.join(dest, "hbl.json"), HBL.encode())

        def fake_pack(exe, inputs, keys, tid, workdir):
            romfs = os.path.join(inputs, "romfs")
            seen["romfs"] = sorted(os.path.relpath(os.path.join(r, f), romfs).replace(os.sep, "/")
                                   for r, _, fs in os.walk(romfs) for f in fs)
            out = os.path.join(workdir, "x.nsp")
            _write(out, b"nsp")
            return out

        keys = os.path.join(self.tmp, "k.keys")
        _write(keys, b"")
        with mock.patch.object(fw, "find_keys", return_value=keys), \
                mock.patch.object(fw, "read_lock", return_value={"forwarder": {}}), \
                mock.patch.object(fw, "pick_icon", return_value=(b"icon", "test")), \
                mock.patch.object(fw, "icon_files", return_value={}), \
                mock.patch.object(fw, "fetch_pinned", return_value="tarball"), \
                mock.patch.object(fw, "extract", side_effect=fake_extract), \
                mock.patch.object(fw, "build_packer", return_value="packer"), \
                mock.patch.object(fw, "pack", side_effect=fake_pack), \
                mock.patch.object(t, "_docker", side_effect=fake_docker):
            nsp = t.build(elf, os.path.join(self.tmp, "out"), None, None, game, "0.9.0-test",
                          cache=os.path.join(self.tmp, "cache"), work=os.path.join(self.tmp, "work"),
                          log=lambda *_: None, test_dir=tdir)
        self.assertTrue(os.path.isfile(nsp))
        self.assertEqual(seen["romfs"], [
            "game/default.xbe",
            "ngb/combiner-pack-dk.bin", "ngb/pipeline-seed.bin", "ngb/shader-recipes.bin",
            "ngb/test/captures/card-3000.ngbcap", "ngb/test/captures/card-3000.ngbcap.ref.pam",
            "ngb/test/defaults.txt", "ngb/test/route.txt"])
