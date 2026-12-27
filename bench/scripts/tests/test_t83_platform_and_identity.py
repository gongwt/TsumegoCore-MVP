"""T8.3 platform runner, compiler identity, default-stack tool and CI guardrail unit tests."""
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))

import measure_stack  # noqa: E402
import run_cmake_preset as rcp  # noqa: E402


def make_fake_pe32(path: pathlib.Path, reserve: int = 0x100000, commit: int = 0x1000) -> pathlib.Path:
    buf = bytearray(4096)
    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 0x3C, 0x80)
    buf[0x80:0x84] = b"PE\0\0"
    opt = 0x80 + 24
    struct.pack_into("<H", buf, opt, 0x20B)
    struct.pack_into("<Q", buf, opt + 72, reserve)
    struct.pack_into("<Q", buf, opt + 80, commit)
    path.write_bytes(bytes(buf))
    return path


class CompilerIdentityTest(unittest.TestCase):
    def write_case(self, root: pathlib.Path, outer: str, vcpkg_found: str | None,
                   use_vcpkg: bool = True, use_hash_cache: bool = False) -> pathlib.Path:
        bdir = root / "build"
        (bdir / "vcpkg_installed" / "vcpkg").mkdir(parents=True, exist_ok=True)
        toolchain = "C:/vcpkg/scripts/buildsystems/vcpkg.cmake" if use_vcpkg else ""
        cache = [
            f"CMAKE_CXX_COMPILER:FILEPATH={outer}",
            f"CMAKE_TOOLCHAIN_FILE:FILEPATH={toolchain}",
        ]
        if use_vcpkg:
            cache.append("VCPKG_TARGET_TRIPLET:STRING=x64-windows")
        (bdir / "CMakeCache.txt").write_text("\n".join(cache) + "\n", encoding="utf-8")
        log_lines = []
        if vcpkg_found is not None:
            log_lines.append(f"Compiler found: {vcpkg_found}")
        (bdir / "vcpkg-manifest-install.log").write_text("\n".join(log_lines) + "\n", encoding="utf-8")
        if use_hash_cache and vcpkg_found is not None:
            (bdir / "vcpkg_installed" / "vcpkg" / "compiler-file-hash-cache.json").write_text(
                json.dumps({vcpkg_found: "a" * 40}), encoding="utf-8")
        return bdir

    def test_non_vcpkg_toolchain_skips_vcpkg_check(self):
        with tempfile.TemporaryDirectory() as d:
            bdir = self.write_case(pathlib.Path(d), "C:/clang/bin/clang++.exe", None, use_vcpkg=False)
            self.assertEqual(rcp.compiler_identity_errors(bdir), [])

    def test_matching_compiler_passes(self):
        with tempfile.TemporaryDirectory() as d:
            cl = "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe"
            bdir = self.write_case(pathlib.Path(d), cl.replace("/", "\\"), cl)
            self.assertEqual(rcp.compiler_identity_errors(bdir), [])

    def test_windows_path_spellings_are_normalized_on_every_host(self):
        long = "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe"
        windows_normcase = rcp.ntpath.normcase
        with mock.patch.object(rcp.os.path, "normcase", side_effect=lambda p: p), \
                mock.patch.object(rcp.ntpath, "normcase", new=windows_normcase), \
                mock.patch.object(rcp.Path, "resolve", side_effect=lambda self: self):
            self.assertEqual(rcp.norm_path_key(long), rcp.norm_path_key(long.replace("/", "\\")))
            self.assertEqual(rcp.norm_path_key(long), rcp.norm_path_key(long.upper()))
            self.assertEqual(rcp.norm_path_key("C:/VS/2022/../2022/cl.exe"), rcp.norm_path_key("c:\\vs\\2022\\cl.exe"))

    def test_vs18_ports_with_vs2022_outer_compiler_rejected(self):
        with tempfile.TemporaryDirectory() as d:
            outer = "C:/Program Files/Microsoft Visual Studio/2022/Community/VC/Tools/MSVC/14.44.35207/bin/Hostx64/x64/cl.exe"
            ports = "C:/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.52.37025/bin/Hostx64/x64/cl.exe"
            bdir = self.write_case(pathlib.Path(d), outer, ports)
            errors = rcp.compiler_identity_errors(bdir)
            self.assertTrue(errors)
            self.assertIn("differs from vcpkg port compiler set", errors[0])

    def test_hash_cache_alone_proves_port_compiler_on_cached_run(self):
        with tempfile.TemporaryDirectory() as d:
            cl = "C:/VS/2022/cl.exe"
            bdir = self.write_case(pathlib.Path(d), cl, cl, use_hash_cache=True)
            (bdir / "vcpkg-manifest-install.log").write_text("All requested installations completed.\n", encoding="utf-8")
            self.assertEqual(rcp.compiler_identity_errors(bdir), [])

    def test_missing_identity_evidence_fails_closed(self):
        with tempfile.TemporaryDirectory() as d:
            bdir = self.write_case(pathlib.Path(d), "C:/VS/cl.exe", None)
            self.assertTrue(rcp.compiler_identity_errors(bdir))

    def test_same_windows_compiler_file_through_hardlink_alias_passes(self):
        import os
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            actual = root / "MSVC" / "cl.exe"
            actual.parent.mkdir()
            actual.write_bytes(b"same compiler")
            alias = root / "alias" / "cl.exe"
            alias.parent.mkdir()
            try:
                os.link(actual, alias)
            except OSError as exc:
                self.skipTest(f"hard links unavailable: {exc}")
            bdir = self.write_case(root, str(alias), str(actual))
            self.assertEqual(rcp.compiler_identity_errors(bdir), [])

    def test_current_log_mismatch_is_not_hidden_by_stale_outer_cache(self):
        with tempfile.TemporaryDirectory() as d:
            root = pathlib.Path(d)
            outer = "C:/VS/2022/14.44/cl.exe"
            ports = "C:/VS/2022/14.52/cl.exe"
            bdir = self.write_case(root, outer, ports)
            (bdir / "vcpkg_installed" / "vcpkg" / "compiler-file-hash-cache.json").write_text(
                json.dumps({outer: "a" * 40}), encoding="utf-8")
            errors = rcp.compiler_identity_errors(bdir)
            self.assertTrue(errors)
            self.assertIn("differs from vcpkg port compiler set", errors[0])


