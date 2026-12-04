"""Unit tests for katago_setup.py (trust-anchor download, PE version parsing, manifest assembly)."""
import contextlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402
import katago_setup as ks  # noqa: E402
import manifest_tool as mt  # noqa: E402

BASELINE = json.loads((ks.DEFAULT_BASELINE).read_bytes().decode("utf-8"))


class BaselineTest(unittest.TestCase):
    def test_baseline_is_internally_consistent(self):
        engine, model = BASELINE["engine"], BASELINE["model"]
        self.assertEqual((engine["version"], engine["git_tag"]), (bc.FROZEN_ENGINE_VERSION, "v" + bc.FROZEN_ENGINE_VERSION))
        self.assertRegex(engine["git_commit"], r"^[0-9a-f]{40}$")
        self.assertEqual(model["name"], bc.FROZEN_MODEL_NAME)
        for check in model["cross_checks"]:  # independent records must state the same identity, or they are stale
            self.assertEqual((check["sha256"], check["bytes"]), (model["sha256"], model["bytes"]), check["source"])
        for os_name in ("windows", "linux"):
            spec = BASELINE[os_name]
            self.assertRegex(spec["archive"]["sha256"], r"^[0-9a-f]{64}$")
            self.assertIn(f"/download/v{bc.FROZEN_ENGINE_VERSION}/", spec["archive"]["url"])
            self.assertIn(f"-v{bc.FROZEN_ENGINE_VERSION}-", spec["archive"]["url"].rsplit("/", 1)[-1])
            self.assertEqual(len(spec["runtimes"]), 3)
            for runtime in spec["runtimes"]:
                self.assertRegex(runtime["sha256"], r"^[0-9a-f]{64}$")
                self.assertIn("https://developer.download.nvidia.com/compute/", runtime["url"])
        windows = BASELINE["windows"]
        self.assertEqual(windows["members"]["katago.exe"]["sha256"], "e6b5fbba87dd57e810c4b6163d24e3499e2a437552b3cbd8570ecc9bf16fa6a4")
        for member in windows["runtime_members"]:
            self.assertIn(member, windows["members"])
        for runtime in windows["runtimes"]:
            self.assertEqual(len(runtime["members"]), len(set(runtime["members"])))

    def test_frozen_windows_manifest_matches_the_baseline(self):
        """The committed manifest may never drift from the trust anchors."""
        path = ks.MANIFEST_DIR / "engine_manifest.windows.json"
        if not path.is_file():
            self.skipTest("engine_manifest.windows.json has not been generated on this checkout")
        manifest = json.loads(path.read_bytes().decode("utf-8"))
        self.assertEqual(manifest["engine"]["executable_sha256"], BASELINE["windows"]["members"]["katago.exe"]["sha256"])
        self.assertEqual(manifest["engine"]["source"]["archive_sha256"], BASELINE["windows"]["archive"]["sha256"])
        self.assertEqual(manifest["engine"]["source"]["git_commit"], BASELINE["engine"]["git_commit"])
        self.assertEqual(manifest["model"]["sha256"], BASELINE["model"]["sha256"])
        self.assertEqual(manifest["model"]["bytes"], BASELINE["model"]["bytes"])
        names = {entry["name"] for entry in manifest["platform"]["runtime_dlls"]}
        self.assertEqual(names, set(BASELINE["windows"]["runtime_members"]) - {"katago.exe"}
                         | {pathlib.Path(member).name for rt in BASELINE["windows"]["runtimes"] for member in rt["members"]})
        self.assertEqual(manifest["manifest_sha256"], bc.manifest_self_hash(manifest))

    def test_every_analysis_config_pairs_with_its_backend(self):
        seen = set()
        for cfg in sorted(ks.MANIFEST_DIR.glob("analysis.*.cfg")):
            pair = ks.backend_of_config(cfg)
            self.assertIsNotNone(pair, cfg.name)
            seen.add(pair)
            with self.subTest(cfg=cfg.name):
                section = ks.analysis_config_section(cfg, pair[1], 1, 64)
                self.assertEqual(section["max_in_flight"], section["max_analysis_threads"])
                self.assertLessEqual(section["max_analysis_threads"] * section["num_search_threads_per_analysis_thread"],
                                     section["nn_max_batch_size"])
                self.assertIn(section["precision_param"], ("auto", "true", "false"))
                self.assertEqual(section["sha256"], bc.sha256_file(cfg))
        expected = {(os_name, backend) for os_name, backends in ks.SUPPORTED_BACKENDS.items() for backend in backends}
        self.assertEqual(seen, expected)


