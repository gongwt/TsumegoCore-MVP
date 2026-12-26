#!/usr/bin/env python3
"""Validate a problem JSONL dataset: schema, semantic rules, catalog linkage, split and isomorphism dedup.

Checks
  * UTF-8 (no BOM), LF or CRLF, one JSON object per line, no blank lines
  * problem_jsonl.schema.json (stdlib subset validator) for every record
  * semantic rules: flat 19x19 SGF with PL, target on a stone / intersecting its chain, history-origin
    consistency, unique problem_id, annotation hygiene (labels only in regression cases)
  * optional catalog linkage (1:1 problem ids, dataset name, tags, no unknown answers)
  * --check-split: group counts basic_life_kill,ko_seki,sente_score,advanced and the frozen budget
    tiers (core 32 / advanced 64, explicit on every record)
  * --expected-framing-positive-count: regression-case mode (purpose/expected required)
  * --check-intra-dedup: D4 + color-swap isomorphism inside the file (any duplicate fails)
  * --manifest: frozen default budget and config mapping checks

Exit codes: 0 valid, 1 validation failure, 2 usage error.
"""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

SPLIT_GROUPS = ("basic_life_kill", "ko_seki", "sente_score", "advanced")
SPLIT_BUDGETS = (32, 32, 32, 64)  # 380 core problems at 32, 120 advanced at 64 (design doc)


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="validate_dataset.py",
        description="Validate a TsumegoCore problem JSONL dataset against its schema and dataset rules.",
    )
    parser.add_argument("--input", required=True, help="problem JSONL file")
    parser.add_argument("--schema", default=str(bc.SCHEMA_DIR / "problem_jsonl.schema.json"))
    parser.add_argument("--catalog", help="benchmark catalog JSON (labels; required for --check-split)")
    parser.add_argument("--expected-count", type=int, help="exact number of records")
    parser.add_argument("--check-intra-dedup", action="store_true", help="fail on any D4 + color-swap isomorphism inside the file")
    parser.add_argument("--expected-framing-positive-count", type=int, metavar="N",
                        help="regression-case mode: every record carries purpose/expected and exactly N have framing_supported=true")
    parser.add_argument("--check-split", metavar="A,B,C,D",
                        help="expected counts for basic_life_kill,ko_seki,sente_score,advanced (requires --catalog); "
                             "also enforces explicit budget tiers 32/32/32/64")
    parser.add_argument("--manifest", help="engine_manifest.json: frozen default budget and config mapping")
    parser.add_argument("--require-position-coverage", action="store_true",
                        help="regression mode only: require non-zero corner, edge and center framing positives")
    parser.add_argument("--require-tag", action="append", default=[], metavar="TAG[:MIN]",
                        help="require at least MIN (default 1) catalog entries carrying TAG")
    parser.add_argument("--report", help="write an audit JSON (effective budgets, canonical keys, counts)")
    parser.add_argument("--quiet", action="store_true")
    return parser


def _load_json(path: Path, errors: list[str]) -> Any:
    try:
        return bc.load_json_file(path)
    except (OSError, ValueError, bc.DataError) as exc:
        errors.append(f"{path}: cannot load JSON ({exc})")
        return None


def position_class(view: bc.ProblemView) -> str:
    """Deterministic position bucket of the target for quota auditing (6-line corner / edge band, rest center).

    corner: min(r, 18-r) < 6 and min(c, 18-c) < 6; edge: min(r, 18-r) < 6 or min(c, 18-c) < 6 outside corner;
    center: otherwise. Uses target_coord when present, else the integer-rounded mean of target_zone points.
    """
    if view.target_coord is not None:
        r, c = view.target_coord
    elif view.target_zone:
        pts = sorted(view.target_zone)
        r = round(sum(p[0] for p in pts) / len(pts))
        c = round(sum(p[1] for p in pts) / len(pts))
    else:
        r, c = 9, 9
    dr, dc = min(r, 18 - r), min(c, 18 - c)
    if dr < 6 and dc < 6:
        return "corner"
    if dr < 6 or dc < 6:
        return "edge"
    return "center"


def _load_manifest(path: str, errors: list[str]) -> dict[str, Any] | None:
    manifest_path = Path(path)
    manifest = _load_json(manifest_path, errors)
    if manifest is None:
        return None
    schema = jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json")
    faults = schema.validate(manifest)
    if faults:
        errors.extend(f"manifest {e}" for e in faults)
        return None
    errors.extend(f"manifest: {e}" for e in bc.check_manifest_semantics(manifest))
    return manifest


