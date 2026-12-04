#!/usr/bin/env python3
"""Install and freeze the KataGo v1.18.2 engine of one platform (shared core of scripts/setup_katago_*).

    python bench/scripts/katago_setup.py --os windows [--engine-root DIR] [--manifest FILE] [--verify-only]
        [--backend cuda-cudnn|tensorrt|metal|eigen|opencl-eigen] [--baseline FILE] [--build-dir DIR]
        [--compiler TEXT] [--boost-version X.Y.Z] [--allow-offline] [--force] [--benchmark] [--hostname]

Pipeline: trust anchors (scripts/katago_baseline.json) -> download + SHA-256 -> assemble
<engine-root>/engine and <engine-root>/model -> platform facts -> the engine's own version/revision
report -> bench/manifests/engine_manifest.<os>[.<backend>].json with its self hash -> manifest_tool verify.

The weights are fetched by the same step on every path. The CUDA+cuDNN packages of Windows/Linux are
official release assets; every other backend (TensorRT, Metal, Eigen, OpenCL-Eigen) is built from the
pinned tag, cloned to <engine-root>/source on the first run (--allow-offline needs that checkout).

The engine root defaults to <repo>/.cache/engine; --engine-root or $TSUMEGO_ENGINE_ROOT override it.
Nothing outside the engine root and the manifest is written. Every archive, member and library is
checked against the baseline before it is used; a mismatch stops the run with exit 1.
Exit codes: 0 installed/verified, 1 hash, version or verification failure, 2 usage or environment error.
"""
from __future__ import annotations

import argparse
import datetime as dt
import fnmatch
import json
import mmap
import os
import platform as platform_mod
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import traceback
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import manifest_tool as mt  # noqa: E402

REPO_ROOT = bc.REPO_ROOT
DEFAULT_BASELINE = REPO_ROOT / "scripts" / "katago_baseline.json"
MANIFEST_DIR = REPO_ROOT / "bench" / "manifests"
# v1.18.2 publishes CUDA+cuDNN binaries for these two; every other backend is built from the tag source.
RELEASE_ASSET_OS = ("windows", "linux")
CMAKE_ARGS = {  # upstream cpp/CMakeLists.txt + Compiling.md at tag v1.18.2
    "metal": ["-G", "Ninja", "-DUSE_BACKEND=METAL"],
    "eigen": ["-DUSE_BACKEND=EIGEN"],
    "opencl-eigen": ["-DUSE_BACKEND=OPENCL"],
    "tensorrt": ["-DUSE_BACKEND=TENSORRT"],
}
TRIPLETS = {"windows": "x64-windows", "linux": "x64-linux", "macos": "arm64-osx"}
SUPPORTED_BACKENDS = {  # what the scripts can install per OS; the first entry is the default
    "windows": ("cuda-cudnn", "tensorrt", "eigen", "opencl-eigen"),
    "linux": ("cuda-cudnn", "tensorrt", "eigen", "opencl-eigen"),
    "macos": ("metal", "eigen"),
}
PRECISION_OF = {"true": "fp16", "false": "fp32", "auto": "auto"}
ENGINE_MARKER = ".tsumego-engine"
SYSTEM_LIBRARY_PREFIXES = ("/usr/lib/", "/System/Library/")  # macOS: left untouched, provided by the OS


class SetupError(Exception):
    pass


def log(message: str) -> None:
    print(f"katago_setup: {message}", file=sys.stderr, flush=True)


def running_os() -> str:
    if sys.platform.startswith("win"):
        return "windows"
    return "macos" if sys.platform == "darwin" else "linux"


def utc_now() -> str:
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"


