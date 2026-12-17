"""discover and lift (RECOMP_PIPELINE.md stages 6 and 7) against a fake toolkit authored in synthetic_toolkit.py.

No real toolkit, no network, no game data: the fake modules take the same command lines as xboxrecomp's tools and
write small made-up files. NGB_TOOLKIT_PYTHON points them at this interpreter, so no virtualenv is made.
"""
import io
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import build, fetch, toolkit  # noqa: E402
from tests import synthetic_toolkit as tk, synthetic_xbe as sxbe, synthetic_xiso as sx  # noqa: E402
from tests.test_build import EMPTY_ROW, HEADER  # noqa: E402


class ToolkitStages(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="ngb-kit-")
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
        self.cache = os.path.join(self.tmp, "cache")
        self.ann = os.path.join(self.tmp, "annotations")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def run_build(self, env=None, **kw):
        e = {"NGB_LOCAL": os.path.join(self.tmp, "local"), "NGB_TOOLKIT_PYTHON": sys.executable, "NGB_SWITCH_TOOLCHAIN": "wrapper",
             "PATH": os.environ.get("PATH", "")}
        e.update(env or {})
        base = dict(input=self.iso, out=self.out, hashes=self.hashes, lock=self.lock, cache=self.cache,
                    annotations_root=self.ann, allow_no_annotations=True, accept_unknown=True, env=e)
        base.update(kw)
        out = io.StringIO()
        return build.run(build.Options(**base), out=out), out.getvalue()

    def state(self):
        with open(os.path.join(self.out, build.STATE_FILE)) as fh:
            return json.load(fh)["stages"]

    def test_discover_lift_and_apply_then_stop_at_switch_build(self):
        code, text = self.run_build()
        self.assertEqual(code, build.EXIT_TOOLCHAIN, text)
        st = self.state()
        self.assertEqual(st["discover"]["status"], "done", text)
        self.assertEqual(st["discover"]["outputs"]["functions"], 2)
        self.assertEqual(st["discover"]["outputs"]["vtable_seeds"], 0)
        self.assertEqual(st["discover"]["outputs"]["table_seeds"], 0)
        self.assertEqual(st["lift"]["status"], "done", text)
        self.assertEqual(st["lift"]["outputs"]["translated"], 2)
        self.assertEqual(st["lift"]["outputs"]["c_files"], 1)
        self.assertEqual(st["apply-annotations"]["status"], "done")
        self.assertEqual(st["apply-annotations"]["outputs"]["functions"], 2)
        self.assertEqual(st["switch-build"]["status"], "no-toolchain")
        self.assertTrue(os.path.isfile(os.path.join(self.out, "gen", "recomp_0000.c")))
        self.assertTrue(os.path.isfile(os.path.join(self.out, "analysis", "default_analysis.json")))
        # the toolkit wrote nothing into its own cached tree (no __pycache__, no tools/*/output)
        kit = st["fetch-recompiler"]["outputs"]["toolkit"]
        src = fetch.load_lock(self.lock).get(None)
        self.assertEqual(fetch.tree_digest(kit), src.tree_sha256 or fetch.tree_digest(kit))
        for dirpath, dirnames, _ in os.walk(kit):
            self.assertNotIn("__pycache__", dirnames, dirpath)
            self.assertNotIn("output", dirnames, dirpath)
        self.assertIsNotNone(fetch.verify_cached(src, self.cache))
        # a re-run skips both
        code, text = self.run_build()
        self.assertIn("discover: up to date, skipped", text)
        self.assertIn("lift: up to date, skipped", text)

    def test_annotation_seeds_and_manual_functions_reach_the_toolkit(self):
        row = "| NTSC-U | 4E470001 | 1 | 1 | default.xbe | TODO | TODO | TODO | - | - |\n"
        with open(self.hashes, "w") as fh:
            fh.write(HEADER + row)
        d = os.path.join(self.ann, "ntsc-u-1")
        os.makedirs(d)
        with open(os.path.join(d, "target.json"), "w") as fh:
            json.dump({"region": "NTSC-U", "version": "1", "sha256_row": "TODO"}, fh)
        with open(os.path.join(d, "functions.json"), "w") as fh:
            json.dump([{"va": "0x00012000", "source": "manual"}], fh)
        with open(os.path.join(d, "icall_targets.json"), "w") as fh:
            json.dump([{"start": "0x00013000", "source": "feedback"}], fh)
        with open(os.path.join(d, "manual_functions.json"), "w") as fh:
            json.dump([{"va": "0x00011040", "replaced_by": "src/game/x.c:ngb_x", "reason": "hand-written"}], fh)
        code, text = self.run_build(until="lift")
        self.assertEqual(code, 0, text)
        st = self.state()
        self.assertEqual(st["discover"]["outputs"]["seed_files"], 2)
        self.assertEqual(st["discover"]["outputs"]["functions"], 4)
        self.assertEqual(st["lift"]["outputs"]["translated"], 3)   # one replaced by hand-written code
        self.assertTrue(st["lift"]["outputs"]["manual"])

    def test_toolkit_failure_is_reported_and_resumable(self):
        code, text = self.run_build(env={"NGB_FAKE_FAIL": "disasm"})
        self.assertEqual(code, build.EXIT_FAILED, text)
        self.assertIn("tools.disasm failed", text)
        self.assertIn("do not paste it publicly", text)
        self.assertEqual(self.state()["discover"]["status"], "failed")
        self.assertTrue(os.path.isfile(os.path.join(self.out, "logs", "discover-toolkit.log")))
        code, text = self.run_build()
        self.assertIn("parse: up to date, skipped", text)
        self.assertEqual(self.state()["lift"]["status"], "done", text)

    def test_stale_chunks_are_pruned(self):
        os.makedirs(os.path.join(self.out, "gen"))
        stale = os.path.join(self.out, "gen", "recomp_0007.c")
        with open(stale, "w") as fh:
            fh.write("/* left by a larger earlier lift */\n")
        self.run_build(until="lift")
        self.assertFalse(os.path.exists(stale))
        self.assertEqual(self.state()["lift"]["outputs"]["pruned"], 1)


