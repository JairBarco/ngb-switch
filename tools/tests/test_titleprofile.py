"""The title profile (R05/R06): the data file yields exactly the strings that used to be constants. Synthetic only."""
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, cli, forwarder, paths, titleprofile  # noqa: E402


class TitleProfileTests(unittest.TestCase):
    def test_constants_unchanged(self):
        self.assertEqual(forwarder.TITLE_NAME, "Ninja Gaiden Black")
        self.assertEqual(forwarder.AUTHOR, "ngb-switch contributors")
        self.assertEqual(forwarder.NSP_NAME, "ngb-switch.nsp")
        self.assertEqual(forwarder.NRO_PATH, "sdmc:/switch/ngb-switch/ngb-switch.nro")
        self.assertEqual(forwarder.TITLE_SEED, "ngb-switch-title:v1")
        self.assertEqual(forwarder.REPO_ICON, os.path.join(paths.REPO_ROOT, "assets", "icon", "ngb-icon.jpg"))
        want = os.path.join(paths.REPO_ROOT, "docs", "known-hashes.md")
        self.assertEqual(cli.DEFAULT_HASHES, want)
        self.assertEqual(build.Options.hashes, want)

    def _write(self, d, **over):
        with open(titleprofile.DEFAULT_PATH) as fh:
            base = json.load(fh)
        base.update(over)
        p = os.path.join(d, "p.json")
        with open(p, "w") as fh:
            json.dump(base, fh)
        return p

    def test_other_profile_loads(self):
        with tempfile.TemporaryDirectory() as d:
            prof = titleprofile.load(self._write(d, title_name="Other Game"))
            self.assertEqual(prof["title_name"], "Other Game")

    def test_bad_profiles_refused(self):
        with tempfile.TemporaryDirectory() as d:
            for over in ({"title_name": ""}, {"author": 5}, {"icon": "../x.jpg"}, {"known_hashes": "/etc/passwd"},
                         {"nro_path": "a\0b"}):
                with self.assertRaises(titleprofile.ProfileError, msg=str(over)):
                    titleprofile.load(self._write(d, **over))
            with self.assertRaises(titleprofile.ProfileError):
                titleprofile.load(os.path.join(d, "missing.json"))


if __name__ == "__main__":
    unittest.main()
