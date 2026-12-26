#!/usr/bin/env python3
"""Detect D4 + color-swap isomorphic duplicates within and across problem JSONL files.

An isomorphism is any of the 8 square symmetries combined with an optional color swap (stones and
side to move). Two problems collide when their canonical keys (stones, side to move, target points)
are equal; history is deliberately ignored so the same shape under any history still collides.
Same-layout problems with different targets are reported separately as near duplicates.

Usage
  check_isomorphism_disjoint.py --tune A.jsonl --blind B.jsonl [--extra C.jsonl ...] --report audit.json
  check_isomorphism_disjoint.py --intra FILE [--intra FILE ...]
  check_isomorphism_disjoint.py --selftest

Exit codes: 0 disjoint, 1 collision found, 2 usage or input error.
"""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

SCRIPT = Path(__file__).resolve()


def load_keys(path: Path) -> dict[str, tuple[str, str]]:
    """problem_id -> (isomorphism key, layout key) for one JSONL file."""
    out: dict[str, tuple[str, str]] = {}
    for _line_no, _raw, obj in bc.iter_jsonl(path):
        view = bc.problem_view(obj)
        if view.problem_id in out:
            raise bc.DataError(f"{path.name}: duplicate problem_id {view.problem_id!r}")
        out[view.problem_id] = bc.problem_keys(view)
    return out


def find_collisions(files: dict[str, dict[str, tuple[str, str]]]) -> dict[str, Any]:
    """Collision report across named files. A group is intra-set when all ids come from one file."""
    iso: dict[str, list[tuple[str, str]]] = {}
    layout: dict[str, list[tuple[str, str]]] = {}
    for name, keys in files.items():
        for pid, (iso_key, layout_only) in keys.items():
            iso.setdefault(iso_key, []).append((name, pid))
            layout.setdefault(layout_only, []).append((name, pid))
    intra = sorted(sorted(members) for members in iso.values()
                   if len(members) > 1 and len({m[0] for m in members}) == 1)
    cross = sorted(sorted(members) for members in iso.values() if len({m[0] for m in members}) > 1)
    # Near duplicates: same layout class but not the exact same member set as an isomorphism class,
    # i.e. the problems differ only by their target points.
    iso_member_sets = {frozenset(members) for members in iso.values()}
    near = sorted(sorted(members) for members in layout.values()
                  if len(members) > 1 and frozenset(members) not in iso_member_sets)
    return {
        "files": {name: len(keys) for name, keys in files.items()},
        "distinct_isomorphism_classes": len(iso),
        "intra_set_collisions": sorted(intra),
        "cross_set_collisions": sorted(cross),
        "layout_only_near_duplicates": sorted(near),
    }