class VtablePaddingSeeds(unittest.TestCase):
    """A vtable slot's method that disasm folded into the int3 run after the function before it (synthetic bytes)."""

    # 0x11000: push ebp; mov ebp,esp; pop ebp; ret; int3 x4 | 0x11008: sub esp,8; ret | 0x1100C: int3 x4 |
    # 0x11010: mov eax,ecx; ret (in the middle of nothing: preceded by ret, not padding)
    TEXT = bytes([0x55, 0x89, 0xE5, 0x5D, 0xC3, 0xCC, 0xCC, 0xCC, 0x83, 0xEC, 0x08, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC,
                  0x8B, 0xC1, 0xC3, 0x90])

    def byte_at(self, va):
        off = va - sxbe.TEXT_VA
        return self.TEXT[off] if 0 <= off < len(self.TEXT) else None

    def test_only_unknown_vtable_starts_after_padding(self):
        identified = [
            {"start": "0x00011008", "method": "vtable_thunk"},   # after int3 padding: seeded
            {"start": "0x00011008", "method": "vtable_scan"},    # duplicate: once
            {"start": "0x00011011", "method": "vtable_thunk"},   # mid-instruction, after a code byte: not seeded
            {"start": "0x0001100D", "method": "vtable_thunk"},   # inside the padding itself: not seeded
            {"start": "0x00011000", "method": "vtable_ctor"},    # already discovered: not seeded
            {"start": "0x00011010", "method": "none"},           # not from a vtable: not seeded
            {"start": "0x00011010", "method": "vtable_thunk"},   # after padding: seeded
            {"start": "0x00013000", "method": "vtable_thunk"},   # outside code: not seeded
            {"start": "bogus", "method": "vtable_thunk"},
        ]
        seeds = toolkit.vtable_padding_seeds(identified, [{"start": "0x00011000"}], self.byte_at)
        self.assertEqual([s["start"] for s in seeds], ["0x00011008", "0x00011010"])

    def test_reads_code_bytes_from_the_xbe(self):
        tmp = tempfile.mkdtemp(prefix="ngb-vt-")
        try:
            x = os.path.join(tmp, "default.xbe")
            with open(x, "wb") as fh:
                fh.write(sxbe.build(text=self.TEXT))
            d, f = os.path.join(tmp, "disasm"), os.path.join(tmp, "func_id")
            os.makedirs(d)
            os.makedirs(f)
            with open(os.path.join(d, "functions.json"), "w") as fh:
                json.dump([{"start": "0x00011000"}], fh)
            with open(os.path.join(f, "identified_functions.json"), "w") as fh:
                json.dump([{"start": "0x00011008", "method": "vtable_thunk"},
                           {"start": "0x00012004", "method": "vtable_thunk"}], fh)   # .rdata: not code
            self.assertEqual([s["start"] for s in build._vtable_seeds(x, d, f)], ["0x00011008"])
            self.assertEqual(build._vtable_seeds(os.path.join(tmp, "missing.xbe"), d, f), [])
        finally:
            shutil.rmtree(tmp)