class QuietLogMixin:
    """Keep expected progress/error lines out of the test output."""

    def setUp(self) -> None:
        super().setUp()
        self._log = ks.log
        ks.log = lambda _message: None

    def tearDown(self) -> None:
        ks.log = self._log
        super().tearDown()


class DownloadTest(QuietLogMixin, unittest.TestCase):
    def setUp(self):
        super().setUp()
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)
        self.source = self.tmp / "payload.bin"
        self.source.write_bytes(b"trust, but verify\n" * 1000)
        self.url = self.source.as_uri()
        self.sha = bc.sha256_file(self.source)
        self.size = self.source.stat().st_size
        self.dst = self.tmp / "downloads" / "payload.bin"

    def tearDown(self):
        self._tmp.cleanup()
        super().tearDown()

    def test_download_verifies_and_caches(self):
        ks.download(self.url, self.sha, self.size, self.dst, False)
        self.assertEqual(bc.sha256_file(self.dst), self.sha)
        self.assertFalse(self.dst.with_name(self.dst.name + ".part").exists())
        ks.download(self.url, self.sha, self.size, self.dst, True)  # cached: offline mode is fine

    def test_hash_mismatch_leaves_nothing_behind(self):
        with self.assertRaises(ks.SetupError):
            ks.download(self.url, "0" * 64, self.size, self.dst, False)
        self.assertFalse(self.dst.exists())
        self.assertEqual(list(self.dst.parent.iterdir()), [])

    def test_size_mismatch_is_rejected(self):
        with self.assertRaises(ks.SetupError):
            ks.download(self.url, self.sha, self.size + 1, self.dst, False)
        self.assertFalse(self.dst.exists())

    def test_corrupt_cached_file_is_not_trusted(self):
        self.dst.parent.mkdir(parents=True)
        self.dst.write_bytes(b"corrupt")
        with self.assertRaises(ks.SetupError):
            ks.download(self.url, self.sha, self.size, self.dst, True)
        ks.download(self.url, self.sha, self.size, self.dst, False)
        self.assertEqual(bc.sha256_file(self.dst), self.sha)

    def test_offline_mode_never_downloads(self):
        with self.assertRaises(ks.SetupError):
            ks.download(self.url, self.sha, self.size, self.dst, True)
        self.assertFalse(self.dst.parent.exists())


@unittest.skipUnless(sys.platform.startswith("win"), "PE version resources are a Windows concern")
class PeVersionTest(unittest.TestCase):
    def test_system_dll_reports_its_version(self):
        info = ks.pe_version_info(pathlib.Path(os.environ["SystemRoot"]) / "System32" / "kernel32.dll")
        self.assertRegex(info["FileVersion"], r"^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+")
        self.assertRegex(info["fixed_file_version"], r"^[0-9.]+$")

    def test_non_pe_file_has_no_version(self):
        self.assertEqual(ks.pe_version_info(SCRIPTS / "katago_setup.py"), {})
        self.assertEqual(ks.dll_version(SCRIPTS / "katago_setup.py", "1.2.3"), "1.2.3")
        self.assertIsNone(ks.dll_version(SCRIPTS / "katago_setup.py", None))

    def test_package_version_wins_over_pe_style_values(self):
        original = ks.pe_version_info
        ks.pe_version_info = lambda _path: {"FileVersion": "6,14,11,1284", "ProductVersion": "10.0.10011.16384"}
        try:
            self.assertEqual(ks.dll_version(pathlib.Path("x"), "12.8.4.1"), "12.8.4.1")
        finally:
            ks.pe_version_info = original
        ks.pe_version_info = lambda _path: {"FileVersion": "6.14.11.9000"}
        try:
            self.assertEqual(ks.dll_version(pathlib.Path("x"), "12.8.93"), "12.8.93")
            self.assertEqual(ks.dll_version(pathlib.Path("x"), None), "6.14.11.9000")
        finally:
            ks.pe_version_info = original


class ArchiveHelpersTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def test_copy_zip_member(self):
        archive = self.tmp / "a.zip"
        with zipfile.ZipFile(archive, "w") as zf:
            zf.writestr("root/bin/tool.exe", b"MZ-payload")
        target = self.tmp / "out" / "tool.exe"
        ks.copy_zip_member(archive, "root/bin/tool.exe", target)
        self.assertEqual(target.read_bytes(), b"MZ-payload")
        with self.assertRaises(ks.SetupError):
            ks.copy_zip_member(archive, "root/bin/missing.exe", target)

    def test_copy_tar_glob_flattens_and_relinks(self):
        archive = self.tmp / "rt.tar.xz"
        with tarfile.open(archive, "w:xz") as tf:
            for name, data in (("root/lib/libcudnn.so.9.8.0", b"real"), ("root/bin/unused", b"x")):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tf.addfile(info, io.BytesIO(data))
            link = tarfile.TarInfo("root/lib/libcudnn.so.9")
            link.type = tarfile.SYMTYPE
            link.linkname = "/usr/local/cuda/lib64/libcudnn.so.9.8.0"  # absolute target in the archive
            tf.addfile(link)
            dangling = tarfile.TarInfo("root/lib/libmissing.so.9")
            dangling.type, dangling.linkname = tarfile.SYMTYPE, "/opt/elsewhere/libmissing.so.9.0"
            tf.addfile(dangling)
        out = self.tmp / "engine"
        try:
            installed = ks.copy_tar_glob(archive, "root", ["lib/libcudnn*.so*"], out)
        except OSError as exc:  # creating symlinks needs a privilege on Windows
            self.skipTest(f"symlinks not permitted here: {exc}")
        self.assertEqual(installed, ["libcudnn.so.9", "libcudnn.so.9.8.0"])
        self.assertEqual((out / "libcudnn.so.9.8.0").read_bytes(), b"real")
        self.assertTrue((out / "libcudnn.so.9").is_symlink())
        self.assertEqual(bc.sha256_file(out / "libcudnn.so.9"), bc.sha256_file(out / "libcudnn.so.9.8.0"))
        self.assertFalse((out / "libmissing.so.9").exists())
        self.assertFalse((out / "unused").exists())
        with self.assertRaises(ks.SetupError):
            ks.copy_tar_glob(archive, "elsewhere", ["lib/*"], out)


class EngineRootTest(unittest.TestCase):
    def test_macos_rpaths_are_read_from_path_fields(self):
        image = pathlib.Path("katago")
        output = (b"Load command 1\n          cmd LC_RPATH\n      cmdsize 40\n"
                  b"         path /tmp/build dir/lib (offset 12)\n"
                  b"Load command 2\n          cmd LC_RPATH\n      cmdsize 32\n"
                  b"         path @executable_path (offset 12)\n")
        cmd = ["otool", "-l", str(image)]
        with mock.patch.object(ks, "run", return_value=subprocess.CompletedProcess(cmd, 0, output)) as run:
            self.assertEqual(ks.otool_rpaths(image), ["/tmp/build dir/lib", "@executable_path"])
            run.assert_called_once_with(cmd)

    def test_reset_only_replaces_generated_directories(self):
        with tempfile.TemporaryDirectory() as tmp:
            ctx = ks.EngineRoot(pathlib.Path(tmp))
            ctx.reset_engine_dir(force=False)
            self.assertTrue((ctx.engine / ks.ENGINE_MARKER).is_file())
            (ctx.engine / "stale.dll").write_bytes(b"old")
            ctx.reset_engine_dir(force=False)
            self.assertFalse((ctx.engine / "stale.dll").exists())

    def test_foreign_directory_needs_force(self):
        with tempfile.TemporaryDirectory() as tmp:
            ctx = ks.EngineRoot(pathlib.Path(tmp))
            ctx.engine.mkdir()
            (ctx.engine / "precious.dll").write_bytes(b"keep")
            with self.assertRaises(ks.SetupError):
                ctx.reset_engine_dir(force=False)
            self.assertTrue((ctx.engine / "precious.dll").exists())
            ctx.reset_engine_dir(force=True)
            self.assertFalse((ctx.engine / "precious.dll").exists())

    def test_archive_lookup_tolerates_one_nested_level(self):
        with tempfile.TemporaryDirectory() as tmp:
            ctx = ks.EngineRoot(pathlib.Path(tmp))
            self.assertEqual(ctx.archive("a.zip"), ctx.downloads / "a.zip")
            nested = ctx.downloads / "a" / "a.zip"
            nested.parent.mkdir(parents=True)
            nested.write_bytes(b"z")
            self.assertEqual(ctx.archive("a.zip"), nested)