def run(cmd: list[str], *, cwd: Path | None = None, env: dict[str, str] | None = None,
        timeout: float | None = None, check: bool = True) -> subprocess.CompletedProcess:
    try:
        proc = subprocess.run(cmd, cwd=None if cwd is None else str(cwd), env=env, timeout=timeout,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except FileNotFoundError as exc:
        raise SetupError(f"{cmd[0]}: not found on PATH") from exc
    except subprocess.TimeoutExpired as exc:
        raise SetupError(f"{cmd[0]}: timed out after {timeout:g} s") from exc
    if check and proc.returncode != 0:
        tail = (proc.stdout + b"\n" + proc.stderr).decode("utf-8", "replace").strip()[-2000:]
        raise SetupError(f"command failed with {proc.returncode}: {' '.join(cmd[:5])}\n{tail}")
    return proc


def out(proc: subprocess.CompletedProcess) -> str:
    return proc.stdout.decode("utf-8", "replace")


# ---- download and extraction ---------------------------------------------------------------------
def file_matches(path: Path, expected_sha256: str, expected_bytes: int | None) -> bool:
    if not path.is_file():
        return False
    if expected_bytes is not None and path.stat().st_size != expected_bytes:
        return False
    return bc.sha256_file(path) == expected_sha256


def download(url: str, sha256: str, size: int | None, dst: Path, allow_offline: bool) -> None:
    """Make dst hold the URL's content; the baseline hash must match before it is accepted."""
    if file_matches(dst, sha256, size):
        log(f"cached   {dst.name} (sha256 {sha256[:12]}…)")
        return
    if allow_offline:
        raise SetupError(f"--allow-offline: {dst} is missing or does not match the baseline hash")
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.unlink(missing_ok=True)  # a corrupt file must never be kept as if it were the real archive
    part = dst.with_name(dst.name + ".part")
    part.unlink(missing_ok=True)
    log(f"download {url}")
    curl = [candidate for candidate in (shutil.which("curl"), r"C:\Windows\System32\curl.exe")
            if candidate and Path(candidate).is_file()]
    if curl:
        base = [curl[0], "-sS", "-L", "--fail", "--retry", "8", "--retry-delay", "3", "--retry-all-errors",
                "--connect-timeout", "20"]
        proc = subprocess.run(base + ["-C", "-", "-o", str(part), url], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        if proc.returncode != 0:  # e.g. the server refused to resume an interrupted transfer
            part.unlink(missing_ok=True)
            proc = subprocess.run(base + ["-o", str(part), url], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        if proc.returncode != 0:
            detail = proc.stderr.decode("utf-8", "replace").strip()[-500:]
            part.unlink(missing_ok=True)
            raise SetupError(f"download failed ({proc.returncode}): {url}\n{detail}")
    else:
        request = urllib.request.Request(url, headers={"User-Agent": "tsumegocore-katago-setup"})
        with urllib.request.urlopen(request, timeout=60) as response, open(part, "wb") as target:
            shutil.copyfileobj(response, target, 1 << 20)
    actual, actual_size = bc.sha256_file(part), part.stat().st_size
    if actual != sha256 or (size is not None and actual_size != size):
        part.unlink(missing_ok=True)
        raise SetupError(f"SHA-256 mismatch for {dst.name}: baseline {sha256}" + ("" if size is None else f" / {size} bytes")
                         + f", downloaded {actual} / {actual_size} bytes")
    part.replace(dst)
    log(f"verified {dst.name} ({actual_size} bytes)")


def copy_zip_member(archive: Path, member: str, dst: Path) -> None:
    with zipfile.ZipFile(archive) as bundle:
        try:
            info = bundle.getinfo(member)
        except KeyError as exc:
            raise SetupError(f"{archive.name}: expected member {member!r} is missing") from exc
        dst.parent.mkdir(parents=True, exist_ok=True)
        with bundle.open(info) as source, open(dst, "wb") as target:
            shutil.copyfileobj(source, target, 1 << 20)


def copy_tar_glob(archive: Path, root: str, globs: list[str], dst_dir: Path) -> list[str]:
    """Copy the regular files under <root>/ matching any glob into dst_dir, flattened; recreate their
    symlinks as relative links. Returns the installed names (files and symlinks)."""
    with tarfile.open(archive, "r:xz") as bundle:
        members = [m for m in bundle.getmembers() if m.name.startswith(root + "/")]
    if not members:
        raise SetupError(f"{archive.name}: directory {root!r} not found")
    prefix = len(root) + 1
    selected = [m for m in members if any(fnmatch.fnmatchcase(m.name[prefix:], pattern) for pattern in globs)]
    files = [m for m in selected if m.isfile()]
    names = {m.name.rsplit("/", 1)[-1] for m in files}
    dst_dir.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive, "r:xz") as bundle:
        for member in files:
            target = dst_dir / member.name.rsplit("/", 1)[-1]
            source = bundle.extractfile(member)
            if source is None:
                raise SetupError(f"{archive.name}: cannot read {member.name}")
            with source, open(target, "wb") as sink:
                shutil.copyfileobj(source, sink, 1 << 20)
    installed = sorted(names)
    for member in selected:  # NVIDIA archives point some links at absolute paths; keep only the file name
        if member.issym() and member.linkname.rsplit("/", 1)[-1] in names:
            name = member.name.rsplit("/", 1)[-1]
            target = dst_dir / name
            target.unlink(missing_ok=True)
            target.symlink_to(member.linkname.rsplit("/", 1)[-1])
            installed.append(name)
    return sorted(set(installed))


# ---- Windows PE version resource -----------------------------------------------------------------
def pe_version_info(path: Path) -> dict[str, str]:
    """StringFileInfo strings plus fixed_file_version / fixed_product_version of a PE file ({} if none)."""
    result: dict[str, str] = {}
    with open(path, "rb") as handle, mmap.mmap(handle.fileno(), 0, access=mmap.ACCESS_READ) as mm:
        def u16(offset: int) -> int:
            return struct.unpack_from("<H", mm, offset)[0]

        def u32(offset: int) -> int:
            return struct.unpack_from("<I", mm, offset)[0]

        if mm[:2] != b"MZ":
            return {}
        pe = u32(0x3C)
        if mm[pe:pe + 4] != b"PE\0\0":
            return {}
        section_count, optional_size = u16(pe + 6), u16(pe + 20)
        optional = pe + 24
        resource_rva = u32(optional + (96 if u16(optional) == 0x10B else 112) + 2 * 8)  # directory 2 = resources
        if not resource_rva:
            return {}
        spans = []
        for index in range(section_count):
            section = optional + optional_size + 40 * index
            spans.append((u32(section + 12), max(u32(section + 8), u32(section + 16)), u32(section + 20)))

        def offset_of(rva: int) -> int:
            for virtual_address, size, raw_pointer in spans:
                if virtual_address <= rva < virtual_address + size:
                    return rva - virtual_address + raw_pointer
            raise SetupError(f"{path.name}: resource RVA {rva:#x} lies outside every section")

        def entries(directory: int) -> list[tuple[int, int]]:
            named, ids = u16(directory + 12), u16(directory + 14)
            return [(u32(directory + 16 + 8 * i), u32(directory + 20 + 8 * i)) for i in range(named + ids)]

        base = offset_of(resource_rva)
        type_dirs = [value for ident, value in entries(base) if ident < 0x80000000 and ident == 16]  # RT_VERSION
        if not type_dirs:
            return {}
        names = entries(base + (type_dirs[0] & 0x7FFFFFFF))
        langs = entries(base + (names[0][1] & 0x7FFFFFFF))
        data = base + (langs[0][1] & 0x7FFFFFFF)
        start = offset_of(u32(data))
        limit = min(start + u32(data + 4), len(mm))

        def read_key(pos: int) -> tuple[str, int]:
            chars = []
            while pos + 2 <= limit:
                char = u16(pos)
                pos += 2
                if char == 0:
                    return "".join(chars), pos
                chars.append(chr(char))
            raise SetupError(f"{path.name}: unterminated version-resource key")

        def aligned(pos: int) -> int:
            return (pos + 3) & ~3

        def walk(pos: int, end: int) -> None:
            while pos + 6 <= min(end, limit):
                length, value_length, value_type = u16(pos), u16(pos + 2), u16(pos + 4)
                if length < 6:
                    return
                node_end = pos + length
                key, cursor = read_key(pos + 6)
                cursor = aligned(cursor)
                if key == "VS_VERSION_INFO":
                    fixed = cursor  # VS_FIXEDFILEINFO, 52 bytes; wValueLength counts bytes here
                    if u32(fixed) == 0xFEEF04BD:
                        for label, index in (("file", 8), ("product", 16)):
                            ms, ls = u32(fixed + index), u32(fixed + index + 4)
                            result[f"fixed_{label}_version"] = f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"
                    walk(aligned(cursor + value_length), node_end)
                elif key == "StringFileInfo" or re.fullmatch(r"[0-9A-Fa-f]{8}", key):  # container, StringTable id
                    walk(cursor, node_end)
                elif key != "VarFileInfo":  # a string entry is named after its content, e.g. "FileVersion"
                    words = value_length if value_type == 1 else value_length // 2  # wValueLength counts UTF-16 words
                    result[key] = bytes(mm[cursor: cursor + 2 * words]).decode("utf-16-le", "replace").rstrip("\x00")
                pos = aligned(node_end)

        walk(start, limit)
    return result


def dll_version(path: Path, fallback: str | None) -> str | None:
    """Version of a library: its ProductVersion / FileVersion string, else the version of the package it
    came with, else the fixed version info. NVIDIA's CUDA libraries carry only PE-style values such as
    "6,14,11,1284" or a different major, so for them the package version wins."""
    info = pe_version_info(path)
    major = fallback.split(".")[0] if fallback else None
    for key in ("ProductVersion", "FileVersion"):
        value = info.get(key, "").strip()
        if value and re.fullmatch(r"[0-9][0-9A-Za-z. _]{0,62}", value) and (major is None or value.split(".")[0] == major):
            return value
    if fallback:
        return fallback
    value = info.get("fixed_product_version") or info.get("fixed_file_version")
    return value if value and value != "0.0.0.0" else None


# ---- platform facts ------------------------------------------------------------------------------
def arch_name() -> str:
    machine = platform_mod.machine().lower()
    if machine in ("amd64", "x86_64"):
        return "x64"
    if machine in ("arm64", "aarch64"):
        return "arm64"
    raise SetupError(f"unsupported architecture {machine!r}")


def cpu_model(os_name: str) -> str:
    name = platform_mod.processor() or "unknown CPU"
    try:
        if os_name == "windows":
            import winreg
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DESCRIPTION\System\CentralProcessor\0") as key:
                name = winreg.QueryValueEx(key, "ProcessorNameString")[0]
        elif os_name == "macos":
            name = out(run(["sysctl", "-n", "machdep.cpu.brand_string"])).strip()
        else:
            name = next(line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text(encoding="utf-8").splitlines()
                        if line.startswith("model name"))
    except (OSError, StopIteration, SetupError):
        pass
    return f"{name.strip()} ({os.cpu_count() or 0} logical CPUs)"[:256]


def os_version(os_name: str) -> str:
    if os_name == "windows":
        return f"Windows {platform_mod.version()}"[:128]
    if os_name == "macos":
        return f"macOS {platform_mod.mac_ver()[0]}"[:128]
    try:
        return out(run(["sh", "-c", '. /etc/os-release 2>/dev/null && echo "${PRETTY_NAME:-unknown}" || uname -sr'])).strip()[:128]
    except SetupError:
        return platform_mod.platform()[:128]


def nvidia_smi_rows() -> list[list[str]] | None:
    for candidate in (shutil.which("nvidia-smi"), r"C:\Windows\System32\nvidia-smi.exe",
                      r"C:\Program Files\NVIDIA Corporation\NVSMI\nvidia-smi.exe"):
        if candidate and Path(candidate).is_file():
            proc = run([candidate, "--query-gpu=name,driver_version,memory.total", "--format=csv,noheader"], check=False)
            if proc.returncode == 0:
                return [[cell.strip() for cell in line.split(",")] for line in out(proc).splitlines() if line.strip()] or None
    return None


def gpu_facts(os_name: str, backend: str) -> tuple[str, str]:
    """(gpu, gpu_driver) as recorded in the manifest."""
    if backend in ("cuda-cudnn", "tensorrt"):
        rows = nvidia_smi_rows()
        if not rows:
            raise SetupError("the NVIDIA backends need nvidia-smi (a working NVIDIA driver) to record the GPU and driver")
        return "; ".join(f"{row[0]} ({row[2]})" for row in rows)[:256], rows[0][1][:64]
    if backend == "metal":
        chip = ""
        proc = run(["system_profiler", "SPDisplaysDataType", "-json"], check=False)
        if proc.returncode == 0:
            try:
                chip = "; ".join(str(gpu.get("sppci_model") or gpu.get("chip_type") or "Apple GPU")
                                 for gpu in json.loads(out(proc)).get("SPDisplaysDataType", []))
            except ValueError:
                chip = ""
        return (chip or "Apple GPU (Metal)")[:256], f"macOS {platform_mod.mac_ver()[0]}"[:64]
    return "none (CPU backend)", ""


def compiler_facts(os_name: str, build_dir: Path | None, explicit: tuple[str | None, str | None],
                   baseline: dict[str, Any]) -> tuple[str, str]:
    """(compiler, boost_version) of the toolchain that builds tsumego-eval."""
    compiler, boost = explicit
    if build_dir is not None:
        for cmake_file in sorted(build_dir.glob("CMakeFiles/*/CMakeCXXCompiler.cmake"))[:1]:
            text = cmake_file.read_text(encoding="utf-8", errors="replace")
            compiler_id = re.search(r'set\(CMAKE_CXX_COMPILER_ID "([^"]+)"', text)
            version = re.search(r'set\(CMAKE_CXX_COMPILER_VERSION "([^"]+)"', text)
            path = re.search(r'set\(CMAKE_CXX_COMPILER "([^"]+)"', text)
            if compiler is None and compiler_id and version:
                compiler = f"{compiler_id.group(1)} {version.group(1)}"
                tools = re.search(r"[\\/]MSVC[\\/]\d+\.(\d+)\.\d+[\\/]", path.group(1) if path else "")
                if compiler_id.group(1) == "MSVC":
                    compiler += " (v143)" if tools and int(tools.group(1)) < 50 else " (v145)"
        for header in sorted(build_dir.glob("vcpkg_installed/*/include/boost/version.hpp"))[:1]:
            text = header.read_text(encoding="utf-8", errors="replace")
            lib = re.search(r'#define BOOST_LIB_VERSION "(\d+)_(\d+)"', text)  # e.g. "1_92"
            full = re.search(r"#define BOOST_VERSION (\d+)", text)  # e.g. 109200 -> 1.92.0
            if boost is None and lib and full:
                boost = f"{lib.group(1)}.{lib.group(2)}.{int(full.group(1)) % 100}"
    defaults = (baseline.get("toolchain_defaults") or {}).get(os_name) or {}
    compiler, boost = compiler or defaults.get("compiler"), boost or defaults.get("boost_version")
    if not compiler or not boost:
        raise SetupError("cannot determine the tsumego-eval toolchain: pass --build-dir <CMake build tree> or "
                         "--compiler/--boost-version (platform.compiler / platform.boost_version)")
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", boost):
        raise SetupError(f"--boost-version must look like X.Y.Z, got {boost!r}")
    return compiler[:128], boost


def detect_build_dir(os_name: str) -> Path | None:
    for candidate in ("release", "debug", f"{os_name}-release", f"{os_name}-debug", ""):
        path = REPO_ROOT / "build" / candidate
        if path.is_dir() and any(path.glob("CMakeFiles/*/CMakeCXXCompiler.cmake")):
            return path
    return None


# ---- engine layout -------------------------------------------------------------------------------
class EngineRoot:
    def __init__(self, root: Path) -> None:
        self.root = root
        self.downloads = root / "downloads"
        self.engine = root / "engine"
        self.model = root / "model"
        self.source = root / "source"

    def archive(self, name: str) -> Path:
        """Where an archive lives (or will be downloaded to); one nested level is tolerated."""
        for candidate in self.downloads.glob(f"*/{name}"):
            if candidate.is_file():
                return candidate
        return self.downloads / name

    def reset_engine_dir(self, force: bool) -> None:
        if self.engine.is_dir() and any(self.engine.iterdir()):
            if not (self.engine / ENGINE_MARKER).is_file() and not force:
                raise SetupError(f"{self.engine} is not empty and was not generated by this tool "
                                 "(pass --force to replace its contents)")

            def writable(function: Any, target: Any, _info: Any) -> None:
                os.chmod(target, 0o700)
                function(target)

            shutil.rmtree(self.engine, onerror=writable)
        self.engine.mkdir(parents=True, exist_ok=True)
        (self.engine / ENGINE_MARKER).write_text("generated by bench/scripts/katago_setup.py\n", encoding="utf-8")


def runtime_entry(name: str, path: Path, origin: str, version: str | None) -> dict[str, Any]:
    """Manifest entry for a library next to the engine (symlinks are recorded by their content)."""
    return {"name": name, "version": version, "sha256": bc.sha256_file(path), "bytes": path.stat().st_size, "origin": origin}


def fetch_runtimes(ctx: EngineRoot, runtimes: list[dict[str, Any]], allow_offline: bool) -> list[tuple[dict[str, Any], Path]]:
    fetched = []
    for runtime in runtimes:
        archive = ctx.archive(Path(runtime["url"]).name)
        download(runtime["url"], runtime["sha256"], runtime["bytes"], archive, allow_offline)
        fetched.append((runtime, archive))
    return fetched


def runtime_label(runtimes: list[dict[str, Any]]) -> str:
    return " / ".join(runtime["label"].split(" (")[0] for runtime in runtimes)


def weights_file(baseline: dict[str, Any]) -> str:
    return baseline["model"]["name"] + ".bin.gz"


def prepare_weights(ctx: EngineRoot, baseline: dict[str, Any], allow_offline: bool) -> Path:
    """The frozen weights under <engine-root>/model: one step for the prebuilt and the source-build paths."""
    model = baseline["model"]
    weights = ctx.model / weights_file(baseline)
    download(model["url"], model["sha256"], model["bytes"], weights, allow_offline)
    return weights


def assemble_windows(ctx: EngineRoot, baseline: dict[str, Any], force: bool, allow_offline: bool) -> dict[str, Any]:
    spec = baseline["windows"]
    archive = ctx.archive(Path(spec["archive"]["url"]).name)
    download(spec["archive"]["url"], spec["archive"]["sha256"], spec["archive"]["bytes"], archive, allow_offline)
    runtimes = fetch_runtimes(ctx, spec["runtimes"], allow_offline)
    ctx.reset_engine_dir(force)
    library: list[dict[str, Any]] = []
    for member in spec["runtime_members"]:
        target = ctx.engine / member
        copy_zip_member(archive, member, target)
        expected = spec["members"][member]
        if bc.sha256_file(target) != expected["sha256"] or target.stat().st_size != expected["bytes"]:
            raise SetupError(f"{member}: SHA-256 differs from the baseline member hash")
        if member != "katago.exe":
            library.append(runtime_entry(member, target, archive.name, dll_version(target, None)))
    for runtime, runtime_archive in runtimes:
        for member in runtime["members"]:
            name = member.rsplit("/", 1)[-1]
            target = ctx.engine / name
            copy_zip_member(runtime_archive, f"{runtime['root']}/{member}", target)
            library.append(runtime_entry(name, target, runtime_archive.name, dll_version(target, runtime["version"])))
    return {"exe": ctx.engine / "katago.exe", "runtime": library, "env": {},
            "backend_version": runtime_label(spec["runtimes"]),
            "source": {"kind": "release_asset", "url": spec["archive"]["url"], "archive_sha256": spec["archive"]["sha256"],
                       "git_commit": baseline["engine"]["git_commit"], "git_tag": baseline["engine"]["git_tag"],
                       "build_options": [f"official prebuilt package {archive.name}",
                                         f"runtime {runtime_label(spec['runtimes'])} from NVIDIA redistrib archives"]},
            "prerequisites": list(spec["host_prerequisites"])}


def assemble_linux(ctx: EngineRoot, baseline: dict[str, Any], force: bool, allow_offline: bool) -> dict[str, Any]:
    spec = baseline["linux"]
    archive = ctx.archive(Path(spec["archive"]["url"]).name)
    download(spec["archive"]["url"], spec["archive"]["sha256"], spec["archive"]["bytes"], archive, allow_offline)
    runtimes = fetch_runtimes(ctx, spec["runtimes"], allow_offline)
    work = ctx.root / "extract" / "appimage"
    appimage = work / spec["appimage_member"]
    copy_zip_member(archive, spec["appimage_member"], appimage)
    if not file_matches(appimage, spec["appimage_sha256"], spec["appimage_bytes"]):
        raise SetupError(f"{appimage.name}: SHA-256 differs from the baseline AppImage hash")
    appimage.chmod(0o755)
    shutil.rmtree(work / "squashfs-root", ignore_errors=True)
    run([str(appimage), "--appimage-extract"], cwd=work, timeout=900)  # needs no FUSE
    inner = work / spec["inner_executable"]
    if not file_matches(inner, spec["inner_sha256"], spec["inner_bytes"]):
        raise SetupError(f"{inner}: SHA-256 differs from the baseline inner-executable hash")
    ctx.reset_engine_dir(force)
    exe = ctx.engine / "katago"
    shutil.copyfile(inner, exe)
    exe.chmod(0o755)
    library = []
    for bundled in spec["bundled_libs"]:
        target = ctx.engine / bundled.rsplit("/", 1)[-1]
        shutil.copyfile(work / bundled, target)
        target.chmod(0o644)
        library.append(runtime_entry(target.name, target, archive.name, None))
    for runtime, runtime_archive in runtimes:
        for name in copy_tar_glob(runtime_archive, runtime["root"], runtime["members_glob"], ctx.engine):
            library.append(runtime_entry(name, ctx.engine / name, runtime_archive.name, runtime["version"]))
    shutil.rmtree(work / "squashfs-root", ignore_errors=True)
    missing = [name for name in spec["required_sonames"] if not (ctx.engine / name).exists()]
    if missing:
        raise SetupError(f"runtime libraries missing after assembly: {', '.join(missing)}")
    return {"exe": exe, "runtime": library, "env": {"LD_LIBRARY_PATH": str(ctx.engine)},
            "backend_version": runtime_label(spec["runtimes"]),
            "source": {"kind": "release_asset", "url": spec["archive"]["url"], "archive_sha256": spec["archive"]["sha256"],
                       "git_commit": baseline["engine"]["git_commit"], "git_tag": baseline["engine"]["git_tag"],
                       "build_options": [f"official prebuilt AppImage {archive.name} (member sha256 {spec['appimage_sha256'][:16]}…)",
                                         f"extracted with --appimage-extract; the engine is {spec['inner_executable']}",
                                         f"runtime {runtime_label(spec['runtimes'])} from NVIDIA redistrib archives"]},
            "prerequisites": list(spec["host_prerequisites"])}


def assemble_source_build(ctx: EngineRoot, os_name: str, backend: str, baseline: dict[str, Any], force: bool,
                          jobs: int, allow_offline: bool) -> dict[str, Any]:
    engine = baseline["engine"]
    source_dir = ctx.source / "KataGo"
    if not (source_dir / ".git").is_dir():
        if allow_offline:
            raise SetupError(f"--allow-offline: {source_dir} is missing; run once without --allow-offline to clone it")
        ctx.source.mkdir(parents=True, exist_ok=True)
        log(f"cloning {engine['git_url']}")
        # The pinned tag alone is enough; the checkout is verified against git_commit below either way.
        run(["git", "clone", "--quiet", "--branch", engine["git_tag"], "--depth", "1", engine["git_url"], str(source_dir)],
            timeout=3600)
    run(["git", "-C", str(source_dir), "checkout", "--quiet", "--detach", engine["git_commit"]])
    head = out(run(["git", "-C", str(source_dir), "rev-parse", "HEAD"])).strip()
    tag = out(run(["git", "-C", str(source_dir), "describe", "--tags", "--exact-match"], check=False)).strip()
    if head != engine["git_commit"] or tag != engine["git_tag"]:
        raise SetupError(f"source checkout is {head} ({tag or 'no tag'}); baseline pins {engine['git_commit']} ({engine['git_tag']})")
    arguments = CMAKE_ARGS[backend] + ["-DCMAKE_BUILD_TYPE=Release"]
    build = ctx.source / f"build-{backend}"
    if not (build / "CMakeCache.txt").is_file():
        run(["cmake", "-S", str(source_dir / "cpp"), "-B", str(build), *arguments], timeout=1800)
    run(["cmake", "--build", str(build), "--config", "Release", "--target", "katago", "-j", str(jobs)], timeout=14400)
    exe_name = "katago.exe" if os_name == "windows" else "katago"
    built = next((path for path in (build / exe_name, build / "Release" / exe_name) if path.is_file()), None)
    if built is None:
        raise SetupError(f"the build finished but {exe_name} is not in {build}")
    ctx.reset_engine_dir(force)
    exe = ctx.engine / exe_name
    shutil.copyfile(built, exe)
    exe.chmod(0o755)
    runtimes = fetch_runtimes(ctx, (baseline.get(os_name) or {}).get("runtimes", []), allow_offline) if backend == "tensorrt" else []
    library: list[dict[str, Any]] = []
    env: dict[str, str] = {}
    if os_name == "windows":
        collect_windows_build_runtime(ctx, build)
        for runtime, runtime_archive in runtimes:
            for member in runtime["members"]:
                name = member.rsplit("/", 1)[-1]
                copy_zip_member(runtime_archive, f"{runtime['root']}/{member}", ctx.engine / name)
        for dll in sorted(ctx.engine.glob("*.dll")):
            library.append(runtime_entry(dll.name, dll, "CMake build tree / NVIDIA redistrib", dll_version(dll, None)))
    elif os_name == "linux":
        env = {"LD_LIBRARY_PATH": str(ctx.engine)}
        cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
        linked = sorted(set(re.findall(r"^[A-Z0-9_]+_LIBRARY[A-Z0-9_]*:FILEPATH=(/[^:\n]+\.so[0-9.]*)\s*$", cache, re.M)))
        for libfile in linked:  # e.g. TENSORRT_LIBRARY: copy under the name the loader asks for
            source_file = Path(libfile)
            target = ctx.engine / source_file.name
            if source_file.is_file() and not target.exists():
                shutil.copyfile(source_file.resolve(), target)
        for runtime, runtime_archive in runtimes:
            for name in copy_tar_glob(runtime_archive, runtime["root"], runtime["members_glob"], ctx.engine):
                library.append(runtime_entry(name, ctx.engine / name, runtime_archive.name, runtime["version"]))
        recorded = {entry["name"] for entry in library}
        for path in sorted(ctx.engine.iterdir()):
            if path.name not in recorded and path.name != exe_name and path.name != ENGINE_MARKER:
                library.append(runtime_entry(path.name, path, "build tree library named in CMakeCache.txt", None))
        unresolved = [line.split("=>")[0].strip() for line in
                      out(run(["ldd", str(exe)], env=engine_env(env), check=False)).splitlines() if "not found" in line]
        if unresolved:
            raise SetupError("the source-built engine still needs libraries that are neither bundled nor installed: "
                             + ", ".join(unresolved))
    else:
        for name, path in sorted(bundle_macos_dylibs(ctx, exe).items()):
            library.append(runtime_entry(name, path, "Homebrew / toolchain library, bundled via @rpath", None))
    return {"exe": exe, "runtime": library, "env": env, "backend_version": backend,
            "source": {"kind": "source_build", "archive_sha256": None, "git_commit": head, "git_tag": tag,
                       "build_options": [" ".join(["cmake -S cpp -B", f"build-{backend}", *arguments]),
                                         f"cmake --build build-{backend} --config Release --target katago -j {jobs}"]},
            "prerequisites": ["built from the v1.18.2 tag; the engine's own git revision is checked by the version report"]}


def collect_windows_build_runtime(ctx: EngineRoot, build: Path) -> None:
    """Copy the DLLs the built engine needs at run time: vcpkg's bin and DLLs next to linked import libraries."""
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    directories = {path.parent for path in build.glob("vcpkg_installed/*/bin/*.dll")}
    for value in re.findall(r"^[A-Z0-9_]+_LIBRARY[A-Z0-9_]*(?::FILEPATH|_[A-Z0-9]+:FILEPATH)=(.+?\.lib)\s*$", cache, re.M):
        dll = Path(value.strip()).with_name(Path(value.strip()).stem + ".dll")
        if dll.is_file():
            directories.add(dll.parent)
        elif dll.with_name("zlib1.dll").is_file():
            directories.add(dll.parent)
    for directory in sorted(directories):
        for candidate in sorted(directory.glob("*.dll")):
            if not (ctx.engine / candidate.name).exists():
                shutil.copyfile(candidate, ctx.engine / candidate.name)


def otool_libraries(path: Path) -> list[str]:
    return [line.strip().split(" (")[0] for line in out(run(["otool", "-L", str(path)])).splitlines()[1:] if line.strip()]


def otool_rpaths(path: Path) -> list[str]:
    commands = out(run(["otool", "-l", str(path)]))
    return re.findall(r"(?m)^\s*cmd LC_RPATH\n\s*cmdsize \d+\n\s*path (.+?) \(offset \d+\)$", commands)


def bundle_macos_dylibs(ctx: EngineRoot, exe: Path) -> dict[str, Path]:
    """Copy every non-system dylib the engine needs (transitively) next to it, load them via @rpath, re-sign."""
    copied: dict[str, Path] = {}
    pending = [exe]
    while pending:
        current = pending.pop()
        for dependency in otool_libraries(current):
            if not dependency.startswith("/") or dependency.startswith(SYSTEM_LIBRARY_PREFIXES):
                continue
            name = dependency.rsplit("/", 1)[-1]
            if name not in copied:
                copied[name] = ctx.engine / name
                shutil.copyfile(Path(dependency).resolve(), copied[name])
                pending.append(copied[name])
            run(["install_name_tool", "-change", dependency, f"@rpath/{name}", str(current)])
    for path in [exe, *copied.values()]:
        for rpath in otool_rpaths(path):
            if rpath.startswith("/") and not rpath.startswith(SYSTEM_LIBRARY_PREFIXES):
                run(["install_name_tool", "-delete_rpath", rpath, str(path)])
    if "@executable_path" not in otool_rpaths(exe):
        run(["install_name_tool", "-add_rpath", "@executable_path", str(exe)])
    for path in [*copied.values(), exe]:  # arm64 requires a valid signature on every rewritten image
        run(["codesign", "--force", "--sign", "-", str(path)])
    return copied


# ---- engine self-report --------------------------------------------------------------------------
def engine_env(extra: dict[str, str]) -> dict[str, str]:
    env = dict(os.environ)
    for key, value in extra.items():
        env[key] = value + (os.pathsep + env[key] if env.get(key) else "")
    return env


def engine_report(exe: Path, env: dict[str, str]) -> dict[str, str]:
    """`katago version`: the engine's own idea of its version, revision and backend."""
    report: dict[str, str] = {}
    for line in out(run([str(exe), "version"], env=env, timeout=600)).splitlines():
        if line.startswith("KataGo v"):
            report["version"] = line[len("KataGo v"):].strip()
        for label, key in (("Git revision: ", "git_revision"), ("Using ", "backend"), ("Compiled with ", "compiled")):
            if line.startswith(label):
                report[key] = line[len(label):].strip()
    if report.get("version") != bc.FROZEN_ENGINE_VERSION:
        raise SetupError(f"{exe.name} reports version {report.get('version')!r}, expected {bc.FROZEN_ENGINE_VERSION}")
    return report


def run_benchmark(exe: Path, env: dict[str, str], model: Path, analysis: int, search: int, batch: int,
                   precision_key: str, precision: str) -> str:
    with tempfile.TemporaryDirectory(prefix="tsumego-bench-") as tmp:
        config = Path(tmp) / "bench_gtp.cfg"  # katago benchmark reads a GTP-style config
        config.write_text(f"maxVisits = 800\nnumSearchThreads = {search}\n{precision_key} = {precision}\n", encoding="utf-8")
        text = out(run([str(exe), "benchmark", "-config", str(config), "-model", str(model), "-v", "800", "-t", str(search),
                        "-n", str(analysis), "-fixed-batch-size", str(batch), "-no-server-thread-test",
                        "-no-half-batch-size-test"], env=env, timeout=1800))
    rates = re.findall(r"(\d+) / (\d+) positions, visits/s = ([0-9.]+)", text)
    if not rates:
        raise SetupError("katago benchmark printed no visits/s result")
    done, total, rate = rates[-1]
    return f"{done}/{total} positions done at {rate} visits/s"


# ---- manifest ------------------------------------------------------------------------------------
def analysis_config_section(cfg: Path, backend: str, processes: int, queue: int) -> dict[str, Any]:
    values = bc.parse_katago_config(cfg.read_bytes().decode("utf-8"))
    precision_key = mt.precision_key_for({"engine": {"backend": backend}})
    required = ["rules", "reportAnalysisWinratesAs", "ignorePreRootHistory", "ignoreAllHistory", "numAnalysisThreads",
                "numSearchThreadsPerAnalysisThread", "nnMaxBatchSize", precision_key]
    missing = [key for key in required if key not in values]
    if missing:
        raise SetupError(f"{cfg.name} must state {', '.join(missing)}")

    def as_bool(key: str) -> bool:
        if values[key].strip().lower() in ("true", "1"):
            return True
        if values[key].strip().lower() in ("false", "0"):
            return False
        raise SetupError(f"{cfg.name}: {key} must be true or false, got {values[key]!r}")

    return {
        "file": cfg.name, "sha256": bc.sha256_file(cfg),
        "rules": values["rules"], "report_analysis_winrates_as": values["reportAnalysisWinratesAs"],
        "ignore_pre_root_history": as_bool("ignorePreRootHistory"), "ignore_all_history": as_bool("ignoreAllHistory"),
        "max_analysis_threads": int(values["numAnalysisThreads"]),
        "num_search_threads_per_analysis_thread": int(values["numSearchThreadsPerAnalysisThread"]),
        "nn_max_batch_size": int(values["nnMaxBatchSize"]),
        "engine_process_count": processes,
        "max_in_flight": int(values["numAnalysisThreads"]),  # never more in flight than the engine analyses at once
        "max_queue": queue,
        "trt_engine_cache_dir": "trt-cache" if backend == "tensorrt" else None,  # relative to the engine root
        "precision_param": values[precision_key],
        "startup_overrides": bc.parse_katago_override_settings(values.get("overrideSettings", "")),
    }


def build_manifest(baseline: dict[str, Any], os_name: str, backend: str, created_by: str, facts: dict[str, Any]) -> dict[str, Any]:
    engine, model, analysis = baseline["engine"], baseline["model"], facts["analysis"]
    runtime = sorted(facts["runtime"], key=lambda entry: entry["name"])
    names = [entry["name"] for entry in runtime]
    if len(names) != len(set(names)):
        raise SetupError("duplicate runtime library names: " + ", ".join(sorted({n for n in names if names.count(n) > 1})))
    platform_section: dict[str, Any] = {
        "os": os_name, "os_version": facts["os_version"], "arch": facts["arch"], "hardware": facts["hardware"],
        "gpu": facts["gpu"], "gpu_driver": facts["gpu_driver"], "backend_version": facts["backend_version"],
        "precision": PRECISION_OF[analysis["precision_param"]],
        "compiler": facts["compiler"], "boost_version": facts["boost"], "vcpkg_triplet": TRIPLETS[os_name],
        "runtime_dlls": runtime,
    }
    if facts["prerequisites"]:
        platform_section["system_prerequisites"] = facts["prerequisites"][:64]
    if facts["hostname"]:
        platform_section["hostname"] = facts["hostname"][:128]
    return {
        "schema_version": 1, "freeze_stage": "engine",
        "created_utc": facts["created_utc"], "created_by": created_by, "notes": facts["notes"],
        "engine": {"name": engine["name"], "version": engine["version"], "backend": backend,
                   "executable_file": facts["exe"].name, "executable_sha256": bc.sha256_file(facts["exe"]),
                   "source": facts["source"]},
        "model": {"name": model["name"], "file": weights_file(baseline), "source": model["url"],
                  "sha256": bc.sha256_file(facts["weights"]), "bytes": facts["weights"].stat().st_size},
        "platform": platform_section,
        "analysis_config": analysis,
    }


def finish_manifest(path: Path, manifest: dict[str, Any]) -> str:
    """Write the manifest with its self hash; an unchanged manifest keeps created_utc (re-runs stay diff-free)."""
    if path.is_file():
        try:
            previous = json.loads(path.read_bytes().decode("utf-8"))
            if isinstance(previous.get("created_utc"), str):
                manifest["created_utc"] = previous["created_utc"]
        except ValueError:
            pass
    manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes((json.dumps(manifest, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))
    return manifest["manifest_sha256"]


def check_identity(manifest: dict[str, Any], baseline: dict[str, Any], report: dict[str, str], os_name: str) -> None:
    """The engine's self-report and the baseline must agree with what the manifest is about to claim."""
    if report.get("git_revision") != baseline["engine"]["git_commit"]:
        raise SetupError(f"engine reports git revision {report.get('git_revision')!r}; baseline pins {baseline['engine']['git_commit']}")
    if manifest["model"]["sha256"] != baseline["model"]["sha256"] or manifest["model"]["bytes"] != baseline["model"]["bytes"]:
        raise SetupError("weights do not match the baseline model identity")
    if manifest["engine"]["source"]["kind"] == "release_asset":
        pinned = (baseline["windows"]["members"]["katago.exe"]["sha256"] if os_name == "windows"
                  else baseline["linux"]["inner_sha256"])
        if manifest["engine"]["executable_sha256"] != pinned:
            raise SetupError("engine executable differs from the baseline hash")


# ---- commands ------------------------------------------------------------------------------------
def suffix_for(os_name: str, backend: str) -> str:
    """Platform tag shared by the manifest and the frozen analysis config: <os> for the default backend."""
    return os_name if backend == SUPPORTED_BACKENDS[os_name][0] else f"{os_name}-{backend}"


def default_manifest_path(os_name: str, backend: str) -> Path:
    return MANIFEST_DIR / f"engine_manifest.{suffix_for(os_name, backend)}.json"


def analysis_config_path(os_name: str, backend: str) -> Path:
    return MANIFEST_DIR / f"analysis.{suffix_for(os_name, backend)}.cfg"


def backend_of_config(path: Path) -> tuple[str, str] | None:
    """(os, backend) a bench/manifests/analysis.*.cfg belongs to, or None."""
    for os_name, backends in SUPPORTED_BACKENDS.items():
        for backend in backends:
            if path.name == analysis_config_path(os_name, backend).name:
                return os_name, backend
    return None


def normalize(args: argparse.Namespace) -> argparse.Namespace:
    """Apply the per-OS default backend and reject combinations the scripts cannot install."""
    args.backend = args.backend or SUPPORTED_BACKENDS[args.os][0]
    if args.backend not in SUPPORTED_BACKENDS[args.os]:
        raise SetupError(f"backend {args.backend} cannot be installed for {args.os} "
                         f"(supported: {', '.join(SUPPORTED_BACKENDS[args.os])})")
    return args


def install(args: argparse.Namespace, baseline: dict[str, Any]) -> int:
    os_name, backend, force, allow_offline = args.os, args.backend, args.force, args.allow_offline
    if os_name != running_os():
        raise SetupError(f"--os {os_name}: the engine can only be installed on that platform (this is {running_os()})")
    release = backend == "cuda-cudnn" and os_name in RELEASE_ASSET_OS
    ctx = EngineRoot(Path(args.engine_root).resolve())
    cfg = analysis_config_path(os_name, backend)
    if not cfg.is_file():
        raise SetupError(f"frozen analysis config {cfg} is missing")
    analysis = analysis_config_section(cfg, backend, args.processes, args.queue)
    ctx.root.mkdir(parents=True, exist_ok=True)
    weights = prepare_weights(ctx, baseline, allow_offline)  # first: a missing download fails before a long build
    if release:
        built = {"windows": assemble_windows, "linux": assemble_linux}[os_name](ctx, baseline, force, allow_offline)
    else:
        built = assemble_source_build(ctx, os_name, backend, baseline, force, args.jobs, allow_offline)
    env = engine_env(built["env"])
    report = engine_report(built["exe"], env)
    build_dir = Path(args.build_dir) if args.build_dir else detect_build_dir(os_name)
    compiler, boost = compiler_facts(os_name, build_dir, (args.compiler, args.boost_version), baseline)
    gpu, driver = gpu_facts(os_name, backend)
    backend_version = built["backend_version"]
    if report.get("compiled"):
        backend_version = f"{report['compiled']} / {backend_version}"
    notes = f"Engine self-report: {report.get('backend', 'unknown backend')}; git revision {report.get('git_revision')}."
    if args.benchmark:
        notes += (" Benchmark, 800 visits per position, fixed batch "
                  f"{analysis['nn_max_batch_size']}, {analysis['max_analysis_threads']} analysis thread(s) x "
                  f"{analysis['num_search_threads_per_analysis_thread']} search threads: " + run_benchmark(
                      built["exe"], env, weights, analysis["max_analysis_threads"],
                      analysis["num_search_threads_per_analysis_thread"], analysis["nn_max_batch_size"],
                      mt.precision_key_for({"engine": {"backend": backend}}), analysis["precision_param"]) + ".")
    facts = {
        "exe": built["exe"], "weights": weights, "runtime": built["runtime"], "source": built["source"],
        "analysis": analysis, "os_version": os_version(os_name), "arch": arch_name(), "hardware": cpu_model(os_name),
        "gpu": gpu, "gpu_driver": driver, "backend_version": backend_version[:128],
        "compiler": compiler, "boost": boost, "prerequisites": list(built["prerequisites"]),
        "hostname": platform_mod.node() if args.hostname else "", "notes": notes[:4096], "created_utc": utc_now(),
    }
    manifest = build_manifest(baseline, os_name, backend, args.created_by, facts)
    check_identity(manifest, baseline, report, os_name)
    manifest_path = Path(args.manifest) if args.manifest else default_manifest_path(os_name, backend)
    digest = finish_manifest(manifest_path, manifest)
    log(f"wrote {manifest_path}")
    code, result = mt.verify(manifest_path, str(ctx.root), False, "engine")
    for error in result["errors"]:
        log(f"error: {error}")
    if code != 0:
        return 1
    print(f"katago_setup: OK {manifest_path.name} manifest_sha256={digest} engine_root={ctx.root}")
    return 0


def verify_only(args: argparse.Namespace, baseline: dict[str, Any]) -> int:
    del baseline
    manifest_path = Path(args.manifest) if args.manifest else default_manifest_path(args.os, args.backend)
    code, result = mt.verify(manifest_path, args.engine_root, False, "engine")
    for error in result["errors"]:
        log(f"error: {error}")
    if code != 0:
        return 1 if code == 1 else 2
    print(f"katago_setup: OK {manifest_path.name} manifest_sha256={result['manifest']['manifest_sha256']}")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="katago_setup.py", description="Install and freeze the KataGo v1.18.2 engine.")
    parser.add_argument("--os", choices=sorted(SUPPORTED_BACKENDS), default=running_os())
    parser.add_argument("--engine-root", default=os.environ.get("TSUMEGO_ENGINE_ROOT") or str(REPO_ROOT / ".cache" / "engine"),
                        help="asset directory (default <repo>/.cache/engine, or $TSUMEGO_ENGINE_ROOT)")
    parser.add_argument("--manifest", help="default bench/manifests/engine_manifest.<os>[-<backend>].json")
    parser.add_argument("--baseline", default=str(DEFAULT_BASELINE))
    parser.add_argument("--backend", choices=sorted({b for backends in SUPPORTED_BACKENDS.values() for b in backends}),
                        help="default: the official CUDA+cuDNN package on Windows/Linux, Metal on macOS")
    parser.add_argument("--verify-only", action="store_true", help="only re-check the manifest, its files and the config locks")
    parser.add_argument("--build-dir", help="CMake build tree of tsumego-eval, read for compiler and Boost versions")
    parser.add_argument("--compiler", help="override platform.compiler")
    parser.add_argument("--boost-version", help="override platform.boost_version")
    parser.add_argument("--processes", type=int, default=1, help="analysis_config.engine_process_count (default 1)")
    parser.add_argument("--queue", type=int, default=64, help="analysis_config.max_queue (default 64)")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 1, help="parallel compile jobs for source builds")
    parser.add_argument("--allow-offline", action="store_true",
                        help="never touch the network: the weights, every archive and (for a source build) the KataGo "
                             "checkout must already be in the engine root")
    parser.add_argument("--force", action="store_true", help="replace an engine directory this tool did not generate")
    parser.add_argument("--benchmark", action="store_true", help="also run a short katago benchmark and record its rate")
    parser.add_argument("--hostname", action="store_true", help="record the machine's hostname in the manifest")
    parser.add_argument("--created-by", default="bench/scripts/katago_setup.py")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        normalize(args)
        baseline = json.loads(Path(args.baseline).read_bytes().decode("utf-8"))
        return verify_only(args, baseline) if args.verify_only else install(args, baseline)
    except SetupError as exc:
        log(f"error: {exc}")
        return 1
    except (OSError, ValueError, KeyError, TypeError, bc.DataError) as exc:
        if os.environ.get("TSUMEGO_SETUP_TRACE"):
            traceback.print_exc()
        log(f"error: {type(exc).__name__}: {exc}")
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
