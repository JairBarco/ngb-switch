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
