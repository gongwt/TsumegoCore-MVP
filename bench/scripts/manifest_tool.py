#!/usr/bin/env python3
"""Engine manifest tool: validate, freeze the self hash, verify on-disk assets and the KataGo config.

  manifest_tool.py verify <manifest.json> [--engine-root DIR] [--skip-files] [--stage engine|pre_blind]
  manifest_tool.py write-self-hash <manifest.json>
  manifest_tool.py effective-config <manifest.json>
  manifest_tool.py resolve <manifest.json> [--engine-root DIR]

Asset resolution (the manifest records identity only, never absolute paths):
  engine executable      <engine-root>/engine/<engine.executable_file>
  model                  <engine-root>/model/<model.file>
  runtime DLLs           <engine-root>/engine/<name>
  analysis config        <manifest dir>/<analysis_config.file>
  engine root            --engine-root, else $TSUMEGO_ENGINE_ROOT, else the first existing directory of
                         [<manifest dir>, <manifest dir>/../../.cache/engine] that holds engine/<file>.

verify exits 0 when the manifest is consistent and every referenced file matches its SHA-256 (unless
--skip-files), 1 on any mismatch, 2 on a usage error. The C++ manifest_loader (T3.1) re-checks the document,
the engine binary, the weights and the analysis config independently at process start (its kFull tier adds
the runtime DLLs, which this tool always checks).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

CONFIG_KEYS = {  # KataGo config key -> (manifest field, comparison kind)
    "rules": ("rules", "str"),
    "reportAnalysisWinratesAs": ("report_analysis_winrates_as", "str"),
    "ignorePreRootHistory": ("ignore_pre_root_history", "bool"),
    "ignoreAllHistory": ("ignore_all_history", "bool"),
    "numAnalysisThreads": ("max_analysis_threads", "int"),
    "numSearchThreadsPerAnalysisThread": ("num_search_threads_per_analysis_thread", "int"),
    "nnMaxBatchSize": ("nn_max_batch_size", "int"),
    "cudaUseFP16": ("precision_param", "raw"),
}

# KataGo reads <backendPrefix>UseFP16 (cpp/program/setup.cpp at v1.18.2), so the precision key of
# the frozen config depends on the backend the manifest registers.
PRECISION_KEYS = {
    "cuda-cudnn": "cudaUseFP16",
    "tensorrt": "trtUseFP16",
    "metal": "metalUseFP16",
    "eigen": "eigenUseFP16",
    "opencl-eigen": "openclUseFP16",
}


def precision_key_for(manifest: dict[str, Any]) -> str:
    return PRECISION_KEYS[manifest["engine"]["backend"]]


def load_manifest(path: Path) -> dict[str, Any]:
    return bc.load_json_file(path)


def write_manifest(path: Path, manifest: dict[str, Any]) -> None:
    path.write_bytes((json.dumps(manifest, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))


def freeze_self_hash(path: Path) -> str:
    manifest = load_manifest(path)
    digest = bc.manifest_self_hash(manifest)
    manifest["manifest_sha256"] = digest
    write_manifest(path, manifest)
    return digest


def resolve_engine_root(manifest_path: Path, manifest: dict[str, Any], engine_root: str | None = None) -> Path:
    if engine_root:
        return Path(engine_root)
    if os.environ.get("TSUMEGO_ENGINE_ROOT"):
        return Path(os.environ["TSUMEGO_ENGINE_ROOT"])
    exe = manifest["engine"]["executable_file"]
    for candidate in (manifest_path.parent, manifest_path.parent.parent.parent / ".cache" / "engine"):
        if (candidate / "engine" / exe).is_file():
            return candidate
    return manifest_path.parent.parent.parent / ".cache" / "engine"


def verify_files(manifest: dict[str, Any], manifest_path: Path, engine_root: str | None = None,
                 check_config_content: bool = True) -> tuple[list[str], dict[str, str]]:
    """Verify every referenced file's SHA-256 and the locked analysis-config content."""
    errors: list[str] = []
    resolved: dict[str, str] = {}
    root = resolve_engine_root(manifest_path, manifest, engine_root)
    engine = manifest["engine"]
    model = manifest["model"]
    analysis = manifest["analysis_config"]
    targets: list[tuple[str, Path, str]] = [
        ("engine.executable", root / "engine" / engine["executable_file"], engine["executable_sha256"]),
        ("model", root / "model" / model["file"], model["sha256"]),
        ("analysis_config", manifest_path.parent / analysis["file"], analysis["sha256"]),
    ]
    targets += [("runtime_dll:" + dll["name"], root / "engine" / dll["name"], dll["sha256"])
                for dll in manifest["platform"].get("runtime_dlls", [])]
    config_text: str | None = None
    for label, path, expected in targets:
        resolved[label] = str(path)
        if not path.is_file():
            errors.append(f"{label}: file not found: {path}")
            continue
        actual = bc.sha256_file(path)
        if actual != expected:
            errors.append(f"{label}: SHA-256 mismatch for {path.name}: manifest {expected}, file {actual}")
        if label == "model" and path.stat().st_size != model["bytes"]:
            errors.append(f"model: size {path.stat().st_size} differs from manifest {model['bytes']}")
        if label == "analysis_config":
            try:
                config_text = path.read_bytes().decode("utf-8")
            except UnicodeDecodeError as exc:
                errors.append(f"analysis_config: file is not valid UTF-8 ({exc})")
    if check_config_content and config_text is not None:
        errors.extend(check_analysis_config(manifest, config_text))
    return errors, resolved