def _write_report(path: Path, report: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes((json.dumps(report, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))


def run_check(args: argparse.Namespace) -> int:
    files: dict[str, dict[str, tuple[str, str]]] = {}
    for name, value in (("tune", args.tune), ("blind", args.blind), *((f"extra[{i}]", p) for i, p in enumerate(args.extra or [])),
                        *((f"intra[{i}]", p) for i, p in enumerate(args.intra or []))):
        if value:
            files[name] = load_keys(Path(value))
    if not files:
        print("error: nothing to check (pass --tune/--blind/--extra or --intra)", file=sys.stderr)
        return 2
    report = find_collisions(files)
    for name, value in (("tune", args.tune), ("blind", args.blind), *((f"extra[{i}]", p) for i, p in enumerate(args.extra or [])),
                        *((f"intra[{i}]", p) for i, p in enumerate(args.intra or []))):
        if value:
            report.setdefault("sha256", {})[name] = bc.sha256_file(value)
    catalogs = {"tune": args.tune_catalog, "blind": args.blind_catalog}
    if any(catalogs.values()):
        for source in [args.tune, args.blind, *(args.extra or [])]:
            if source:
                for _, _, record in bc.iter_jsonl(Path(source)):
                    bc.replay_history(bc.problem_view(record))
        versions = set()
        for name, path in catalogs.items():
            if not path or name not in files:
                raise bc.DataError("both input/catalog pairs required for freeze audit")
            doc = bc.load_json_file(Path(path))
            errors = jl.Validator.from_file(bc.SCHEMA_DIR / "benchmark_catalog.schema.json").validate(doc)
            if errors or doc["dataset"] != {"tune": "tune_200", "blind": "blind_500"}[name]:
                raise bc.DataError(f"{name}: invalid catalog or dataset name")
            bc.check_catalog_labels(doc)
            if (not isinstance(doc, dict) or not doc.get("dataset_version") or
                    len(doc.get("problems", [])) != len(files[name]) or
                    {e["problem_id"] for e in doc["problems"]} != set(files[name])):
                raise bc.DataError(f"{name}: catalog version or problem ids invalid")
            versions.add(doc["dataset_version"])
            report["sha256"][name + "_catalog"] = bc.sha256_file(path)
        if len(versions) != 1:
            raise bc.DataError("catalog dataset_version mismatch")
        report["dataset_version"] = versions.pop()
    if args.report:
        _write_report(Path(args.report), report)
    for members in report["intra_set_collisions"]:
        print(f"error: intra-set isomorphism collision: {members}", file=sys.stderr)
    for members in report["cross_set_collisions"]:
        print(f"error: cross-set isomorphism collision: {members}", file=sys.stderr)
    for members in report["layout_only_near_duplicates"]:
        print(f"note: same layout, different target (not a collision): {members}", file=sys.stderr)
    total = len(report["intra_set_collisions"]) + len(report["cross_set_collisions"])
    print(f"check_isomorphism_disjoint: {'FAILED with ' + str(total) + ' collision(s)' if total else 'disjoint'} "
          f"({report['distinct_isomorphism_classes']} classes over {sum(report['files'].values())} problems)")
    return 1 if total else 0


# ---- selftest -----------------------------------------------------------------------------------
def _sgf(black: list[tuple[int, int]], white: list[tuple[int, int]], to_play: str = "B") -> str:
    def pts(points: list[tuple[int, int]]) -> str:
        return "".join(f"[{bc.coord_to_sgf(r, c)}]" for r, c in points)
    return f"(;FF[4]GM[1]SZ[19]PL[{to_play}]AB{pts(black)}AW{pts(white)})"


def _record(pid: str, black: list[tuple[int, int]], white: list[tuple[int, int]], to_play: str = "B", **extra: Any) -> dict[str, Any]:
    rec: dict[str, Any] = {"problem_id": pid, "sgf": _sgf(black, white, to_play), "history_origin": "kSetupPosition"}
    rec.update(extra)
    return rec


def _write_jsonl(path: Path, records: list[dict[str, Any]]) -> None:
    path.write_bytes(b"".join(bc.dump_json_line(r) for r in records))


def _run_cli(args: list[str]) -> int:
    return subprocess.run([sys.executable, str(SCRIPT), *args], capture_output=True, text=True).returncode


def selftest() -> int:
    """Deliberate collisions must yield non-zero exit codes; a clean pair must yield 0."""
    failures: list[str] = []
    corner_black = [(0, 2), (1, 2), (2, 2), (0, 3), (2, 3), (1, 3)]
    corner_white = [(0, 0), (1, 0), (2, 0), (0, 1)]
    # Same shape moved by a translation is NOT an isomorphism (no translation in D4); a rotated copy is.
    rotated_black = [(18 - c, r) for r, c in corner_black]      # rot90
    rotated_white = [(18 - c, r) for r, c in corner_white]
    swapped = _record("swapped", corner_white, corner_black, "W")  # color swap incl. side to move
    distinct = _record("distinct", [(9, 9), (9, 10), (10, 9)], [(5, 5)])
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        cases = [
            ("rotated variant across sets is caught", 1, "cross_set_collisions",
             [_record("a", corner_black, corner_white), _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [_record("rot", rotated_black, rotated_white)]),
            ("color-swapped variant within one set is caught", 1, "intra_set_collisions",
             [_record("a", corner_black, corner_white), swapped, _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [distinct]),
            ("unrelated shapes are disjoint", 0, "",
             [_record("a", corner_black, corner_white), _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [distinct]),
            ("different points of the same chain collide", 1, "cross_set_collisions",
             [_record("a", corner_black, corner_white, target_coord=bc.coord_to_sgf(1, 2))],
             [_record("b", corner_black, corner_white, target_coord=bc.coord_to_sgf(0, 2))]),
        ]
        for index, (label, expected_code, report_field, tune_records, blind_records) in enumerate(cases):
            tune = tmp_path / f"tune_{index}.jsonl"
            blind = tmp_path / f"blind_{index}.jsonl"
            audit = tmp_path / f"audit_{index}.json"
            _write_jsonl(tune, tune_records)
            _write_jsonl(blind, blind_records)
            code = _run_cli(["--tune", str(tune), "--blind", str(blind), "--report", str(audit)])
            status = "ok" if code == expected_code else "FAIL"
            if code != expected_code:
                failures.append(f"{label}: exit {code}, expected {expected_code}")
            print(f"  [{status}] {label}: exit={code} expected={expected_code}")
            if report_field and audit.exists():
                report = json.loads(audit.read_text(encoding="utf-8"))
                if not report[report_field]:
                    failures.append(f"{label}: audit report has an empty {report_field}")
        # Unit-level checks of the canonical key.
        key_a = bc.isomorphism_key(set(corner_black), set(corner_white), "B", {(0, 0)})
        key_rot = bc.isomorphism_key(set(rotated_black), set(rotated_white), "B", {(18, 0)})  # rot270 maps (0,0) here
        key_swap = bc.isomorphism_key(set(corner_white), set(corner_black), "W", {(0, 0)})
        key_other = bc.isomorphism_key(set(corner_black), set(corner_white), "W", {(0, 0)})
        for label, ok in (("rotation invariance", key_a == key_rot),
                          ("color-swap invariance (stones + side to move)", key_a == key_swap),
                          ("side to move distinguishes keys", key_a != key_other),
                          ("layout key ignores target", bc.layout_key(set(corner_black), set(corner_white), "B")
                           == bc.layout_key(set(rotated_black), set(rotated_white), "B"))):
            status = "ok" if ok else "FAIL"
            if not ok:
                failures.append(label)
            print(f"  [{status}] {label}")
        # Intra-set mode.
        same = tmp_path / "same.jsonl"
        _write_jsonl(same, [_record("a", corner_black, corner_white), _record("b", rotated_black, rotated_white)])
        code = _run_cli(["--intra", str(same)])
        status = "ok" if code == 1 else "FAIL"
        if code != 1:
            failures.append(f"--intra deliberate collision: exit {code}")
        print(f"  [{status}] --intra deliberate collision: exit={code} expected=1")
    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print("check_isomorphism_disjoint --selftest: PASS")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="check_isomorphism_disjoint.py",
                                     description="D4 + color-swap isomorphism dedup within and across problem JSONL files.")
    parser.add_argument("--tune", help="tuning set JSONL")
    parser.add_argument("--blind", help="blind set JSONL")
    parser.add_argument("--extra", action="append", help="additional set JSONL (e.g. wp4_standalone_cases.jsonl)")
    parser.add_argument("--intra", action="append", help="files checked only within themselves")
    parser.add_argument("--blind-catalog")
    parser.add_argument("--tune-catalog")
    parser.add_argument("--report", help="write the audit JSON here")
    parser.add_argument("--selftest", action="store_true", help="run deliberate-collision checks and exit 0 on success")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    try:
        return run_check(args)
    except (bc.DataError, OSError, ValueError, KeyError, TypeError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
