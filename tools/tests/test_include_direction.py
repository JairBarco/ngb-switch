"""scripts/check_include_direction.py (ADR 0048 layer rules) on a synthetic tree, and on the real baseline."""
import importlib.util
import os
import shutil
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
_spec = importlib.util.spec_from_file_location("cid", os.path.join(ROOT, "scripts", "check_include_direction.py"))
cid = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cid)


def _tree(files):
    d = tempfile.mkdtemp(prefix="ngb-cid-")
    for rel, text in files.items():
        p = os.path.join(d, rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as fh:
            fh.write(text)
    return d


class IncludeDirectionTests(unittest.TestCase):
    def check(self, files):
        d = _tree(files)
        try:
            return cid.violations(d)
        finally:
            shutil.rmtree(d)

    def test_allowed_edges_are_clean(self):
        self.assertEqual(self.check({
            "src/sched/a.hpp": "#pragma once\n",
            "src/pgraph/b.cpp": '#include "../sched/a.hpp"\n#include <vector>\n',
            "src/switch/c.cpp": '#include "../pgraph/b.cpp"\n#include <switch.h>\n',
            "src/platform/skip_intro.hpp": '#include "../sched/a.hpp"\n',
        }), [])

    def test_core_must_not_include_upper_layers(self):
        v = self.check({"src/sched/a.cpp": '#include "../pgraph/b.hpp"\n#include "../switch/c.hpp"\n',
                        "src/pgraph/b.hpp": "", "src/switch/c.hpp": ""})
        self.assertEqual({(f, t) for f, t, _ in v}, {("src/sched/a.cpp", "src/pgraph/b.hpp"),
                                                      ("src/sched/a.cpp", "src/switch/c.hpp")})

    def test_nothing_includes_game_layer(self):
        v = self.check({"src/pgraph/a.cpp": '#include "../platform/skip_intro.hpp"\n', "src/platform/skip_intro.hpp": ""})
        self.assertEqual(len(v), 1)
        self.assertIn("game-ngb", v[0][2])

    def test_platform_headers_only_in_switch_layer(self):
        v = self.check({"src/pgraph/a.cpp": "#include <vulkan/vulkan.h>\n#include <switch.h>\n",
                        "src/switch/b.cpp": "#include <vulkan/vulkan.h>\n#include <deko3d.h>\n"})
        self.assertEqual({(f, t) for f, t, _ in v},
                         {("src/pgraph/a.cpp", "switch.h"), ("src/pgraph/a.cpp", "vulkan/vulkan.h")})

    def test_longest_prefix_wins(self):
        self.assertEqual(cid.layer_of("src/platform/overclock.cpp"), cid.PLAT)
        self.assertEqual(cid.layer_of("src/platform/path_map.cpp"), cid.CORE)
        self.assertEqual(cid.layer_of("src/devices/nv2a.cpp"), cid.XBOX)
        self.assertEqual(cid.layer_of("src/devices/irq.hpp"), cid.CORE)

    def test_baseline_file_parses(self):
        self.assertTrue(all(" -> " in l for l in cid.read_baseline()))   # report mode: CI does not fail on new edges


if __name__ == "__main__":
    unittest.main()