def check_analysis_config(manifest: dict[str, Any], config_text: str) -> list[str]:
    """The loaded config must agree with analysis_config: locked rules/viewpoint/history and mirrors."""
    errors: list[str] = []
    try:
        values = bc.parse_katago_config(config_text)
    except bc.DataError as exc:
        return [f"analysis_config: {exc}"]
    analysis = manifest["analysis_config"]

    def as_bool(text: str) -> bool | None:
        lowered = text.strip().lower()
        if lowered in ("true", "1"):
            return True
        if lowered in ("false", "0"):
            return False
        return None

    precision_key = precision_key_for(manifest)
    for key, (field, kind) in CONFIG_KEYS.items():
        key = precision_key if field == "precision_param" else key
        expected = analysis[field]
        if key not in values:
            errors.append(f"analysis_config: {key} must be stated explicitly (expected {expected!r})")
            continue
        raw = values[key]
        if kind == "bool":
            parsed = as_bool(raw)
            if parsed != expected:
                errors.append(f"analysis_config: {key}={raw!r} but manifest locks {field}={expected!r}")
        elif kind == "int":
            if re.fullmatch(r"[0-9]+", raw) is None or int(raw) != expected:
                errors.append(f"analysis_config: {key}={raw!r} but manifest locks {field}={expected!r}")
        elif kind == "str":
            if raw != expected:
                errors.append(f"analysis_config: {key}={raw!r} but manifest locks {field}={expected!r}")
        else:  # raw: verbatim string (auto / true / false)
            if raw != expected:
                errors.append(f"analysis_config: {key}={raw!r} but manifest records {field}={expected!r}")
    for other in set(PRECISION_KEYS.values()) - {precision_key}:
        if other in values:
            errors.append(f"analysis_config: {other} belongs to another backend; {manifest['engine']['backend']} "
                          f"reads {precision_key}")
    try:
        overrides = bc.parse_katago_override_settings(values.get("overrideSettings", ""))
    except bc.DataError as exc:
        return errors + [f"analysis_config: {exc}"]
    if overrides != {k: float(v) for k, v in analysis["startup_overrides"].items()}:
        errors.append(f"analysis_config: overrideSettings {overrides} differ from manifest startup_overrides "
                      f"{analysis['startup_overrides']}")
    return errors


def verify(manifest_path: Path, engine_root: str | None, skip_files: bool, stage: str | None) -> tuple[int, dict[str, Any]]:
    errors: list[str] = []
    try:
        manifest = load_manifest(manifest_path)
    except (OSError, ValueError, bc.DataError) as exc:
        return 2, {"errors": [f"{manifest_path}: {exc}"]}
    errors += [str(e) for e in jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json").validate(manifest)]
    if errors:
        return 2, {"errors": errors}
    errors += bc.check_manifest_semantics(manifest)
    if stage and manifest.get("freeze_stage") != stage:
        errors.append(f"freeze_stage is {manifest.get('freeze_stage')!r}, expected {stage!r}")
    resolved: dict[str, str] = {}
    if not errors and not skip_files:
        file_errors, resolved = verify_files(manifest, manifest_path, engine_root)
        errors += file_errors
    return (1 if errors else 0), {"manifest": manifest, "errors": errors, "resolved": resolved}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="manifest_tool.py", description="Validate and freeze engine manifests.")
    sub = parser.add_subparsers(dest="command", required=True)
    for name in ("verify", "effective-config", "resolve"):
        cmd = sub.add_parser(name)
        cmd.add_argument("manifest")
        if name != "effective-config":
            cmd.add_argument("--engine-root")
        if name == "verify":
            cmd.add_argument("--skip-files", action="store_true")
            cmd.add_argument("--stage", choices=["engine", "pre_blind"])
    cmd = sub.add_parser("write-self-hash")
    cmd.add_argument("manifest")
    args = parser.parse_args(argv)

    manifest_path = Path(args.manifest)
    if args.command == "write-self-hash":
        digest = freeze_self_hash(manifest_path)
        print(digest)
        return 0
    # effective-config only needs the manifest document; verify/resolve also check the on-disk assets.
    skip_files = True if args.command == "effective-config" else getattr(args, "skip_files", False)
    code, result = verify(manifest_path, getattr(args, "engine_root", None), skip_files, getattr(args, "stage", None))
    if args.command == "verify":
        for err in result["errors"]:
            print(f"error: {err}", file=sys.stderr)
        if code == 0:
            print(f"manifest_tool: OK {manifest_path.name} manifest_sha256={result['manifest']['manifest_sha256']}")
        return code
    if result["errors"]:
        for err in result["errors"]:
            print(f"error: {err}", file=sys.stderr)
        return 1
    if args.command == "effective-config":
        print(json.dumps(bc.effective_config_from_manifest(result["manifest"]), ensure_ascii=False, indent=1))
    else:
        for label, path in result["resolved"].items():
            print(f"{label}\t{path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
