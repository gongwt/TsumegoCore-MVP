#!/usr/bin/env python3
"""Run a CMake configure/build/ctest preset with raw logs, checked exit codes and toolchain identity proof.

Usage (VCPKG_ROOT may also come from --vcpkg-root or the environment):
    python -B scripts/run_cmake_preset.py --preset windows-debug --vcpkg-root C:/path/to/vcpkg \
        --log-dir C:/native/logs/debug [--vcvars C:/.../vcvars64.bat] [--verify-install]

Steps and exact commands (run in <source-dir> with the same environment):
    configure : cmake --preset <preset>
    build     : cmake --build --preset <preset>
    test      : ctest --preset <preset> --output-on-failure --no-tests=error
    install   : cmake --install <build-dir> --prefix <install-prefix>  (only with --verify-install)
                followed by installed tsumego-eval --help with a minimal system PATH

Each step writes <step>.log (raw merged stdout/stderr bytes, UTF-8/LF where the tool emits them) and an
entry in steps.json with argv, cwd, exit_code, timestamps, duration and log SHA-256. No shell redirection
is used. On Windows, vcvars64.bat is evaluated once into a Python env dict and cl.exe from that env is put
into CXX/CC; source and log paths reach CreateProcessW as Unicode, independent of the console codepage.

After configure, when the preset uses the vcpkg toolchain, the script verifies that CMAKE_CXX_COMPILER
is one of the compilers vcpkg actually used for its detect_compiler ABI hash (from this build's
vcpkg-manifest-install.log and vcpkg_installed/vcpkg/compiler-file-hash-cache.json). A mismatch fails
with exit code 4 before linking against incompatible port libraries.

Exit codes: 0 all executed steps and checks passed; 1..255 failing step's own exit code (modulo platform
range); 3 invalid runner environment/arguments (e.g. VCPKG_ROOT missing or not a vcpkg root); 4 compiler
identity mismatch; 5 installed binary smoke failed or install artifact missing.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import locale
import ntpath
import os
import platform
import re
import shutil
import subprocess
import sys
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
KNOWN_PRESETS = ("macos-debug", "macos-release", "windows-debug", "windows-release", "linux-debug", "linux-release")


def utc_now() -> tuple[str, float]:
    now = datetime.now(timezone.utc)
    return now.strftime("%Y-%m-%dT%H:%M:%S.") + f"{now.microsecond // 1000:03d}Z", time.monotonic()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def norm_path_key(text: str) -> str:
    raw = text.strip().strip('"')
    if re.match(r"^[A-Za-z]:[\\/]", raw) or raw.startswith(("\\\\", "//")):
        return ntpath.normcase(ntpath.normpath(raw)).replace("\\", "/")
    return os.path.normcase(str(Path(raw).resolve()))


def parse_cmake_cache(text: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for line in text.splitlines():
        if not line or line.startswith("//") or line.startswith("#") or "=" not in line:
            continue
        left, value = line.split("=", 1)
        key = left.split(":", 1)[0]
        out[key] = value
    return out


def same_compiler_file(a: str, b: str) -> bool:
    if norm_path_key(a) == norm_path_key(b):
        return True
    try:
        return os.path.samefile(a, b)
    except (FileNotFoundError, OSError):
        return False


def compiler_identity_errors(binary_dir: Path) -> list[str]:
    cache_path = binary_dir / "CMakeCache.txt"
    if not cache_path.is_file():
        return [f"CMakeCache.txt missing after configure: {cache_path}"]
    cache = parse_cmake_cache(cache_path.read_text(encoding="utf-8", errors="replace"))
    outer = cache.get("CMAKE_CXX_COMPILER", "").strip()
    if not outer:
        return ["CMAKE_CXX_COMPILER missing from CMakeCache.txt"]
    toolchain = cache.get("CMAKE_TOOLCHAIN_FILE", "")
    uses_vcpkg = "vcpkg.cmake" in toolchain.replace("\\", "/") or "VCPKG_TARGET_TRIPLET" in cache
    if not uses_vcpkg:
        return []

    log_candidates: list[str] = []
    log_path = binary_dir / "vcpkg-manifest-install.log"
    if log_path.is_file():
        log_text = log_path.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"Compiler found:\s*([^\r\n]+)", log_text):
            log_candidates.append(m.group(1).strip())
        for m in re.finditer(r"#COMPILER_CXX_PATH#([^\r\n]+)", log_text):
            log_candidates.append(m.group(1).strip())
    hash_cache = binary_dir / "vcpkg_installed" / "vcpkg" / "compiler-file-hash-cache.json"
    cache_candidates: list[str] = []
    if hash_cache.is_file():
        try:
            obj = json.loads(hash_cache.read_text(encoding="utf-8"))
            if isinstance(obj, dict):
                for key in obj:
                    if isinstance(key, str) and (key.lower().endswith(("cl.exe", "clang-cl.exe", "g++", "clang++")) or "cl.exe" in key.lower()):
                        cache_candidates.append(key)
        except (OSError, ValueError):
            pass
    # A cached run may have no Compiler found line. Otherwise the current configure log is authoritative;
    # stale cache entries must not widen the accepted compiler set or hide a mixed-toolchain configure.
    candidates = log_candidates or cache_candidates
    if not candidates:
        return [f"vcpkg toolchain active but no compiler identity evidence found in {log_path} or {hash_cache}"]
    distinct: list[str] = []
    for candidate in candidates:
        if not any(same_compiler_file(candidate, existing) for existing in distinct):
            distinct.append(candidate)
    if len(distinct) != 1:
        return [f"vcpkg compiler evidence contains multiple distinct compilers ({', '.join(sorted(distinct))}); "
                "refusing ambiguous or mixed toolset identity"]
    if not same_compiler_file(outer, distinct[0]):
        return [f"outer CMAKE_CXX_COMPILER ({outer}) differs from vcpkg port compiler set "
                f"({norm_path_key(distinct[0])}); refusing mixed MSVC STL/toolset ABI link"]
    return []


def _oem_codec() -> str:
    try:
        return f"cp{ctypes.windll.kernel32.GetOEMCP()}"
    except (AttributeError, ValueError):
        return locale.getpreferredencoding(False) or "utf-8"


def capture_vcvars_env(vcvars: Path) -> dict[str, str]:
    cmdline = f'cmd.exe /d /c call "{vcvars}" >nul && set'
    proc = subprocess.run(cmdline, cwd=str(Path(vcvars).anchor or Path("C:/")), capture_output=True, timeout=120,
                          creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    if proc.returncode != 0:
        raise RuntimeError(f"vcvars64 failed with exit {proc.returncode}: {proc.stderr[:400]!r}")
    codec = _oem_codec()
    env: dict[str, str] = {}
    for raw_line in proc.stdout.splitlines():
        for encoding in (codec, "utf-8", "mbcs"):
            try:
                line = raw_line.decode(encoding)
                break
            except (UnicodeDecodeError, LookupError):
                continue
        else:
            line = raw_line.decode("utf-8", errors="replace")
        if "=" in line:
            key, value = line.split("=", 1)
            if key and not key.startswith("="):
                env[key] = value
    if "PATH" not in env:
        raise RuntimeError("vcvars environment did not contain PATH")
    cl_exe = shutil.which("cl.exe", path=env["PATH"])
    if cl_exe:
        env["CXX"] = cl_exe
        env["CC"] = cl_exe
    return env


def default_vcvars(preset: str) -> Path | None:
    explicit = os.environ.get("TSUMEGO_VCVARS")
    if explicit:
        return Path(explicit)
    if not sys.platform.startswith("win"):
        return None
    program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    candidates: list[Path] = []
    if vswhere.is_file():
        proc = subprocess.run([str(vswhere), "-products", "*", "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                               "-property", "installationPath"], capture_output=True, text=True, timeout=30)
        if proc.returncode == 0:
            for line in proc.stdout.splitlines():
                root = line.strip()
                if root and ("\\2022\\" in root or "/2022/" in root):
                    candidates.append(Path(root) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat")
    fallback = Path(program_files) / "Microsoft Visual Studio" / "2022" / "Community" / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    candidates.append(fallback)
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def minimal_system_env(base: dict[str, str], vcpkg_root: str) -> dict[str, str]:
    env = dict(base)
    env["VCPKG_ROOT"] = vcpkg_root
    if sys.platform.startswith("win"):
        windir = env.get("SystemRoot") or env.get("WINDIR") or r"C:\Windows"
        env["PATH"] = os.pathsep.join([str(Path(windir) / "System32"), windir])
    return env


def ensure_tool_paths(env: dict[str, str], vcvars: Path | None) -> None:
    extra: list[str] = []
    if vcvars is not None:
        vs_root = vcvars.resolve().parents[3]
        cmake_dir = vs_root / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "CMake" / "bin"
        ninja_dir = vs_root / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "Ninja"
        if not shutil.which("cmake", path=env.get("PATH")) and cmake_dir.is_dir():
            extra.append(str(cmake_dir))
        if not shutil.which("ninja", path=env.get("PATH")) and ninja_dir.is_dir():
            extra.append(str(ninja_dir))
    extra.append(str(Path(sys.executable).resolve().parent))
    env["PATH"] = os.pathsep.join(extra + [env.get("PATH", "")])


def run_logged(step: str, argv: list[str], cwd: Path, env: dict[str, str], log_dir: Path) -> dict[str, Any]:
    log_path = log_dir / f"{step}.log"
    started_text, started_mono = utc_now()
    with open(log_path, "wb") as fh:
        try:
            proc = subprocess.run(argv, cwd=str(cwd), env=env, stdout=fh, stderr=subprocess.STDOUT, check=False)
            exit_code = proc.returncode
        except OSError as exc:
            fh.write(f"run_cmake_preset: failed to launch {argv[0]}: {exc}\n".encode("utf-8"))
            exit_code = 127
    finished_text, finished_mono = utc_now()
    return {
        "step": step, "argv": argv, "cwd": str(cwd), "exit_code": exit_code,
        "started_utc": started_text, "finished_utc": finished_text,
        "duration_ms": round((finished_mono - started_mono) * 1000, 3),
        "log": str(log_path), "log_sha256": sha256_file(log_path),
    }


def write_environment_info(log_dir: Path, env: dict[str, str], source_dir: Path, vcpkg_root: str) -> None:
    lines: list[str] = []
    if sys.platform.startswith("win"):
        probes = [["cmake", "--version"], ["ctest", "--version"], ["ninja", "--version"],
                  [sys.executable, "--version"], ["cl"]]
    else:
        probes = [["cmake", "--version"], ["ctest", "--version"], ["ninja", "--version"],
                  [sys.executable, "--version"], ["g++", "--version"], ["clang++", "--version"], ["uname", "-a"]]
    vcpkg_exe = Path(vcpkg_root) / ("vcpkg.exe" if sys.platform.startswith("win") else "vcpkg")
    if vcpkg_exe.is_file():
        probes.append([str(vcpkg_exe), "version"])
    for argv in probes:
        exe = shutil.which(argv[0], path=env.get("PATH")) if not Path(argv[0]).is_absolute() else argv[0]
        if not exe:
            lines.append(f"$ {' '.join(argv)}\n(NOT FOUND)\n")
            continue
        try:
            proc = subprocess.run([exe, *argv[1:]], cwd=str(source_dir), env=env, capture_output=True, timeout=30)
            out = (proc.stdout + proc.stderr).decode("utf-8", errors="replace")
            lines.append(f"$ {exe} {' '.join(argv[1:])} [exit={proc.returncode}]\n{out}\n")
        except (OSError, subprocess.TimeoutExpired) as exc:
            lines.append(f"$ {argv}\n(ERROR: {exc})\n")
    info = {
        "platform": platform.platform(), "python": sys.version, "machine": platform.machine(),
        "env_overrides": {k: env.get(k) for k in ("VCPKG_ROOT", "CXX", "CC", "VisualStudioVersion", "VCToolsVersion")},
        "acp": ctypes.windll.kernel32.GetACP() if sys.platform.startswith("win") else None,
        "oemcp": ctypes.windll.kernel32.GetOEMCP() if sys.platform.startswith("win") else None,
    }
    text = json.dumps(info, ensure_ascii=False, indent=2) + "\n\n" + "\n".join(lines)
    (log_dir / "environment.log").write_bytes(text.encode("utf-8"))


def write_dependency_snapshot(log_dir: Path, binary_dir: Path, env: dict[str, str], vcpkg_root: str) -> dict[str, Any]:
    status_path = binary_dir / "vcpkg_installed" / "vcpkg" / "status"
    packages: list[dict[str, str]] = []
    if status_path.is_file():
        entry: dict[str, str] = {}
        for line in status_path.read_text(encoding="utf-8", errors="replace").splitlines() + [""]:
            if not line:
                if entry.get("Status") == "install ok installed" and entry.get("Feature") is None:
                    packages.append({k: entry[k] for k in ("Package", "Version", "Architecture", "Abi") if k in entry})
                entry = {}
                continue
            if ": " in line:
                key, value = line.split(": ", 1)
                entry[key] = value
    packages.sort(key=lambda p: (p.get("Package", ""), p.get("Architecture", "")))
    summary = {"status_file": str(status_path), "installed_core_packages": len(packages), "packages": packages}
    (log_dir / "dependencies.json").write_bytes((json.dumps(summary, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
    return summary


def verify_install(binary_dir: Path, prefix: Path, env: dict[str, str], log_dir: Path, step_log: list[dict[str, Any]]) -> int:
    if prefix.exists():
        shutil.rmtree(prefix)
    prefix.mkdir(parents=True, exist_ok=True)
    cmake_bin = shutil.which("cmake", path=env.get("PATH")) or "cmake"
    install_argv = [cmake_bin, "--install", str(binary_dir), "--prefix", str(prefix)]
    rec = run_logged("install", install_argv, binary_dir, env, log_dir)
    step_log.append(rec)
    if rec["exit_code"] != 0:
        return rec["exit_code"] or 5
    bindir = prefix / "bin"
    exe = bindir / ("tsumego-eval.exe" if sys.platform.startswith("win") else "tsumego-eval")
    files = sorted(p.name for p in bindir.iterdir()) if bindir.is_dir() else []
    clean_env = minimal_system_env(env, env.get("VCPKG_ROOT", ""))
    if not exe.is_file():
        result = {"ok": False, "reason": f"installed executable missing: {exe}", "bin_files": files}
        (log_dir / "install_verification.json").write_bytes((json.dumps(result, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        return 5
    smoke_argv = [str(exe), "--help"]
    smoke_rec = run_logged("install_smoke", smoke_argv, prefix, clean_env, log_dir)
    step_log.append(smoke_rec)
    result = {
        "ok": smoke_rec["exit_code"] == 0, "prefix": str(prefix), "executable": str(exe),
        "executable_sha256": sha256_file(exe), "bin_files": files, "smoke_path_env": clean_env.get("PATH"),
        "smoke_exit_code": smoke_rec["exit_code"], "smoke_log_sha256": smoke_rec["log_sha256"],
    }
    (log_dir / "install_verification.json").write_bytes((json.dumps(result, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
    return 0 if result["ok"] else 5


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--preset", required=True, help="CMake configure preset name (e.g. windows-debug)")
    parser.add_argument("--source-dir", default=str(REPO_ROOT))
    parser.add_argument("--log-dir", required=True)
    parser.add_argument("--vcpkg-root", help="actual vcpkg root (also exported as VCPKG_ROOT to all steps)")
    parser.add_argument("--vcvars", help="path to vcvars64.bat for MSVC builds (auto-detected on Windows when omitted)")
    parser.add_argument("--steps", default="configure,build,test",
                        help="comma-separated subset of configure,build,test (default: configure,build,test)")
    parser.add_argument("--verify-install", action="store_true",
                        help="after requested steps, run cmake --install into a fresh prefix and smoke tsumego-eval --help")
    parser.add_argument("--install-prefix", help="install prefix directory (default: <log-dir>/install-prefix)")
    parser.add_argument("--ctest-extra-arg", action="append", default=[],
                        help="extra argument appended to ctest (for targeted diagnostic runs, not formal preset runs)")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    source_dir = Path(args.source_dir).resolve()
    log_dir = Path(args.log_dir).resolve()
    log_dir.mkdir(parents=True, exist_ok=True)
    steps_file = log_dir / "steps.json"
    step_records: list[dict[str, Any]] = []
    vcpkg_root = args.vcpkg_root or os.environ.get("VCPKG_ROOT") or ""
    if not vcpkg_root or not (Path(vcpkg_root) / "scripts" / "buildsystems" / "vcpkg.cmake").is_file():
        steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": False, "error": "invalid or missing VCPKG_ROOT",
                                            "vcpkg_root": vcpkg_root}, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        print(f"run_cmake_preset: VCPKG_ROOT is not an actual vcpkg root: {vcpkg_root!r}", file=sys.stderr)
        return 3

    try:
        if sys.platform.startswith("win"):
            vcvars = Path(args.vcvars) if args.vcvars else default_vcvars(args.preset)
            if not vcvars or not vcvars.is_file():
                raise RuntimeError("vcvars64.bat not found; pass --vcvars explicitly")
            env = capture_vcvars_env(vcvars)
            (log_dir / "vcvars_path.txt").write_bytes((str(vcvars) + "\n").encode("utf-8"))
        else:
            env = dict(os.environ)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as exc:
        steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": False, "error": str(exc)},
                                           ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        print(f"run_cmake_preset: environment setup failed: {exc}", file=sys.stderr)
        return 3

    ensure_tool_paths(env, Path(args.vcvars) if args.vcvars else (vcvars if sys.platform.startswith("win") else None))
    env["VCPKG_ROOT"] = str(Path(vcpkg_root).resolve())
    write_environment_info(log_dir, env, source_dir, env["VCPKG_ROOT"])
    cmake_bin = shutil.which("cmake", path=env.get("PATH"))
    ctest_bin = str(Path(cmake_bin).resolve().parent / ("ctest.exe" if sys.platform.startswith("win") else "ctest")) if cmake_bin else None
    if not cmake_bin or not ctest_bin or not Path(ctest_bin).is_file():
        print("run_cmake_preset: cmake/ctest executable not found in tool environment", file=sys.stderr)
        return 3

    requested = [s.strip() for s in args.steps.split(",") if s.strip()]
    allowed = {"configure", "build", "test"}
    if not requested or any(s not in allowed for s in requested):
        print(f"run_cmake_preset: --steps must be a non-empty subset of {sorted(allowed)}", file=sys.stderr)
        return 3
    binary_dir = source_dir / "build" / args.preset
    commands = {
        "configure": [cmake_bin, "--preset", args.preset],
        "build": [cmake_bin, "--build", "--preset", args.preset],
        "test": [ctest_bin, "--preset", args.preset, "--output-on-failure", "--no-tests=error", *args.ctest_extra_arg],
    }
    for name in ("configure", "build", "test"):
        if name not in requested:
            continue
        rec = run_logged(name, commands[name], source_dir, env, log_dir)
        step_records.append(rec)
        steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": False, "steps": step_records},
                                           ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        print(f"{name}: exit={rec['exit_code']} log={rec['log']}", flush=True)
        if rec["exit_code"] != 0:
            return rec["exit_code"] if 1 <= rec["exit_code"] <= 255 else 1
        if name == "configure":
            ident_errors = compiler_identity_errors(binary_dir)
            ident = {"ok": not ident_errors, "errors": ident_errors}
            (log_dir / "compiler_identity.json").write_bytes((json.dumps(ident, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
            if ident_errors:
                steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": False,
                                                    "stage": "compiler_identity", "errors": ident_errors,
                                                    "steps": step_records}, ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
                for err in ident_errors:
                    print(f"run_cmake_preset: compiler identity: {err}", file=sys.stderr)
                return 4
            write_dependency_snapshot(log_dir, binary_dir, env, env["VCPKG_ROOT"])

    if args.verify_install:
        prefix = Path(args.install_prefix).resolve() if args.install_prefix else log_dir / "install-prefix"
        code = verify_install(binary_dir, prefix, env, log_dir, step_records)
        steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": code == 0, "steps": step_records},
                                           ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
        if code != 0:
            print(f"run_cmake_preset: install verification failed (exit {code})", file=sys.stderr)
            return code if 1 <= code <= 255 else 5

    steps_file.write_bytes((json.dumps({"preset": args.preset, "ok": True, "steps": step_records},
                                       ensure_ascii=False, indent=2) + "\n").encode("utf-8"))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
