import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from ngbtool import doctor  # noqa: E402

DKP = "/opt/devkitpro"
DKP_FILES = {
    DKP + "/devkitA64/bin/aarch64-none-elf-gcc",
    DKP + "/libnx/lib/libnx.a",
    DKP + "/libnx/switch.specs",
    DKP + "/tools/bin/elf2nro",
    DKP + "/tools/bin/nacptool",
}


def machine(tools=(), env=None, files=(), py=(3, 12), modules=(), free=100.0, mem=(16.0, 10.0), toolkit_py=None,
            docker="ok"):
    return doctor.Probe(
        which=lambda n: "/usr/bin/" + n if n in tools else None,
        env=dict(env or {}),
        exists=lambda p: p in set(files),
        python_version=py,
        has_module=lambda m: m in modules,
        free_gb=lambda p: free,
        memory_gb=lambda: mem,
        toolkit_python=lambda: toolkit_py,
        docker_state=lambda path, image: docker,
    )


def by_name(checks):
    return {(c.stage, c.name): c for c in checks}


class Doctor(unittest.TestCase):
    def test_discover_provisions_python_and_capstone(self):
        # doctor runs under Python 3.9 without capstone, but discover can build its virtualenv from a 3.12.
        c = by_name(doctor.run_checks(machine(py=(3, 9), toolkit_py="/x/python3.12"), stages=["recomp"]))
        self.assertEqual(c[("recomp", "python>=3.10")].status, doctor.OK)
        self.assertIn("/x/python3.12", c[("recomp", "python>=3.10")].detail)
        self.assertEqual(c[("recomp", "capstone")].status, doctor.OK)
        self.assertIn("hash-locked", c[("recomp", "capstone")].detail)
        c = by_name(doctor.run_checks(machine(py=(3, 12)), stages=["recomp"]))
        self.assertEqual(c[("recomp", "capstone")].status, doctor.OK)
        c = by_name(doctor.run_checks(machine(py=(3, 9), env={"NGB_TOOLKIT_PYTHON": "/p"}), stages=["recomp"]))
        self.assertEqual(c[("recomp", "python>=3.10")].status, doctor.OK)
        self.assertEqual(c[("recomp", "capstone")].status, doctor.WARN)

    def test_docker_states_are_told_apart(self):
        for state, status, word in (("ok", doctor.OK, "present"), ("down", doctor.WARN, "not running"),
                                    ("no-image", doctor.WARN, "not pulled")):
            c = by_name(doctor.run_checks(machine(tools=("docker",), docker=state), stages=["switch"]))
            self.assertEqual(c[("switch", "docker")].status, status, state)
            self.assertIn(word, c[("switch", "docker")].detail)
        c = by_name(doctor.run_checks(machine(), stages=["switch"]))
        self.assertIn("not found", c[("switch", "docker")].detail)

    def test_complete_machine_passes(self):
        p = machine(tools=("git", "cmake", "ninja", "clang", "docker"), env={"DEVKITPRO": DKP},
                    files=DKP_FILES, modules=("capstone",))
        checks = doctor.run_checks(p)
        self.assertEqual([c for c in checks if c.status != doctor.OK], [])
        self.assertEqual(doctor.exit_code(checks), 0)

    def test_bare_machine_fails_with_hints(self):
        checks = doctor.run_checks(machine(py=(3, 9), free=3.0))
        c = by_name(checks)
        self.assertEqual(c[("verify", "python")].status, doctor.OK)
        self.assertEqual(c[("recomp", "python>=3.10")].status, doctor.FAIL)
        self.assertEqual(c[("recomp", "capstone")].status, doctor.WARN)   # discover installs it
        self.assertEqual(c[("recomp", "ninja")].status, doctor.WARN)  # optional
        self.assertEqual(c[("recomp", "disk")].status, doctor.WARN)
        self.assertEqual(c[("switch", "DEVKITPRO")].status, doctor.FAIL)
        self.assertIn("devkitpro.org", c[("switch", "DEVKITPRO")].hint)
        self.assertEqual(doctor.exit_code(checks), 1)
        self.assertIn("failed", doctor.format_report(checks))

    def test_partial_devkitpro(self):
        files = DKP_FILES - {DKP + "/tools/bin/elf2nro"}
        c = by_name(doctor.run_checks(machine(env={"DEVKITPRO": DKP}, files=files), stages=["switch"]))
        self.assertEqual(c[("switch", "elf2nro")].status, doctor.FAIL)
        self.assertIn("switch-tools", c[("switch", "elf2nro")].hint)
        self.assertEqual(c[("switch", "libnx")].status, doctor.OK)

    def test_stage_filter_and_compiler_fallback(self):
        checks = doctor.run_checks(machine(tools=("gcc",)), stages=["recomp"])
        self.assertTrue(all(c.stage == "recomp" for c in checks))
        self.assertEqual(by_name(checks)[("recomp", "clang")].status, doctor.OK)

    def test_docker_mentioned_when_no_devkitpro(self):
        c = by_name(doctor.run_checks(machine(tools=("docker",)), stages=["switch"]))
        self.assertIn("Docker", c[("switch", "DEVKITPRO")].hint)

    def test_docker_alone_is_a_warning_not_a_failure(self):
        c = by_name(doctor.run_checks(machine(tools=("docker",)), stages=["switch"]))
        self.assertEqual(c[("switch", "DEVKITPRO")].status, doctor.WARN)
        self.assertEqual(c[("switch", "docker")].status, doctor.OK)
        c = by_name(doctor.run_checks(machine(), stages=["switch"]))
        self.assertEqual(c[("switch", "DEVKITPRO")].status, doctor.FAIL)
        self.assertIn("Docker", c[("switch", "DEVKITPRO")].hint)

    def test_memory(self):
        c = by_name(doctor.run_checks(machine(mem=(4.0, 1.5)), stages=["recomp"]))
        self.assertEqual(c[("recomp", "memory")].status, doctor.WARN)
        self.assertIn("NGB_BUILD_JOBS=1", c[("recomp", "memory")].detail)
        c = by_name(doctor.run_checks(machine(mem=(None, None)), stages=["recomp"]))
        self.assertEqual(c[("recomp", "memory")].status, doctor.WARN)
        c = by_name(doctor.run_checks(machine(mem=(32.0, None)), stages=["recomp"]))
        self.assertEqual(c[("recomp", "memory")].status, doctor.OK)
        self.assertEqual(doctor.suggested_jobs(9.0, cpus=8), 4)
        self.assertEqual(doctor.suggested_jobs(0.5, cpus=8), 1)
        self.assertEqual(doctor.suggested_jobs(100.0, cpus=6), 6)

    def test_work_folder_inside_repo_fails(self):
        from ngbtool import paths
        c = by_name(doctor.run_checks(machine(), stages=["recomp"], work_dir=paths.REPO_ROOT))
        self.assertEqual(c[("recomp", "work folder")].status, doctor.FAIL)
        c = by_name(doctor.run_checks(machine(env={"NGB_LOCAL": "/nonexistent/ngb-local"}), stages=["recomp"]))
        self.assertEqual(c[("recomp", "work folder")].status, doctor.OK)

    def test_real_memory_probe_shape(self):
        total, avail = doctor._memory_gb()
        if total is not None:
            self.assertGreater(total, 0.1)
        if avail is not None:
            self.assertGreaterEqual(avail, 0)

    def test_real_probe_runs(self):
        checks = doctor.run_checks(doctor.Probe(), stages=["verify"])
        self.assertEqual(len(checks), 1)


if __name__ == "__main__":
    unittest.main()
