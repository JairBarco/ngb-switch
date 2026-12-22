"""Stage 8 (apply-annotations, tools/ngbtool/hooksplit.py) and stage 10 (switch-build, tools/ngbtool/switchbuild.py).

Everything here is synthetic: a hand-written gen/ in the toolkit's chunk layout with made-up addresses and bodies,
a made-up annotation set, and a fake devkitPro, `make`, `docker` and wrapper written into a temp folder. No toolkit,
no toolchain and no game data are needed.
"""
import contextlib
import io
import json
import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, cli, hooksplit, switchbuild, toolkit  # noqa: E402
from tests import synthetic_toolkit as tk, synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402
from tests.test_build import EMPTY_ROW, HEADER  # noqa: E402


def func(va, name=None, body="    g_x += 1;\n    if (g_x) {\n        g_x = 0;\n    }\n"):
    name = name or "sub_%08X" % va
    return ("/**\n * %s\n * Original: 0x%08X - 0x%08X (32 bytes, 8 insns)\n * CC: cdecl, 0 params, returns int_or_void\n"
            " * Frame: fpo_leaf\n */\nvoid %s(void)\n{\n%s    return;\n}\n\n" % (name, va, va + 32, name, body))


def failed(va):
    return "/* FAILED: sub_%08X at 0x%08X */\nvoid sub_%08X(void) { /* translation failed */ }\n\n" % (va, va, va)


BANNER = "/**\n * Synthetic title - Recompiled code chunk %d\n * Functions: 3\n */\n\n#define RECOMP_GENERATED_CODE\n" \
         '#include "recomp_funcs.h"\n#include <math.h>\n\n'


def write_gen(gen):
    os.makedirs(gen, exist_ok=True)
    chunks = {
        "recomp_0000.c": BANNER % 0 + func(0x10000) + func(0x10040, "Synth_Named_10040") + func(0x10080),
        "recomp_0001.c": BANNER % 1 + func(0x10100) + failed(0x10140) + func(0x10180),
    }
    for n, t in chunks.items():
        with open(os.path.join(gen, n), "w") as fh:
            fh.write(t)
    with open(os.path.join(gen, "recomp_dispatch.c"), "w") as fh:
        fh.write("/* dispatch table: not touched */\n")
    return chunks


def write_set(d, hooks=(), manual=(), patches=(), data=()):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "target.json"), "w") as fh:
        json.dump({"region": "NTSC-U", "version": "1", "sha256_row": "TODO"}, fh)
    for name, doc in (("hooks.json", hooks), ("manual_functions.json", manual), ("patches.json", patches),
                      ("data.json", data)):
        if doc:
            with open(os.path.join(d, name), "w") as fh:
                json.dump(list(doc), fh)


def read(p):
    with open(p) as fh:
        return fh.read()