class CallTableSeeds(unittest.TestCase):
    """An opcode handler reached only as `call [reg*4 + table]` and folded into int3 padding (synthetic bytes).

    The pattern behind the zpack v2 G3 movie-run abort: a script interpreter calls its handlers through a table of
    function pointers indexed by the opcode; a handler with no direct call had no lifted body, the icall miss
    returned 0 and the interpreter went off the rails. func_id need not classify the table as a vtable.
    """

    # 0x11000: ret (known function) | int3 | 0x11002 handler A: ret | 0x11003 (after a code byte, not padding): ret |
    # int3 | 0x11005 handler D: ret | int3 x2 | 0x11008: the table {A, 0x11000, 0x11003, A} then a non-code dword
    # (end of the table) and D, which is therefore never read
    TABLE_VA = sxbe.TEXT_VA + 8
    TEXT = bytes([0xC3, 0xCC, 0xC3, 0xC3, 0xCC, 0xC3, 0xCC, 0xCC]) + b"".join(
        v.to_bytes(4, "little") for v in (0x11002, 0x11000, 0x11003, 0x11002, 0x00400000, 0x11005))
    ASM = [
        "  0x00011100  ff1495%s          call     dword ptr [edx*4 + 0x%x]   \n" % ("00" * 4, TABLE_VA),
        "  0x00011110  ff2485%s          jmp      dword ptr [eax*4 + 0x11040]   \n" % ("00" * 4),   # switch: ignored
        "  0x00011120  ff94aca0000000          call     dword ptr [esp + ebp*4 + 0xa0] \n",          # stack: ignored
    ]

    def byte_at(self, va):
        off = va - sxbe.TEXT_VA
        return self.TEXT[off] if 0 <= off < len(self.TEXT) else None

    def read32(self, va):
        off = va - sxbe.TEXT_VA
        return int.from_bytes(self.TEXT[off:off + 4], "little") if 0 <= off and off + 4 <= len(self.TEXT) else None

    def test_tables_from_the_listing(self):
        self.assertEqual(toolkit.call_tables(self.ASM), [self.TABLE_VA])

    def test_unknown_entries_after_padding_up_to_the_first_non_code_dword(self):
        seeds = toolkit.call_table_seeds([self.TABLE_VA], [{"start": "0x00011000"}], self.read32, self.byte_at)
        self.assertEqual(seeds, [{"start": "0x00011002",
                                  "note": "ngb discover: indexed call-table entry after int3 padding"}])
        known = [{"start": "0x00011000"}, {"start": "0x00011002"}]
        self.assertEqual(toolkit.call_table_seeds([self.TABLE_VA], known, self.read32, self.byte_at), [])
        # The walk starts at the table address the call names; D sits past the end marker but is reachable here.
        self.assertEqual([s["start"] for s in toolkit.call_table_seeds([self.TABLE_VA + 20], [], self.read32,
                                                                        self.byte_at)], ["0x00011005"])
        self.assertEqual(toolkit.call_table_seeds([self.TABLE_VA + 4], known, self.read32, self.byte_at,
                                                  max_entries=1), [])

    def test_reads_the_xbe_and_the_disasm_listing(self):
        tmp = tempfile.mkdtemp(prefix="ngb-ct-")
        try:
            x = os.path.join(tmp, "default.xbe")
            with open(x, "wb") as fh:
                fh.write(sxbe.build(text=self.TEXT))
            d = os.path.join(tmp, "disasm")
            os.makedirs(os.path.join(d, "asm"))
            with open(os.path.join(d, "functions.json"), "w") as fh:
                json.dump([{"start": "0x00011000"}], fh)
            self.assertEqual(build._call_table_seeds(x, d), [])          # no listing: nothing
            with open(os.path.join(d, "asm", ".text.asm"), "w") as fh:
                fh.writelines(self.ASM)
            self.assertEqual([s["start"] for s in build._call_table_seeds(x, d)], ["0x00011002"])
            self.assertEqual(build._call_table_seeds(os.path.join(tmp, "missing.xbe"), d), [])
        finally:
            shutil.rmtree(tmp)


class Python(unittest.TestCase):
    def fake_run(self, versions, uv_path=None):
        def run(cmd, **kw):
            if cmd[1:3] == ["python", "find"]:
                return subprocess.CompletedProcess(cmd, 0 if uv_path else 1, stdout=(uv_path or "") + "\n")
            v = versions.get(cmd[0])
            return subprocess.CompletedProcess(cmd, 0 if v else 1, stdout=("%d %d\n" % v) if v else "")
        return run

    def test_finds_first_new_enough_python(self):
        which = {"python3.12": "/x/py312", "python3": "/x/py39"}.get
        run = self.fake_run({"/x/py312": (3, 12), "/x/py39": (3, 9)})
        self.assertEqual(toolkit.find_python(which, run), "/x/py312")

    def test_falls_back_to_uv_then_none(self):
        which = {"python3": "/x/py39", "uv": "/x/uv"}.get
        self.assertEqual(toolkit.find_python(which, self.fake_run({"/x/py39": (3, 9), "/u/py": (3, 13)}, "/u/py")),
                         "/u/py")
        self.assertIsNone(toolkit.find_python({"python3": "/x/py39"}.get, self.fake_run({"/x/py39": (3, 9)})))

    def test_offline_without_venv_fails_and_forced_python_wins(self):
        tmp = tempfile.mkdtemp()
        try:
            with self.assertRaises(toolkit.ToolkitError) as cm:
                toolkit.ensure_python(tmp, "kit@0", {}, True, lambda m: None)
            self.assertIn("offline", str(cm.exception))
            self.assertEqual(toolkit.ensure_python(tmp, "kit@0", {"NGB_TOOLKIT_PYTHON": "/p"}, True, lambda m: None),
                             "/p")
            with self.assertRaises(toolkit.ToolkitError):
                toolkit.ensure_python(tmp, "kit@0", {}, False, lambda m: None, run=self.fake_run({}),
                                      which=lambda n: None)
        finally:
            shutil.rmtree(tmp)


if __name__ == "__main__":
    unittest.main()
