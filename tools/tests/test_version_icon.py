"""VERSION as single source, icon generation determinism, --icon override validation. Synthetic only."""
import importlib.util
import os
import re
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))) + "/tools")

from ngbtool import icon, package, paths, switchbuild, version  # noqa: E402

ROOT = paths.REPO_ROOT


def _make_icon_module():
    spec = importlib.util.spec_from_file_location("make_icon", os.path.join(ROOT, "tools", "icon", "make_icon.py"))
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


class VersionTests(unittest.TestCase):
    def test_reads_version_file(self):
        v = version.read_version()
        self.assertEqual(v, "0.9.0-rc14")
        with open(os.path.join(ROOT, "VERSION")) as fh:
            self.assertEqual(fh.read().strip(), v)

    def test_rejects_malformed(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "VERSION"), "w") as fh:
                fh.write("banana\n")
            with self.assertRaises(ValueError):
                version.read_version(d)

    def test_c_fallback_matches_version_file(self):
        with open(os.path.join(ROOT, "src", "core", "include", "ngb", "build_id.h")) as fh:
            m = re.search(r'#define NGB_VERSION_STR "([^"]+)"', fh.read())
        self.assertEqual(m.group(1), version.read_version())

    def test_hash_falls_back_to_unknown(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(version.git_short_hash(d), "unknown")

    def test_templates_carry_version(self):
        texts = package.render_texts("now", 1, "ab" * 32, True, False)
        for name in ("INSTALL.txt", "TEST-CHECKLIST.txt"):
            self.assertIn(version.read_version(), texts[name])
            self.assertNotIn("@VERSION@", texts[name])
            self.assertNotIn("@BUILD_ID@", texts[name])



class IconTests(unittest.TestCase):
    def test_generator_is_deterministic(self):
        mi = _make_icon_module()
        ppm = mi.render_ppm()
        self.assertEqual(ppm, mi.render_ppm())          # the rasteriser alone is deterministic everywhere
        with tempfile.TemporaryDirectory() as d:
            a, b = os.path.join(d, "a.jpg"), os.path.join(d, "b.jpg")
            try:
                mi.encode_jpeg(ppm, a)
            except SystemExit:
                self.skipTest("no JPEG encoder (Pillow, sips or ImageMagick)")
            mi.encode_jpeg(ppm, b)
            self.assertEqual(open(a, "rb").read(), open(b, "rb").read())
            self.assertTrue(icon.is_valid(open(a, "rb").read()))
            self.assertNotIn(b"Exif", open(a, "rb").read(64))

    def test_committed_icon_valid(self):
        with open(icon.DEFAULT_ICON, "rb") as fh:
            data = fh.read()
        self.assertEqual(icon.jpeg_info(data), (256, 256, False))

    def test_override_valid_is_copied(self):
        with tempfile.TemporaryDirectory() as d:
            dst = icon.prepare(icon.DEFAULT_ICON, os.path.join(d, "o", "i.jpg"))
            self.assertEqual(open(dst, "rb").read(), open(icon.DEFAULT_ICON, "rb").read())

    def test_override_rejects_garbage(self):
        with tempfile.TemporaryDirectory() as d:
            bad = os.path.join(d, "bad.jpg")
            with open(bad, "wb") as fh:
                fh.write(b"not an image at all")
            with self.assertRaises(icon.IconError):
                icon.prepare(bad, os.path.join(d, "out.jpg"))
            with self.assertRaises(icon.IconError):
                icon.prepare(os.path.join(d, "missing.jpg"), os.path.join(d, "out.jpg"))

    @unittest.skipUnless(shutil.which("sips"), "sips (macOS) needed to make a wrong-size fixture")
    def test_override_converts_wrong_size(self):
        import subprocess
        with tempfile.TemporaryDirectory() as d:
            big = os.path.join(d, "big.jpg")
            subprocess.run(["sips", "-z", "300", "512", icon.DEFAULT_ICON, "--out", big], check=True, capture_output=True)
            self.assertFalse(icon.is_valid(open(big, "rb").read()))
            out = icon.prepare(big, os.path.join(d, "out.jpg"))
            self.assertTrue(icon.is_valid(open(out, "rb").read()))

    def test_resolve_env(self):
        self.assertIsNone(icon.resolve(None, {}))
        self.assertEqual(icon.resolve(None, {"NGB_ICON": "/x/y.jpg"}), "/x/y.jpg")
        self.assertEqual(icon.resolve("/a.jpg", {"NGB_ICON": "/x/y.jpg"}), "/a.jpg")

    def test_stage_tree_embeds_default_and_override(self):
        with tempfile.TemporaryDirectory() as d:
            tree = os.path.join(d, "tree")
            switchbuild.stage_tree(ROOT, tree)
            self.assertTrue(os.path.isfile(os.path.join(tree, "VERSION")))
            with open(os.path.join(tree, "NGB_GIT_HASH")) as fh:
                self.assertRegex(fh.read().strip(), r"^([0-9a-f]{4,40}|unknown)$")
            staged = os.path.join(tree, "assets", "icon", "ngb-icon.jpg")
            self.assertEqual(open(staged, "rb").read(), open(icon.DEFAULT_ICON, "rb").read())
            with self.assertRaises(icon.IconError):
                bad = os.path.join(d, "bad.jpg")
                open(bad, "wb").write(b"zzzz")
                switchbuild.stage_tree(ROOT, tree, bad)


def _put(root, rel, text):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as fh:
        fh.write(text)


class StageTestHeaders(unittest.TestCase):
    """RC13: the staged build tree carries the tests/ headers that src/ includes by a relative path (#514's probe checks
    include tests/gfx/nv_streams.hpp); a relative include that leaves src/ and tests/ is refused."""

    def _repo(self, d):
        r = os.path.join(d, "repo")
        _put(r, "Makefile", "all:\n")
        _put(r, "src/c.hpp", "#pragma once\n")
        _put(r, "src/a/b.cpp", '#include "../../tests/gfx/x.hpp"\n#include "gen/made_at_build.h"\n#include "../c.hpp"\n')
        _put(r, "tests/gfx/x.hpp", '#include "../../src/c.hpp"\n#include "y.hpp"\n#include "../util/z.hpp"\n')
        _put(r, "tests/gfx/y.hpp", "// not reached: not a ../ include\n")
        _put(r, "tests/util/z.hpp", "#pragma once\n")
        return r

    def test_stages_reached_test_headers(self):
        with tempfile.TemporaryDirectory() as d:
            r, tree = self._repo(d), os.path.join(d, "tree")
            switchbuild.stage_tree(r, tree)
            self.assertTrue(os.path.isfile(os.path.join(tree, "tests", "gfx", "x.hpp")))
            self.assertTrue(os.path.isfile(os.path.join(tree, "tests", "util", "z.hpp")))   # followed from x.hpp
            self.assertFalse(os.path.exists(os.path.join(tree, "tests", "gfx", "y.hpp")))
            self.assertEqual(switchbuild.stage_test_headers(r, tree), ["tests/gfx/x.hpp", "tests/util/z.hpp"])

    def test_refuses_an_include_outside_the_staged_tree(self):
        with tempfile.TemporaryDirectory() as d:
            r = self._repo(d)
            _put(r, "tools/secret.hpp", "#pragma once\n")
            _put(r, "src/a/bad.cpp", '#include "../../tools/secret.hpp"\n')
            with self.assertRaisesRegex(switchbuild.BuildFailed, "outside the staged tree"):
                switchbuild.stage_tree(r, os.path.join(d, "tree"))

    def test_real_repo_stages_what_src_needs(self):
        with tempfile.TemporaryDirectory() as d:
            tree = os.path.join(d, "tree")
            switchbuild.stage_tree(ROOT, tree)
            for rel in switchbuild.stage_test_headers(ROOT, tree):
                self.assertTrue(rel.startswith("tests/") and os.path.isfile(os.path.join(tree, rel)))


if __name__ == "__main__":
    unittest.main()