class HookSplit(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-hooks-")
        self.gen = os.path.join(self.tmp, "gen")
        self.state = os.path.join(self.tmp, "analysis", "apply")
        self.ann = os.path.join(self.tmp, "ntsc-u-1")
        self.chunks = write_gen(self.gen)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def apply(self):
        return hooksplit.apply(self.gen, self.ann, self.state)

    def test_parse_finds_every_function(self):
        lines = self.chunks["recomp_0001.c"].splitlines(keepends=True)
        blocks = hooksplit.parse_chunk("recomp_0001.c", lines)
        self.assertEqual([b.va for b in blocks], [0x10100, 0x10140, 0x10180])
        self.assertEqual([b.failed for b in blocks], [False, True, False])
        self.assertTrue(lines[blocks[0].end - 1].startswith("}"))

    def test_no_annotations_changes_nothing(self):
        c = hooksplit.apply(self.gen, None, self.state)
        self.assertEqual((c["functions"], c["chunks"], c["failed_stubs"], c["hooks"], c["chunks_modified"]),
                         (6, 2, 1, 0, 0))
        for n, t in self.chunks.items():
            self.assertEqual(read(os.path.join(self.gen, n)), t)
        self.assertIn("ngb_hook_count = 0u", read(os.path.join(self.gen, hooksplit.TABLE_FILE)))

    def test_hooks_manual_and_entry_patch(self):
        write_set(self.ann,
                  hooks=[{"va": "0x00010040", "symbol": "Synth_SetThing", "hook": "ngb_synth_set_thing"},
                         {"va": "0x00010180", "symbol": "Synth_Other", "hook": "ngb_synth_other", "fallback": False}],
                  manual=[{"va": "0x00010100", "replaced_by": "src/game/x.c:ngb_x", "reason": "hand-written"}],
                  patches=[{"va": "0x00010000", "op": "call-hook-at-entry", "hook": "ngb_on_entry"}])
        c = self.apply()
        self.assertEqual((c["hooks"], c["hooks_fallback"], c["hooks_dropped"], c["manual_removed"],
                          c["patched_entries"], c["chunks_modified"], c["functions"]), (2, 1, 1, 1, 1, 2, 6))
        c0, c1 = (read(os.path.join(self.gen, n)) for n in ("recomp_0000.c", "recomp_0001.c"))
        orig = read(os.path.join(self.gen, hooksplit.ORIG_FILE))
        table = read(os.path.join(self.gen, hooksplit.TABLE_FILE))
        # hooked with fallback: body moved and renamed; wrapper keeps the lifter's own symbol
        self.assertNotIn("void Synth_Named_10040(void)\n{", c0)
        self.assertIn("void ngb_orig_00010040(void)\n{", orig)
        self.assertIn("void Synth_Named_10040(void)", table)
        self.assertIn("if (!ngb_synth_set_thing())\n        ngb_orig_00010040();", table)
        # hooked without fallback: body dropped, the hook replaces it
        self.assertNotIn("void sub_00010180(void)\n{", c1)
        self.assertNotIn("ngb_orig_00010180", orig)
        self.assertIn("void sub_00010180(void)  /* Synth_Other, no fallback */\n{\n    ngb_synth_other();", table)
        # manual: body removed
        self.assertNotIn("void sub_00010100(void)", c1)
        self.assertIn("hand-written (manual_functions.json)", c1)
        # entry patch: call inserted right after the opening brace
        self.assertIn("void sub_00010000(void)\n{\n    ngb_on_entry();", c0)
        self.assertIn("void ngb_on_entry(void);\n/**\n * sub_00010000", c0)
        self.assertIn("ngb_hook_count = 2u", table)
        # untouched functions and other files stay as they were
        self.assertIn(func(0x10080), c0)
        self.assertIn(failed(0x10140), c1)
        self.assertEqual(read(os.path.join(self.gen, "recomp_dispatch.c")), "/* dispatch table: not touched */\n")
        # every brace still balances in the edited chunks
        for t in (c0, c1, orig, table):
            self.assertEqual(t.count("{"), t.count("}"))

    def test_data_names_become_a_lookup_table(self):
        write_set(self.ann, data=[{"va": "0x00020010", "type": "u32", "name": "synth_slot"},
                                  {"va": "0x00020000", "type": "struct", "name": "synth_obj", "note": "x"}])
        c = self.apply()
        self.assertEqual(c["data"], 2)
        table = read(os.path.join(self.gen, hooksplit.TABLE_FILE))
        # sorted by name, zero-terminated, with a count
        self.assertIn('{ 0x00020000u, "synth_obj" },\n    { 0x00020010u, "synth_slot" },\n    { 0u, 0 }', table)
        self.assertIn("ngb_data_count = 2u", table)
        self.assertEqual(c["chunks_modified"], 0)
        # no data.json: an empty table, still defined
        os.unlink(os.path.join(self.ann, "data.json"))
        self.apply()
        self.assertIn("ngb_data_count = 0u", read(os.path.join(self.gen, hooksplit.TABLE_FILE)))

    def test_rerun_is_idempotent_and_follows_annotation_changes(self):
        write_set(self.ann, hooks=[{"va": "0x00010040", "symbol": "S", "hook": "ngb_h"}])
        self.apply()
        first = {n: read(os.path.join(self.gen, n)) for n in os.listdir(self.gen)}
        c = self.apply()
        self.assertEqual(c["restored"], 1)
        self.assertEqual({n: read(os.path.join(self.gen, n)) for n in os.listdir(self.gen)}, first)
        os.unlink(os.path.join(self.ann, "hooks.json"))
        c = self.apply()
        self.assertEqual((c["hooks"], c["chunks_modified"]), (0, 0))
        for n, t in self.chunks.items():
            self.assertEqual(read(os.path.join(self.gen, n)), t)

    def test_lift_rewrite_after_apply_is_kept(self):
        write_set(self.ann, hooks=[{"va": "0x00010040", "symbol": "S", "hook": "ngb_h"}])
        self.apply()
        write_gen(self.gen)     # stage lift ran again and rewrote the chunks
        c = self.apply()
        self.assertEqual((c["restored"], c["hooks"]), (0, 1))
        self.assertIn("ngb_orig_00010040", read(os.path.join(self.gen, hooksplit.ORIG_FILE)))

    def test_errors(self):
        cases = [
            (dict(hooks=[{"va": "0x00099000", "symbol": "S", "hook": "h"}]), "no lifted function"),
            (dict(hooks=[{"va": "0x00010000", "symbol": "S", "hook": "h"}],
                  manual=[{"va": "0x00010000", "replaced_by": "src/a.c:b", "reason": "r"}]), "both hooked"),
            (dict(patches=[{"va": "0x00010000", "op": "replace-call", "target": "0x00010040", "hook": "h"}]),
             "does not apply yet"),
            (dict(patches=[{"va": "0x00010140", "op": "call-hook-at-entry", "hook": "h"}]), "translation failed"),
        ]
        for kw, msg in cases:
            with self.subTest(msg=msg):
                shutil.rmtree(self.ann, ignore_errors=True)
                write_set(self.ann, **kw)
                with self.assertRaises(hooksplit.HookSplitError) as cm:
                    self.apply()
                self.assertIn(msg, str(cm.exception))
                for n, t in self.chunks.items():
                    self.assertEqual(read(os.path.join(self.gen, n)), t)

    def test_duplicate_hook_address_is_rejected(self):
        hooks = [{"va": "0x00010040", "symbol": "S", "hook": "h1"}, {"va": "0x00010040", "symbol": "T", "hook": "h2"}]
        write_set(self.ann)
        with open(os.path.join(self.ann, "hooks.json"), "w") as fh:
            json.dump(hooks, fh)
        with self.assertRaises(hooksplit.HookSplitError):     # caught by the schema check on load
            self.apply()
        orig = hooksplit._load
        try:    # and by apply's own check if the schema check were ever bypassed
            hooksplit._load = lambda d, n: [dict(h) for h in hooks] if n == "hooks.json" else []
            with self.assertRaises(hooksplit.HookSplitError) as cm:
                self.apply()
            self.assertIn("twice", str(cm.exception))
        finally:
            hooksplit._load = orig
        for n, t in self.chunks.items():
            self.assertEqual(read(os.path.join(self.gen, n)), t)

    def test_rename_target_missing_stops(self):
        # If the block handed to the rename does not contain `void <name>(void)`, the body must not be kept under its
        # old name (that would define the symbol twice, here and in the wrapper): the stage stops instead.
        write_set(self.ann, hooks=[{"va": "0x00010000", "symbol": "S", "hook": "h"}])
        real = hooksplit.parse_chunk

        def shifted(name, lines):
            blocks = real(name, lines)
            for b in blocks:
                if b.va == 0x10000:
                    b.end = b.open_brace - 1    # the cut ends before the signature line
            return blocks
        try:
            hooksplit.parse_chunk = shifted
            with self.assertRaises(hooksplit.HookSplitError) as cm:
                self.apply()
            self.assertIn("could not find", str(cm.exception))
        finally:
            hooksplit.parse_chunk = real
        for n, t in self.chunks.items():
            self.assertEqual(read(os.path.join(self.gen, n)), t)

    def test_unexpected_layout_stops(self):
        with open(os.path.join(self.gen, "recomp_0002.c"), "w") as fh:
            fh.write("/**\n * sub_00020000\n * Original: 0x00020000 - 0x00020010 (16 bytes, 4 insns)\n */\n"
                     "uint32_t sub_00020000(uint32_t a1)\n{\n}\n")
        with self.assertRaises(hooksplit.HookSplitError) as cm:
            hooksplit.apply(self.gen, None, self.state)
        self.assertIn("layout changed", str(cm.exception))


# ---- switch-build with a fake toolchain -------------------------------------------------------------------------

FAKE_MAKE = r'''#!%s
import os, sys
args = sys.argv[1:]
if args and args[0] == "make":          # run through the wrapper or docker: drop the program name
    args = args[1:]
log = os.environ.get("FAKE_TOOL_LOG")
if log:
    with open(log, "a") as fh:
        fh.write("make " + " ".join(args) + "\n")
if os.environ.get("FAKE_MAKE_FAIL"):
    sys.exit(2)
v = dict(a.split("=", 1) for a in args if "=" in a)
gen = v["NGB_GEN_DIR"]
n = len([f for f in os.listdir(gen) if f.endswith(".c")]) if os.path.isdir(gen) else -1
with open("ngb-switch.nro", "wb") as fh:
    fh.write(b"NRO0" + str(n).encode())
'''

FAKE_DOCKER = r'''#!%s
import os, sys
log = os.environ.get("FAKE_TOOL_LOG")
with open(log, "a") as fh:
    fh.write("docker " + " ".join(sys.argv[1:]) + "\n")
if sys.argv[1] == "info":
    sys.exit(0 if os.environ.get("FAKE_DOCKER_UP") else 1)
if sys.argv[1] == "image":            # image inspect <ref>: present only when FAKE_DOCKER_IMAGES lists it
    sys.exit(0 if sys.argv[-1] in os.environ.get("FAKE_DOCKER_IMAGES", "").split(",") else 1)
if "glslangValidator" in sys.argv and sys.argv[-1] == "--version":     # the image's pinned glslang
    v = os.environ.get("FAKE_DOCKER_GLSLANG")
    if v is None:
        sys.exit(127)               # an older image without it
    print(v)
    sys.exit(0)
if "/work/scripts/gen-pgraph-spv.sh" in sys.argv:                          # shader build inside the image
    if os.environ.get("FAKE_DOCKER_SPV_FAIL"):
        sys.stderr.write(os.environ["FAKE_DOCKER_SPV_FAIL"] + "\n")
        sys.exit(1)
    src = [a for a in sys.argv if a.startswith("type=bind,") and a.endswith(",dst=/work")][0].split(",")[1][4:]
    os.makedirs(os.path.join(src, "spv"), exist_ok=True)
    for h in ("pgraph_frag_spv.h", "pgraph_vert_spv.h", "pgraph_ff_vert_spv.h", "pgraph_vp_vert_spv.h", "pgraph_spec_frag_spv.h", "pgraph_bump_frag_spv.h", "overlay_vert_spv.h", "overlay_frag_spv.h",
              "fsr_vert_spv.h", "fsr_easu_frag_spv.h", "fsr_rcas_frag_spv.h"):
        with open(os.path.join(src, "spv", h), "w") as fh:
            fh.write("// fake spv from the image\n")
    sys.exit(0)
with open("ngb-switch.nro", "wb") as fh:
    fh.write(b"NRO0docker")
'''


def _exe(path, text):
    with open(path, "w") as fh:
        fh.write(text % sys.executable)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)
    return path