class RunnerCliAndPeTest(unittest.TestCase):
    def test_missing_vcpkg_root_exits_3_and_records_steps_json(self):
        with tempfile.TemporaryDirectory() as d:
            tmp = pathlib.Path(d)
            log_dir = tmp / "logs"
            proc = subprocess.run([
                sys.executable, "-B", str(ROOT / "scripts" / "run_cmake_preset.py"),
                "--preset", "windows-debug", "--source-dir", str(tmp), "--log-dir", str(log_dir),
                "--vcpkg-root", str(tmp / "not-a-vcpkg"),
            ], capture_output=True, text=True, timeout=30)
            self.assertEqual(proc.returncode, 3, proc.stdout + proc.stderr)
            steps = json.loads((log_dir / "steps.json").read_text(encoding="utf-8"))
            self.assertFalse(steps["ok"])
            self.assertIn("VCPKG_ROOT", steps["error"])

    def test_pe_stack_size_reader(self):
        with tempfile.TemporaryDirectory() as d:
            exe = make_fake_pe32(pathlib.Path(d) / "x.exe", 0x100000, 0x2000)
            self.assertEqual(measure_stack.pe_stack_sizes(exe), (0x100000, 0x2000))
            bad = pathlib.Path(d) / "bad.exe"
            bad.write_bytes(b"MZ" + b"\0" * 100)
            with self.assertRaises(ValueError):
                measure_stack.pe_stack_sizes(bad)

        good = {"size_of_stack_reserve": 1048576, "size_of_stack_commit": 4096,
                "child_exit_code": 0, "thread_samples": 10, "max_threads_sampled": 2}
        ok_text = "[==========] Running 2 tests from 1 test suite.\n[  PASSED  ] 2 tests.\n"
        self.assertEqual(measure_stack.evaluate_measurement(good, 1048576, 4096, ok_text)[0], True)
        self.assertEqual(measure_stack.evaluate_measurement({**good, "thread_samples": 0}, 1048576, 4096, ok_text)[0], False)
        self.assertEqual(measure_stack.evaluate_measurement({**good, "max_threads_sampled": 0}, 1048576, 4096, ok_text)[0], False)
        self.assertEqual(measure_stack.evaluate_measurement({**good, "child_exit_code": 1}, 1048576, 4096, ok_text)[0], False)
        self.assertEqual(measure_stack.evaluate_measurement(good, 2097152, 4096, ok_text)[0], False)
        zero_text = "[==========] Running 0 tests from 0 test suites.\nWARNING: filter did not match any test\n"
        self.assertEqual(measure_stack.evaluate_measurement(good, 1048576, 4096, zero_text)[0], False)