class AnalysisSectionTest(unittest.TestCase):
    def test_precision_key_follows_the_backend(self):
        metal = ks.MANIFEST_DIR / "analysis.macos.cfg"
        section = ks.analysis_config_section(metal, "metal", 1, 64)
        self.assertEqual((section["precision_param"], section["file"]), ("auto", "analysis.macos.cfg"))
        manifest = {"engine": {"backend": "metal"}, "analysis_config": section}
        self.assertEqual(mt.check_analysis_config(manifest, metal.read_text(encoding="utf-8")), [])
        cuda_cfg = (ks.MANIFEST_DIR / "analysis.windows.cfg").read_text(encoding="utf-8")
        errors = mt.check_analysis_config(manifest, cuda_cfg)
        self.assertTrue(any("belongs to another backend" in e for e in errors), errors)

    def test_missing_lock_is_an_error(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = pathlib.Path(tmp) / "partial.cfg"
            cfg.write_text("rules = chinese-ogs\n", encoding="utf-8")
            with self.assertRaises(ks.SetupError) as caught:
                ks.analysis_config_section(cfg, "cuda-cudnn", 1, 64)
            self.assertIn("reportAnalysisWinratesAs", str(caught.exception))
            self.assertIn("cudaUseFP16", str(caught.exception))

    def test_default_manifest_and_config_names(self):
        self.assertEqual(ks.default_manifest_path("windows", "cuda-cudnn").name, "engine_manifest.windows.json")
        self.assertEqual(ks.default_manifest_path("linux", "tensorrt").name, "engine_manifest.linux-tensorrt.json")
        self.assertEqual(ks.default_manifest_path("macos", "metal").name, "engine_manifest.macos.json")
        for os_name, backends in ks.SUPPORTED_BACKENDS.items():
            for backend in backends:
                cfg = ks.analysis_config_path(os_name, backend)
                self.assertTrue(cfg.is_file(), str(cfg))
                self.assertEqual(ks.backend_of_config(cfg), (os_name, backend))
        self.assertIsNone(ks.backend_of_config(pathlib.Path("analysis.windows-metal.cfg")))


def fake_facts(tmp: pathlib.Path) -> dict:
    """A complete, valid fact set with synthetic files (no network, no real engine)."""
    engine, model = tmp / "engine", tmp / "model"
    engine.mkdir()
    model.mkdir()
    (engine / "katago.exe").write_bytes(b"MZ" + bytes(range(256)) * 64)
    (engine / "runtime.dll").write_bytes(b"dll-payload")
    weights = model / (BASELINE["model"]["name"] + ".bin.gz")
    weights.write_bytes(b"weights-payload")
    analysis = ks.analysis_config_section(ks.MANIFEST_DIR / "analysis.windows.cfg", "cuda-cudnn", 1, 64)
    return {
        "exe": engine / "katago.exe", "weights": weights,
        "runtime": [ks.runtime_entry("runtime.dll", engine / "runtime.dll", "unit-archive.zip", "9.8.0.87")],
        "source": {"kind": "release_asset", "url": BASELINE["windows"]["archive"]["url"],
                   "archive_sha256": BASELINE["windows"]["archive"]["sha256"], "git_commit": BASELINE["engine"]["git_commit"],
                   "git_tag": "v1.18.2", "build_options": ["unit"]},
        "analysis": analysis, "os_version": "Windows 10.0.26340", "arch": "x64", "hardware": "unit CPU",
        "gpu": "unit GPU", "gpu_driver": "0", "backend_version": "CUDA 12.8", "compiler": "MSVC 19.44.35228.0 (v143)",
        "boost": "1.92.0", "prerequisites": ["unit"], "hostname": "",
        "notes": "unit", "created_utc": "2026-12-04T00:00:00.000Z",
    }


class ManifestAssemblyTest(unittest.TestCase):
    def manifest(self, facts: dict) -> dict:
        return ks.build_manifest(BASELINE, "windows", "cuda-cudnn", "unit", facts)

    def validate(self, manifest: dict) -> list[str]:
        errors = [str(e) for e in jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json").validate(manifest)]
        return errors + bc.check_manifest_semantics(manifest)

    def test_assembled_manifest_is_schema_valid(self):
        with tempfile.TemporaryDirectory() as tmp:
            facts = fake_facts(pathlib.Path(tmp))
            manifest = self.manifest(facts)
            self.assertNotIn("manifest_sha256", manifest)
            manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
            self.assertEqual(self.validate(manifest), [])
            self.assertNotIn("hostname", manifest["platform"])
            facts["hostname"] = "unit-host"
            manifest = self.manifest(facts)
            manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
            self.assertEqual(manifest["platform"]["hostname"], "unit-host")
            self.assertEqual(self.validate(manifest), [])

    def test_duplicate_runtime_names_are_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            facts = fake_facts(pathlib.Path(tmp))
            facts["runtime"] = facts["runtime"] * 2
            with self.assertRaises(ks.SetupError):
                self.manifest(facts)

    def test_identity_check(self):
        with tempfile.TemporaryDirectory() as tmp:
            facts = fake_facts(pathlib.Path(tmp))
            manifest = self.manifest(facts)
            # The fake weights are what the (patched) baseline must claim, so only the checks under test can fail.
            baseline = json.loads(json.dumps(BASELINE))
            baseline["model"]["sha256"], baseline["model"]["bytes"] = manifest["model"]["sha256"], manifest["model"]["bytes"]
            good = {"git_revision": BASELINE["engine"]["git_commit"]}
            with self.assertRaises(ks.SetupError):  # the fake executable is not the pinned one
                ks.check_identity(manifest, baseline, good, "windows")
            manifest["engine"]["executable_sha256"] = BASELINE["windows"]["members"]["katago.exe"]["sha256"]
            ks.check_identity(manifest, baseline, good, "windows")
            with self.assertRaisesRegex(ks.SetupError, "git revision"):
                ks.check_identity(manifest, baseline, {"git_revision": "0" * 40}, "windows")
            manifest["model"]["sha256"] = "0" * 64
            with self.assertRaisesRegex(ks.SetupError, "weights"):
                ks.check_identity(manifest, baseline, good, "windows")
            manifest["model"]["sha256"] = baseline["model"]["sha256"]
            manifest["engine"]["executable_sha256"] = "1" * 64
            with self.assertRaisesRegex(ks.SetupError, "executable"):
                ks.check_identity(manifest, baseline, good, "windows")

    def test_finish_manifest_is_stable_across_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "engine_manifest.windows.json"
            facts = fake_facts(pathlib.Path(tmp))
            first = ks.finish_manifest(path, self.manifest(dict(facts, created_utc="2026-12-04T01:00:00.000Z")))
            before = path.read_bytes()
            again = ks.finish_manifest(path, self.manifest(dict(facts, created_utc="2027-01-01T01:00:00.000Z")))
            self.assertEqual((first, again), (first, first))
            self.assertEqual(path.read_bytes(), before)  # created_utc was carried over: no spurious diff
            stored = json.loads(before.decode("utf-8"))
            self.assertEqual(stored["created_utc"], "2026-12-04T01:00:00.000Z")
            self.assertEqual(stored["manifest_sha256"], bc.manifest_self_hash(stored))


class SourceInstallTest(QuietLogMixin, unittest.TestCase):
    """main() through the source-build path of the running OS (Metal on macOS, Eigen elsewhere), with the
    network, the build and the engine's self-report faked: every install path fetches the weights the same
    way and --allow-offline never falls through to git, curl or a download."""

    def setUp(self):
        super().setUp()
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        tmp = pathlib.Path(self._tmp.name)
        self.payload = tmp / "weights-source.bin.gz"
        self.payload.write_bytes(b"unit weights payload\n" * 64)
        self.baseline = json.loads(json.dumps(BASELINE))
        self.baseline["model"].update(url=self.payload.as_uri(), sha256=bc.sha256_file(self.payload),
                                     bytes=self.payload.stat().st_size)
        baseline_path = tmp / "baseline.json"
        baseline_path.write_text(json.dumps(self.baseline), encoding="utf-8")
        self.os_name = ks.running_os()
        self.backend = "metal" if self.os_name == "macos" else "eigen"
        self.exe_name = "katago.exe" if self.os_name == "windows" else "katago"
        self.root = tmp / "engine-root"
        self.manifest_path = tmp / "manifests" / "engine_manifest.json"
        self.manifest_path.parent.mkdir()  # the analysis configs are resolved next to the manifest
        for cfg in ks.MANIFEST_DIR.glob(f"analysis.{self.os_name}*.cfg"):
            shutil.copy(cfg, self.manifest_path.parent)
        self.weights = self.root / "model" / (BASELINE["model"]["name"] + ".bin.gz")
        self.downloads, self.commands, self.messages = [], [], []
        real_download = ks.download
        arch = "arm64" if self.os_name == "macos" else "x64"
        patches = {
            "download": lambda url, sha, size, dst, offline: (self.downloads.append((url, offline)),
                                                              real_download(url, sha, size, dst, offline))[1],
            "run": self.fake_run,
            "engine_report": lambda _exe, _env: {"version": bc.FROZEN_ENGINE_VERSION, "backend": self.backend,
                                                 "git_revision": BASELINE["engine"]["git_commit"]},
            "gpu_facts": lambda _os, _backend: ("unit GPU", "0"),
            "os_version": lambda _os: "unit OS", "cpu_model": lambda _os: "unit CPU", "arch_name": lambda: arch,
        }
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        for name, replacement in patches.items():
            stack.enter_context(mock.patch.object(ks, name, replacement))
        ks.log = self.messages.append
        self.argv = ["--os", self.os_name, "--backend", self.backend, "--engine-root", str(self.root),
                     "--manifest", str(self.manifest_path), "--baseline", str(baseline_path),
                     "--compiler", "UnitCompiler 1.0", "--boost-version", "1.92.0"]

    def fake_run(self, cmd, *, cwd=None, env=None, timeout=None, check=True):
        """git clone creates the checkout, cmake configure writes a cache (with one linked DLL on Windows),
        the build produces the binary."""
        self.commands.append(cmd)
        text = ""
        if cmd[:2] == ["git", "clone"]:
            pathlib.Path(cmd[-1]).mkdir(parents=True)
            (pathlib.Path(cmd[-1]) / ".git").mkdir()
        elif cmd[:2] == ["git", "-C"] and "rev-parse" in cmd:
            text = BASELINE["engine"]["git_commit"] + "\n"
        elif cmd[:2] == ["git", "-C"] and "describe" in cmd:
            text = BASELINE["engine"]["git_tag"] + "\n"
        elif cmd[0] == "cmake" and "-B" in cmd:
            build = pathlib.Path(cmd[cmd.index("-B") + 1])
            (build / "lib").mkdir(parents=True)  # Windows: the manifest must list at least one runtime DLL
            (build / "lib" / "unit-runtime.dll").write_bytes(b"unit runtime")
            (build / "CMakeCache.txt").write_text(
                f"CMAKE_BUILD_TYPE:STRING=Release\nUNIT_LIBRARY:FILEPATH={build / 'lib' / 'unit-runtime.lib'}\n",
                encoding="utf-8")
        elif cmd[0] == "cmake" and "--build" in cmd:
            pathlib.Path(cmd[cmd.index("--build") + 1], self.exe_name).write_bytes(b"unit engine image")
        return subprocess.CompletedProcess(cmd, 0, text.encode("utf-8"), b"")

    def main(self, *extra: str, backend: str | None = None) -> int:
        argv = list(self.argv)
        if backend:
            argv[argv.index("--backend") + 1] = backend
        return ks.main(argv + list(extra))

    def clones(self) -> int:
        return sum(cmd[:2] == ["git", "clone"] for cmd in self.commands)

    def test_online_install_into_an_empty_root_fetches_the_weights_then_builds(self):
        self.assertEqual(self.main(), 0, self.messages)
        self.assertEqual(self.downloads, [(self.payload.as_uri(), False)])
        self.assertEqual(bc.sha256_file(self.weights), bc.sha256_file(self.payload))
        self.assertEqual(self.clones(), 1)
        self.assertTrue((self.root / "engine" / self.exe_name).is_file())
        manifest = json.loads(self.manifest_path.read_bytes().decode("utf-8"))
        self.assertEqual((manifest["engine"]["backend"], manifest["engine"]["source"]["kind"]),
                         (self.backend, "source_build"))
        self.assertEqual(manifest["model"]["sha256"], bc.sha256_file(self.payload))

    def test_offline_install_reuses_the_weights_and_the_checkout(self):
        self.assertEqual(self.main(), 0, self.messages)  # fills <engine-root>/model and <engine-root>/source
        self.downloads.clear()
        self.commands.clear()
        self.assertEqual(self.main("--allow-offline"), 0, self.messages)
        self.assertEqual(self.downloads, [(self.payload.as_uri(), True)])
        self.assertEqual(self.clones(), 0)

    def test_offline_install_without_cached_weights_stops_before_any_command(self):
        self.assertEqual(self.main("--allow-offline"), 1)
        self.assertEqual(self.downloads, [(self.payload.as_uri(), True)])
        self.assertEqual(self.commands, [])
        self.assertTrue(any("--allow-offline" in message and self.weights.name in message for message in self.messages),
                        self.messages)

    def test_offline_install_without_the_checkout_never_clones(self):
        ks.prepare_weights(ks.EngineRoot(self.root), self.baseline, False)
        self.downloads.clear()
        self.assertEqual(self.main("--allow-offline"), 1)
        self.assertEqual(self.downloads, [(self.payload.as_uri(), True)])
        self.assertEqual(self.clones(), 0)
        self.assertTrue(any("clone" in message for message in self.messages), self.messages)

    @unittest.skipUnless(ks.running_os() in ("windows", "linux"), "TensorRT runtime archives exist for Windows/Linux only")
    def test_offline_tensorrt_build_never_fetches_the_runtime_archives(self):
        self.assertEqual(self.main(), 0, self.messages)  # the Eigen build leaves the checkout and weights behind
        self.downloads.clear()
        self.assertEqual(self.main("--allow-offline", backend="tensorrt"), 1)
        first_runtime = BASELINE[self.os_name]["runtimes"][0]["url"]
        self.assertEqual(self.downloads, [(self.payload.as_uri(), True), (first_runtime, True)])


class EntryPointsTest(QuietLogMixin, unittest.TestCase):
    def test_verify_only_reports_a_missing_manifest_as_failure(self):
        args = ks.build_parser().parse_args(["--os", "linux", "--verify-only", "--manifest", "does-not-exist.json"])
        self.assertEqual(ks.verify_only(args, BASELINE), 2)

    def test_defaults(self):
        args = ks.normalize(ks.build_parser().parse_args(["--os", "macos"]))
        self.assertEqual((args.backend, args.verify_only, args.allow_offline), ("metal", False, False))
        self.assertEqual(ks.normalize(ks.build_parser().parse_args(["--os", "linux"])).backend, "cuda-cudnn")
        with self.assertRaises(SystemExit):
            ks.build_parser().parse_args(["--os", "macos", "--backend", "no-such-backend"])
        with self.assertRaises(ks.SetupError):
            ks.normalize(ks.build_parser().parse_args(["--os", "macos", "--backend", "cuda-cudnn"]))


if __name__ == "__main__":
    unittest.main()