class SwitchBuild(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-sw-")
        self.bin = os.path.join(self.tmp, "bin")
        os.makedirs(self.bin)
        self.log = os.path.join(self.tmp, "tools.log")
        self.src = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(self.src, "src", "switch"))
        with open(os.path.join(self.src, "Makefile"), "w") as fh:
            fh.write("# synthetic: compiles $(NGB_GEN_DIR)/*.c\n")
        with open(os.path.join(self.src, "src", "switch", "main.c"), "w") as fh:
            fh.write("int main(void) { return 0; }\n")
        self.gen = os.path.join(self.tmp, "gen")
        write_gen(self.gen)
        self.kit = os.path.join(self.tmp, "kit")
        os.makedirs(self.kit)
        self.out = os.path.join(self.tmp, "build")
        self.dkp = os.path.join(self.tmp, "devkitpro")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def fake_devkitpro(self):
        for rel in ("devkitA64/bin/aarch64-none-elf-gcc", "libnx/switch_rules"):
            p = os.path.join(self.dkp, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            open(p, "w").close()
        _exe(os.path.join(self.bin, "make"), FAKE_MAKE)

    def env(self, **kw):
        e = {"PATH": self.bin, "FAKE_TOOL_LOG": self.log}
        e.update(kw)
        return e

    def run_build(self, env):
        return switchbuild.build(self.src, self.out, self.gen, self.kit, 3, env, os.path.join(self.tmp, "sb.log"))

    def test_no_toolchain(self):
        with self.assertRaises(switchbuild.ToolchainMissing) as cm:
            self.run_build(self.env())
        msg = str(cm.exception)
        for word in ("DEVKITPRO", "docker: not on PATH", "devkitpro.org", switchbuild.DOCKER_IMAGE):
            self.assertIn(word, msg)

    def test_native(self):
        self.fake_devkitpro()
        r = self.run_build(self.env(DEVKITPRO=self.dkp))
        self.assertEqual(r["toolchain"], "native")
        with open(os.path.join(self.out, "ngb-switch.nro"), "rb") as fh:
            self.assertEqual(fh.read(), b"NRO03")   # 2 chunks + recomp_dispatch.c
        made = read(self.log)
        self.assertIn("APP=ngb-switch NGB_GEN_DIR=%s NGB_TOOLKIT_DIR=%s -j3" % (self.gen, self.kit), made)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "tree", "src", "switch", "main.c")))

    def test_native_wins_over_docker_and_wrapper(self):
        self.fake_devkitpro()
        _exe(os.path.join(self.bin, "docker"), FAKE_DOCKER)
        w = _exe(os.path.join(self.tmp, "wrap"), FAKE_MAKE)
        r = self.run_build(self.env(DEVKITPRO=self.dkp, FAKE_DOCKER_UP="1", NGB_SWITCH_BUILD_WRAPPER=w))
        self.assertEqual(r["toolchain"], "native")

    def test_wrapper(self):
        w = _exe(os.path.join(self.tmp, "wrap"), FAKE_MAKE)
        r = self.run_build(self.env(NGB_SWITCH_BUILD_WRAPPER=w))
        self.assertEqual(r["toolchain"], "wrapper")

    def test_docker(self):
        _exe(os.path.join(self.bin, "docker"), FAKE_DOCKER)
        r = self.run_build(self.env(FAKE_DOCKER_UP="1", NGB_DEVKIT_DOCKER_IMAGE="example/devkita64:test"))
        self.assertEqual(r["toolchain"], "docker")
        line = read(self.log).splitlines()[-1]
        for part in ("run --rm --platform linux/amd64", "--user %d:%d " % (os.getuid(), os.getgid()),
                     "--mount type=bind,src=%s,dst=/work " % os.path.join(self.out, "tree"),
                     "--mount type=bind,src=%s,dst=/gen,readonly" % self.gen, "-e DEVKITPRO=/opt/devkitpro", "example/devkita64:test",
                     "make APP=ngb-switch NGB_GEN_DIR=/gen NGB_TOOLKIT_DIR=/toolkit -j3"):
            self.assertIn(part, line)

    def test_docker_refuses_comma_in_path(self):
        _exe(os.path.join(self.bin, "docker"), FAKE_DOCKER)
        self.gen = os.path.join(self.tmp, "ge,n")
        write_gen(self.gen)
        with self.assertRaises(switchbuild.BuildFailed) as cm:
            self.run_build(self.env(FAKE_DOCKER_UP="1"))
        self.assertIn("comma", str(cm.exception))

    def test_docker_daemon_down(self):
        _exe(os.path.join(self.bin, "docker"), FAKE_DOCKER)
        with self.assertRaises(switchbuild.ToolchainMissing) as cm:
            self.run_build(self.env())
        self.assertIn("daemon is not running", str(cm.exception))

    def test_makefile_not_wired_is_checked_first(self):
        with open(os.path.join(self.src, "Makefile"), "w") as fh:
            fh.write("# hello-world only\n")
        with self.assertRaises(switchbuild.NotWired):
            self.run_build(self.env())      # no toolchain either: the wiring answer comes first
        self.assertFalse(os.path.exists(self.log))

    def test_make_failure(self):
        self.fake_devkitpro()
        with self.assertRaises(switchbuild.BuildFailed) as cm:
            self.run_build(self.env(DEVKITPRO=self.dkp, FAKE_MAKE_FAIL="1"))
        self.assertIn("do not paste it publicly", str(cm.exception))

    def test_bad_forced_toolchain(self):
        with self.assertRaises(switchbuild.ToolchainMissing):
            switchbuild.find_toolchain({"NGB_SWITCH_TOOLCHAIN": "nope"})


REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

FAKE_GLSLANG = r'''#!%s
import sys
if sys.argv[1:] == ["--version"]:
    print("Glslang Version: 11:" + __import__("os").environ.get("FAKE_GLSLANG_VERSION", "16.7.0"))
    sys.exit(0)
out = sys.argv[sys.argv.index("-o") + 1]
with open(out, "w") as fh:
    fh.write("// fake spv for " + sys.argv[-1] + "\n")
'''


class SwitchBuildVulkan(unittest.TestCase):
    """`ngb build --vulkan`: NGB_VULKAN=1 for the game make, the NXVK image, SPIR-V headers; synthetic tools only."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-vk-")
        self.bin = os.path.join(self.tmp, "bin")
        os.makedirs(self.bin)
        self.log = os.path.join(self.tmp, "tools.log")
        self.src = os.path.join(self.tmp, "repo")
        files = {
            "Makefile": "# synthetic: compiles $(NGB_GEN_DIR)/*.c\n",
            "src/switch/main.c": "int main(void) { return 0; }\n",
            # The stage loop's shape is what make_spec_combiner.sh rewrites (ADR 0028).
            "src/gfx/shaders/uber_combiner.frag": "#version 450\nin vec4 ngb_in_t0;\n    vec4 fog_color;\n"
                                                  "layout(location = 0) out vec4 ngb_out;\nvoid main() {\n"
                                                  "    for (int s = 0; s < 8; ++s) {\n        if (s >= hdr.x) break;\n"
                                                  "        R[1] = stages[s].c0;\n    }\n}\n",
            "src/pgraph/shaders/pgraph_tex.glsl": "vec4 ngb_sample(int i) { return vec4(0); }\n",
            "src/pgraph/shaders/pgraph.vert": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/pgraph_ff.vert": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/pgraph_vp.vert": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/overlay.vert": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/overlay.frag": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/fsr.vert": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/fsr_easu.frag": "#version 450\nvoid main() {}\n",
            "src/pgraph/shaders/fsr_rcas.frag": "#version 450\nvoid main() {}\n",
        }
        for rel, text in files.items():
            p = os.path.join(self.src, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "w") as fh:
                fh.write(text)
        os.makedirs(os.path.join(self.src, "scripts"))
        for rel in ("scripts/gen-pgraph-spv.sh", "src/pgraph/shaders/make_pgraph_frag.sh",
                    "src/pgraph/shaders/make_spec_combiner.sh", "src/pgraph/shaders/make_pgraph_bump_frag.sh",
                    "src/pgraph/shaders/pgraph_bump.glsl"):
            shutil.copy2(os.path.join(REPO, rel), os.path.join(self.src, rel))
        self.gen = os.path.join(self.tmp, "gen")
        write_gen(self.gen)
        self.kit = os.path.join(self.tmp, "kit")
        os.makedirs(self.kit)
        self.out = os.path.join(self.tmp, "build")
        _exe(os.path.join(self.bin, "docker"), FAKE_DOCKER)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def env(self, **kw):
        e = {"PATH": self.bin + os.pathsep + "/bin" + os.pathsep + "/usr/bin", "FAKE_TOOL_LOG": self.log,
             "FAKE_DOCKER_UP": "1"}
        e.update(kw)
        return e

    def run_build(self, env, vulkan=None):
        notes = []
        r = switchbuild.build(self.src, self.out, self.gen, self.kit, 2, env, os.path.join(self.tmp, "sb.log"),
                              log=notes.append, vulkan=vulkan)
        return r, notes, read(self.log).splitlines()[-1]

    def test_auto_on_when_the_nxvk_image_is_present(self):
        _exe(os.path.join(self.bin, "glslangValidator"), FAKE_GLSLANG)
        r, notes, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE))
        self.assertTrue(r["vulkan"])
        self.assertEqual(r["renderer"], "vulkan")
        self.assertEqual(r["glslang"], "Glslang Version: 11:16.7.0")
        self.assertIn(" %s make APP=ngb-switch " % switchbuild.NXVK_IMAGE, line)
        self.assertIn("NGB_VULKAN=1 NGB_SPV_DIR=spv -j2", line)
        for h in switchbuild.SPV_HEADERS:
            self.assertTrue(os.path.isfile(os.path.join(self.out, "tree", "spv", h)))
        self.assertTrue(any("Vulkan on: NXVK image" in n for n in notes))

    def test_auto_off_with_a_clear_message_when_the_image_is_missing(self):
        r, notes, line = self.run_build(self.env())
        self.assertFalse(r["vulkan"])
        self.assertNotIn("NGB_VULKAN", line)
        self.assertIn(switchbuild.DOCKER_IMAGE, line)
        msg = " ".join(notes)
        self.assertIn("Vulkan off: the NXVK image %s is not present" % switchbuild.NXVK_IMAGE, msg)
        self.assertIn("docker buildx build", msg)

    def test_forced_on_without_the_image_is_toolchain_missing(self):
        with self.assertRaises(switchbuild.ToolchainMissing) as cm:
            self.run_build(self.env(), vulkan=True)
        self.assertIn("docker buildx build --platform linux/amd64 --load -t %s docker/" % switchbuild.NXVK_IMAGE,
                      str(cm.exception))

    def test_env_var_and_no_vulkan(self):
        with self.assertRaises(switchbuild.ToolchainMissing):
            self.run_build(self.env(NGB_VULKAN="1"))
        r, _, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, NGB_VULKAN="1"), vulkan=False)
        self.assertFalse(r["vulkan"])
        self.assertNotIn("NGB_VULKAN", line)

    def test_without_glslang_a_vulkan_build_fails_instead_of_using_the_cpu(self):
        with self.assertRaises(switchbuild.BuildFailed) as cm:
            self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, GLSLANG="/nonexistent/glslang"))
        self.assertIn("never falls back to the CPU renderer silently", str(cm.exception))

    def test_a_shader_build_failure_carries_the_tools_own_output(self):
        with self.assertRaises(switchbuild.BuildFailed) as cm:
            self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, FAKE_DOCKER_GLSLANG="Glslang Version: 11:16.7.0",
                                    FAKE_DOCKER_SPV_FAIL="ERROR: pgraph.frag:12: syntax error"))
        self.assertIn("syntax error", str(cm.exception))

    def test_the_shader_script_is_staged_so_the_container_mounts_only_the_tree(self):
        _, _, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE,
                                             FAKE_DOCKER_GLSLANG="Glslang Version: 11:16.7.0"))
        self.assertTrue(os.path.isfile(os.path.join(self.out, "tree", "scripts", "gen-pgraph-spv.sh")))
        spv_calls = [l for l in read(self.log).splitlines() if "gen-pgraph-spv.sh" in l]
        self.assertTrue(spv_calls)
        self.assertNotIn(os.path.join(self.src, "scripts"), " ".join(spv_calls))

    def test_the_cpu_renderer_is_only_built_on_purpose(self):
        r, notes, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, GLSLANG="/nonexistent/glslang",
                                                 NGB_ALLOW_CPU_RENDERER="1"))
        self.assertTrue(r["vulkan"])
        self.assertEqual(r["renderer"], "cpu")
        self.assertIn("NGB_VULKAN=1 -j2", line)
        self.assertNotIn("NGB_SPV_DIR", line)
        self.assertTrue(any("Vulkan renderer off" in n for n in notes))

    def test_the_image_glslang_compiles_the_shaders_when_it_is_the_pinned_one(self):
        r, notes, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, GLSLANG="/nonexistent",
                                                 FAKE_DOCKER_GLSLANG="Glslang Version: 11:%s" % switchbuild.PINNED_GLSLANG))
        self.assertEqual(r["renderer"], "vulkan")
        self.assertEqual(r["glslang"], "Glslang Version: 11:16.7.0")
        self.assertTrue(any("in the image" in n for n in notes))
        self.assertIn("fake spv from the image", read(os.path.join(self.out, "tree", "spv", "pgraph_vert_spv.h")))

    def test_an_image_with_another_glslang_falls_back_to_the_host_pin_check(self):
        _exe(os.path.join(self.bin, "glslangValidator"), FAKE_GLSLANG)
        r, notes, _ = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE,
                                              FAKE_DOCKER_GLSLANG="Glslang Version: 11:15.0.0"))
        self.assertEqual(r["renderer"], "vulkan")
        self.assertTrue(any("in the host" in n for n in notes))

    def test_unpinned_host_glslang_is_refused_with_a_clear_message(self):
        _exe(os.path.join(self.bin, "glslangValidator"), FAKE_GLSLANG)
        r, notes, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE,
                                                 FAKE_GLSLANG_VERSION="15.9.1", NGB_ALLOW_CPU_RENDERER="1"))
        self.assertEqual(r["renderer"], "cpu")
        self.assertNotIn("NGB_SPV_DIR", line)
        msg = " ".join(notes)
        self.assertIn("only generated with the pinned %s" % switchbuild.PINNED_GLSLANG, msg)
        self.assertIn("NGB_ALLOW_UNPINNED_GLSLANG=1", msg)
        self.assertIn("rebuild it", msg)             # the image has none either
        r, _, line = self.run_build(self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE, FAKE_GLSLANG_VERSION="15.9.1",
                                             NGB_ALLOW_UNPINNED_GLSLANG="1"))
        self.assertEqual(r["renderer"], "vulkan")
        self.assertIn("NGB_SPV_DIR=spv", line)

    def test_pin_match_is_exact(self):
        for ok in ("Glslang Version: 11:16.7.0", "16.7.0"):
            self.assertTrue(switchbuild.glslang_is_pinned(ok))
        for bad in ("Glslang Version: 11:16.7.01", "Glslang Version: 11:116.7.0", "Glslang Version: 11:16.7.0.1",
                    "Glslang Version: synthetic", "", None):
            self.assertFalse(switchbuild.glslang_is_pinned(bad))
        dockerfile = read(os.path.join(REPO, "docker", "Dockerfile"))
        self.assertIn("ARG GLSLANG_TAG=%s" % switchbuild.PINNED_GLSLANG, dockerfile)   # the two pins move together

    def test_explicit_image_is_respected(self):
        r, notes, line = self.run_build(self.env(NGB_DEVKIT_DOCKER_IMAGE="example/devkita64:test",
                                                 FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE))
        self.assertFalse(r["vulkan"])
        self.assertIn("example/devkita64:test make", line)
        r, _, line = self.run_build(self.env(NGB_DEVKIT_DOCKER_IMAGE="my/nxvk:1", NGB_ALLOW_CPU_RENDERER="1"), vulkan=True)
        self.assertTrue(r["vulkan"])
        self.assertIn("my/nxvk:1 make", line)

    def test_native_uses_nxvk_pc(self):
        dkp = os.path.join(self.tmp, "dkp")
        for rel in ("devkitA64/bin/aarch64-none-elf-gcc", "libnx/switch_rules"):
            os.makedirs(os.path.dirname(os.path.join(dkp, rel)), exist_ok=True)
            open(os.path.join(dkp, rel), "w").close()
        _exe(os.path.join(self.bin, "make"), FAKE_MAKE)
        r, notes, line = self.run_build(self.env(DEVKITPRO=dkp, GLSLANG="/nonexistent"))
        self.assertFalse(r["vulkan"])
        pc = os.path.join(dkp, "portlibs/switch/lib/pkgconfig/nxvk.pc")
        os.makedirs(os.path.dirname(pc))
        open(pc, "w").close()
        r, notes, line = self.run_build(self.env(DEVKITPRO=dkp, GLSLANG="/nonexistent", NGB_ALLOW_CPU_RENDERER="1"))
        self.assertTrue(r["vulkan"])
        self.assertIn("NGB_VULKAN=1", line)

    def test_fingerprint_follows_what_auto_finds(self):
        off = switchbuild.vulkan_fingerprint(None, self.env())
        on = switchbuild.vulkan_fingerprint(None, self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE,
                                                           GLSLANG="/nonexistent/glslang"))
        self.assertEqual((off["auto"], on["auto"]), (False, True))
        self.assertEqual(switchbuild.vulkan_fingerprint(False, self.env()), {"want": False})
        _exe(os.path.join(self.bin, "glslangValidator"), FAKE_GLSLANG)
        with_glslang = switchbuild.vulkan_fingerprint(None, self.env(FAKE_DOCKER_IMAGES=switchbuild.NXVK_IMAGE))
        self.assertEqual(with_glslang["glslang"], "Glslang Version: 11:16.7.0")
        self.assertIsNone(on["glslang"])

    def test_cli_flags(self):
        p = cli.build_parser()
        self.assertIsNone(p.parse_args(["build", "--input", "x"]).vulkan)
        self.assertTrue(p.parse_args(["build", "--input", "x", "--vulkan"]).vulkan)
        self.assertFalse(p.parse_args(["build", "--input", "x", "--no-vulkan"]).vulkan)
        with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
            p.parse_args(["build", "--input", "x", "--vulkan", "--no-vulkan"])


class DriverEndToEnd(unittest.TestCase):
    """`ngb build` through apply-annotations and switch-build on the fake toolkit and a fake devkitPro."""

    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-e2e-")
        self.iso = os.path.join(self.tmp, "mydisc.iso")
        with open(self.iso, "wb") as fh:
            fh.write(sx.build(sx.sample_tree(sxbe.build())))
        self.hashes = os.path.join(self.tmp, "hashes.md")
        with open(self.hashes, "w") as fh:
            fh.write(HEADER + EMPTY_ROW)
        archive = os.path.join(self.tmp, tk.archive_name())
        sha = tk.build_tarball(archive, extra=tk.fake_toolkit_members())
        self.lock = tk.write_lock(os.path.join(self.tmp, "recompiler.lock"), tk.lock_doc(archive, sha))
        self.out = os.path.join(self.tmp, "work")
        self.src = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(self.src, "src"))
        with open(os.path.join(self.src, "Makefile"), "w") as fh:
            fh.write("# synthetic: NGB_GEN_DIR\n")
        self.bin = os.path.join(self.tmp, "bin")
        os.makedirs(self.bin)
        _exe(os.path.join(self.bin, "make"), FAKE_MAKE)

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_build(self, **env):
        e = {"NGB_LOCAL": os.path.join(self.tmp, "local"), "NGB_TOOLKIT_PYTHON": sys.executable,
             "PATH": self.bin + os.pathsep + os.path.dirname(sys.executable), "NGB_BUILD_JOBS": "2"}
        e.update(env)
        o = build.Options(input=self.iso, out=self.out, hashes=self.hashes, lock=self.lock,
                          cache=os.path.join(self.tmp, "cache"), annotations_root=os.path.join(self.tmp, "ann"), allow_no_annotations=True,
                          accept_unknown=True, switch_src=self.src, env=e, until="switch-build")
        buf = io.StringIO()
        return build.run(o, out=buf), buf.getvalue()

    def test_toolchain_missing_exit_code_then_resume(self):
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_TOOLCHAIN, text)
        self.assertIn("TOOLCHAIN MISSING", text)
        with open(os.path.join(self.out, build.STATE_FILE)) as fh:
            st = json.load(fh)["stages"]
        self.assertEqual(st["apply-annotations"]["status"], "done")
        self.assertEqual(st["switch-build"]["status"], "no-toolchain")
        dkp = os.path.join(self.tmp, "dkp")
        for rel in ("devkitA64/bin/aarch64-none-elf-gcc", "libnx/switch_rules"):
            os.makedirs(os.path.dirname(os.path.join(dkp, rel)), exist_ok=True)
            open(os.path.join(dkp, rel), "w").close()
        code, text = self.run_build(DEVKITPRO=dkp)
        self.assertEqual(code, 0, text)
        self.assertIn("apply-annotations: up to date, skipped", text)
        self.assertTrue(os.path.isfile(os.path.join(self.out, "build", "ngb-switch.nro")))


class ToolkitIsolation(unittest.TestCase):
    def test_child_env_drops_python_and_pip_variables(self):
        env = {"PATH": "/bin", "PYTHONPATH": "/evil", "PYTHONSTARTUP": "x", "PIP_INDEX_URL": "http://x", "HOME": "/h"}
        self.assertEqual(toolkit.clean_env(env), {"PATH": "/bin", "HOME": "/h"})

    def test_venv_install_is_hash_locked_and_isolated(self):
        calls = []

        def run(cmd, **kw):
            calls.append((cmd, kw.get("env")))
            if "venv" in cmd and "-m" in cmd and cmd[cmd.index("-m") + 1] == "venv":
                py = toolkit._venv_python(cmd[-1])
                os.makedirs(os.path.dirname(py), exist_ok=True)
                open(py, "w").close()
            if cmd[1:3] == ["-I", "-c"]:
                return subprocess.CompletedProcess(cmd, 0, stdout="3 12\n")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        tmp = tempfile.mkdtemp()
        try:
            py = toolkit.ensure_python(tmp, "kit@0", {"PIP_INDEX_URL": "http://evil", "PATH": "/bin"}, False,
                                       lambda m: None, run=run, which={"python3.12": "/x/py"}.get)
            pip = [c for c in calls if "pip" in c[0]][0]
            for flag in ("--require-hashes", "--isolated", "--only-binary=:all:", "-r", toolkit.REQUIREMENTS_FILE):
                self.assertIn(flag, pip[0])
            self.assertNotIn("PIP_INDEX_URL", pip[1])
            self.assertEqual(pip[0][1], "-I")
            # second call reuses the stamped virtualenv
            calls.clear()
            self.assertEqual(toolkit.ensure_python(tmp, "kit@0", {}, True, lambda m: None, run=run), py)
            self.assertEqual(calls, [])
        finally:
            shutil.rmtree(tmp)

    def test_requirements_file_pins_capstone_with_hashes(self):
        text = read(toolkit.REQUIREMENTS_FILE)
        self.assertIn(toolkit.REQUIREMENTS[0], text)
        self.assertGreaterEqual(text.count("--hash=sha256:"), 6)


class CacheWall(unittest.TestCase):
    def test_ngb_cache_inside_repo_is_refused(self):
        from ngbtool import paths
        tmp = tempfile.mkdtemp()
        try:
            o = build.Options(input=os.path.join(tmp, "x.iso"), out=os.path.join(tmp, "out"),
                              env={"NGB_CACHE": os.path.join(paths.REPO_ROOT, "cache")})
            buf = io.StringIO()
            self.assertEqual(build.run(o, out=buf), build.EXIT_REFUSED)
            self.assertIn("cache folder", buf.getvalue())
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main()