def validate(args: argparse.Namespace) -> tuple[int, dict[str, Any]]:
    errors: list[str] = []
    input_path = Path(args.input)
    report: dict[str, Any] = {"input": str(input_path), "records": 0}
    defaults: dict[str, int] = bc.DEFAULT_BUDGET
    if args.manifest:
        manifest = _load_manifest(args.manifest, errors)
        if manifest is not None and manifest.get("solver_config"):
            defaults = manifest["solver_config"]["default_budget"]

    schema = jl.Validator.from_file(args.schema)
    regression_mode = args.expected_framing_positive_count is not None

    try:
        lines = list(bc.iter_jsonl(input_path))
    except bc.DataError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1, report
    if lines:
        report["input_sha256"] = bc.sha256_file(input_path)

    views: dict[str, bc.ProblemView] = {}
    records: dict[str, dict[str, Any]] = {}
    for line_no, _raw, obj in lines:
        faults = schema.validate(obj)
        if faults:
            errors.extend(f"{input_path.name}:{line_no}: {err}" for err in faults)
            continue
        try:
            view = bc.problem_view(obj)
            bc.replay_history(view)
            if any(type(v) is not int for v in obj.get("budget", {}).values()):
                raise bc.DataError("budget fields require integer literals")
        except bc.DataError as exc:
            errors.append(f"{input_path.name}:{line_no}: {exc}")
            continue
        if view.problem_id in views:
            errors.append(f"{input_path.name}:{line_no}: duplicate problem_id {view.problem_id!r}")
            continue
        has_annotation = "expected" in obj or "purpose" in obj
        if regression_mode and not has_annotation:
            errors.append(f"{input_path.name}:{line_no}: regression case {view.problem_id!r} must carry purpose/expected")
        if not regression_mode and has_annotation:
            errors.append(f"{input_path.name}:{line_no}: solver input {view.problem_id!r} must not carry label fields (purpose/expected)")
        views[view.problem_id] = view
        records[view.problem_id] = obj
    report["records"] = len(views)

    if args.expected_count is not None and len(views) != args.expected_count:
        errors.append(f"expected {args.expected_count} records, found {len(views)}")

    catalog: dict[str, Any] | None = None
    entries: dict[str, dict[str, Any]] = {}
    if args.catalog:
        catalog = _load_json(Path(args.catalog), errors)
        if catalog is not None:
            faults = jl.Validator.from_file(bc.SCHEMA_DIR / "benchmark_catalog.schema.json").validate(catalog)
            if faults:
                report["errors"] = errors + [f"catalog: {err}" for err in faults]
                return 1, report
            if catalog.get("dataset") and f"{catalog['dataset']}.jsonl" != input_path.name:
                errors.append(f"catalog dataset {catalog['dataset']!r} does not match input file {input_path.name!r}")
            for entry in catalog.get("problems", []):
                pid = entry.get("problem_id")
                if pid in entries:
                    errors.append(f"catalog: duplicate problem_id {pid!r}")
                entries[pid] = entry
            missing = sorted(set(views) - set(entries))
            extra = sorted(set(entries) - set(views))
            if missing:
                errors.append(f"catalog is missing entries for {len(missing)} problems, e.g. {missing[:3]}")
            if extra:
                errors.append(f"catalog has {len(extra)} entries not present in the input, e.g. {extra[:3]}")
            try:
                bc.check_catalog_labels(catalog, views)
            except bc.DataError as exc:
                errors.append(f"catalog: {exc}")
            group_counts: dict[str, int] = {}
            for entry in entries.values():
                group_counts[entry.get("group", "?")] = group_counts.get(entry.get("group", "?"), 0) + 1
            report["group_counts"] = group_counts
            for requirement in args.require_tag:
                tag, _, min_text = requirement.partition(":")
                minimum = int(min_text) if min_text else 1
                count = sum(1 for entry in entries.values() if tag in entry.get("tags", []))
                if count < minimum:
                    errors.append(f"catalog: tag {tag!r} found on {count} entries, expected at least {minimum}")
            if args.check_split:
                try:
                    expected = [int(x) for x in args.check_split.split(",")]
                except ValueError:
                    errors.append(f"--check-split must be four integers, got {args.check_split!r}")
                    expected = []
                if len(expected) == len(SPLIT_GROUPS):
                    report["split"] = {g: group_counts.get(g, 0) for g in SPLIT_GROUPS}
                    for group, want in zip(SPLIT_GROUPS, expected):
                        if group_counts.get(group, 0) != want:
                            errors.append(f"split: group {group} has {group_counts.get(group, 0)} problems, expected {want}")
                    for group in group_counts:
                        if group not in SPLIT_GROUPS:
                            errors.append(f"split: group {group!r} is not allowed in a split-checked dataset")
                    for pid, entry in entries.items():
                        expected_budget = SPLIT_BUDGETS[SPLIT_GROUPS.index(entry["group"])] if entry["group"] in SPLIT_GROUPS else None
                        explicit = (records.get(pid, {}).get("budget") or {}).get("total_query_budget")
                        if explicit is None:
                            errors.append(f"{pid}: split-checked datasets must state budget.total_query_budget explicitly")
                        elif expected_budget is not None and explicit != expected_budget:
                            errors.append(f"{pid}: group {entry['group']} must use total_query_budget={expected_budget}, got {explicit}")
                elif expected:
                    errors.append(f"--check-split needs exactly {len(SPLIT_GROUPS)} values")

    if regression_mode:
        positives = [pid for pid, obj in records.items() if obj.get("expected", {}).get("framing_supported") is True]
        report["framing_positive_count"] = len(positives)
        positions = {"corner": 0, "edge": 0, "center": 0}
        for pid in positives:
            positions[position_class(views[pid])] += 1
        report["framing_positive_positions"] = positions
        if len(positives) != args.expected_framing_positive_count:
            errors.append(f"expected exactly {args.expected_framing_positive_count} framing positives, found {len(positives)}")
        if args.require_position_coverage and any(count == 0 for count in positions.values()):
            errors.append(f"framing positives must cover corner, edge and center; got {positions}")

    if args.check_intra_dedup:
        iso: dict[str, list[str]] = {}
        layout: dict[str, list[str]] = {}
        for pid, view in views.items():
            iso_key, layout_only = bc.problem_keys(view)
            iso.setdefault(iso_key, []).append(pid)
            layout.setdefault(layout_only, []).append(pid)
        collisions = sorted(ids for ids in iso.values() if len(ids) > 1)
        near = sorted(ids for ids in layout.values() if len(ids) > 1)
        report["isomorphism_groups"] = len(iso)
        report["isomorphism_collisions"] = collisions
        report["layout_only_collisions"] = near
        for ids in collisions:
            errors.append(f"intra-set isomorphism collision (D4 + color swap): {ids}")
        for ids in near:
            if not any(set(ids) == set(c) for c in collisions):
                print(f"note: same layout with different targets (not a collision): {ids}", file=sys.stderr)

    report["effective_budget"] = {
        pid: bc.effective_budget(obj, defaults) for pid, obj in sorted(records.items())
    }
    report["canonical_keys_sha256"] = {
        pid: bc.sha256_bytes(bc.problem_keys(view)[0].encode("utf-8")) for pid, view in sorted(views.items())
    }
    report["errors"] = errors
    return (1 if errors else 0), report


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    if args.check_split and not args.catalog:
        print("error: --check-split requires --catalog", file=sys.stderr)
        return 2
    if args.require_position_coverage and args.expected_framing_positive_count is None:
        print("error: --require-position-coverage requires --expected-framing-positive-count", file=sys.stderr)
        return 2
    if args.report:
        protected = {bc.os_path_key(p) for p in (args.input, args.catalog, args.manifest, args.schema) if p}
        if bc.os_path_key(args.report) in protected:
            print("error: --report must not overwrite input, catalog, manifest or schema", file=sys.stderr)
            return 2
    try:
        code, report = validate(args)
    except (OSError, ValueError, bc.DataError, jl.SchemaError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    if args.report:
        Path(args.report).write_bytes((json.dumps(report, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))
    if code != 0:
        for err in report["errors"]:
            print(f"error: {err}", file=sys.stderr)
        print(f"validate_dataset: FAILED with {len(report['errors'])} error(s) on {report['records']} record(s)", file=sys.stderr)
    elif not args.quiet:
        print(f"validate_dataset: OK ({report['records']} record(s){', split ' + str(report['split']) if 'split' in report else ''})")
    return code


if __name__ == "__main__":
    raise SystemExit(main())