class EngineeringGuardrailTest(unittest.TestCase):
    def test_cmake_keeps_wx_no_stack_override_and_has_install_and_lifecycle_targets(self):
        text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("/WX", text)
        self.assertIn("/W4", text)
        self.assertNotRegex(text, r"(?i)/stack:")
        self.assertNotIn("-Wno-error", text)
        self.assertNotIn("/WX-", text)
        self.assertIn("install(TARGETS tsumego-eval", text)
        self.assertIn("DIRECTORIES", text)
        self.assertIn(".*[Ss][Yy][Ss][Tt][Ee][Mm]32.*", text)
        self.assertIn("process_lifecycle_test", text)
        self.assertIn("stack_sampler", text)
        sampler_src = (ROOT / "scripts" / "stack_sampler_main.cpp").read_text(encoding="utf-8")
        self.assertIn("if (argc < 5)", sampler_src)
        self.assertNotIn("argc < 6", sampler_src)

    def test_linux_parent_death_hook_captures_pid_before_fork(self):
        header = (ROOT / "src" / "engine" / "parent_death_signal.hpp").read_text(encoding="utf-8")
        self.assertIn("const ::pid_t expected_parent = ::getpid();", header)
        self.assertEqual(header.count("::getppid() != expected"), 2)
        self.assertIn("PR_SET_PDEATHSIG", header)
        client = (ROOT / "src" / "engine" / "katago_client.cpp").read_text(encoding="utf-8")
        self.assertIn("ParentDeathSignalOnLinux{}", client)
        self.assertNotIn("parent_before", client)
        lifecycle = (ROOT / "tests" / "engine" / "process_lifecycle_test.cpp").read_text(encoding="utf-8")
        self.assertIn("ParentDeathHookUsesPidCapturedBeforeFork", lifecycle)
        self.assertIn("ParentDeathHookRejectsAReplacedParentBeforeExec", lifecycle)
        mock = (ROOT / "tests" / "engine" / "katago_client_mock_test.cpp").read_text(encoding="utf-8")
        self.assertIn("#if defined(_WIN32) || defined(__linux__)", mock)

    def test_presets_and_triplets_preserve_locked_triplet_names(self):
        presets = json.loads((ROOT / "CMakePresets.json").read_text(encoding="utf-8"))
        names = {p["name"] for p in presets["configurePresets"]}
        for name in ("windows-debug", "windows-release", "linux-debug", "linux-release"):
            self.assertIn(name, names)
        base = next(p for p in presets["configurePresets"] if p["name"] == "vcpkg-base")
        self.assertIn("$env{VCPKG_ROOT}", base["cacheVariables"]["CMAKE_TOOLCHAIN_FILE"])
        self.assertEqual(base["cacheVariables"]["VCPKG_OVERLAY_TRIPLETS"], "${sourceDir}/cmake/triplets")
        expected_triplet = {"windows-debug": "x64-windows", "windows-release": "x64-windows",
                            "linux-debug": "x64-linux", "linux-release": "x64-linux"}
        for name, triplet in expected_triplet.items():
            p = next(p for p in presets["configurePresets"] if p["name"] == name)
            self.assertEqual(p["cacheVariables"]["VCPKG_TARGET_TRIPLET"], triplet)
        triplet_text = (ROOT / "cmake" / "triplets" / "x64-windows.cmake").read_text(encoding="utf-8")
        self.assertIn('set(VCPKG_PLATFORM_TOOLSET "v143")', triplet_text)
        self.assertIn("$ENV{VCPKG_PLATFORM_TOOLSET}", triplet_text)

        # ensure_tool_paths must add VS-bundled Ninja independently of whether system cmake exists
        import os
        from unittest import mock
        with tempfile.TemporaryDirectory() as td:
            vcvars_fake = pathlib.Path(td) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
            vcvars_fake.parent.mkdir(parents=True, exist_ok=True)
            vcvars_fake.write_text("rem fake\n", encoding="utf-8")
            vs_root = vcvars_fake.resolve().parents[3]
            (vs_root / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "Ninja").mkdir(parents=True)
            env_in = {"PATH": "C:/usr/bin"}
            with mock.patch.object(rcp.shutil, "which", side_effect=lambda name, path=None: "/usr/bin/cmake" if name == "cmake" else None):
                rcp.ensure_tool_paths(env_in, vcvars_fake)
            self.assertTrue(any("Ninja" in part for part in env_in["PATH"].split(os.pathsep)), env_in["PATH"])

    def test_ci_workflow_covers_four_presets_and_locks_vcpkg_baseline(self):
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML not installed in this interpreter")
        ci_path = ROOT / ".github" / "workflows" / "ci.yml"
        raw = ci_path.read_text(encoding="utf-8")
        doc = yaml.safe_load(raw)
        self.assertIn("bench-python", doc["jobs"])
        bench_run = "\n".join(str(s.get("run", "")) for s in doc["jobs"]["bench-python"]["steps"])
        self.assertIn("PyYAML", bench_run)
        job = doc["jobs"]["platform-preset"]
        presets = sorted(x["preset"] for x in job["strategy"]["matrix"]["include"])
        self.assertEqual(presets, ["linux-debug", "linux-release", "windows-debug", "windows-release"])
        vcpkg_json = json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8"))
        self.assertIn(vcpkg_json["builtin-baseline"], raw)
        self.assertIn("--verify-install", raw)
        self.assertIn("scripts/run_cmake_preset.py", raw)
        self.assertNotIn("/STACK", raw.upper())
        upload_steps = [s for s in job["steps"] if "upload-artifact" in s.get("uses", "")]
        self.assertTrue(upload_steps)
        self.assertEqual(upload_steps[0].get("if"), "always()")


if __name__ == "__main__":
    unittest.main()
