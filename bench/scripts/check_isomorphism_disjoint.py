#!/usr/bin/env python3
"""Detect D4 + color-swap isomorphic duplicates within and across problem JSONL files.

An isomorphism is any of the 8 square symmetries combined with an optional color swap (stones and
side to move). Canonical keys use whole target chains (D10 / K6); history is deliberately ignored for
collision grouping, but every input's history and schema are still validated before keys are computed.
Same-layout problems with different targets and pure-translation variants are reported separately as
review clues, not collisions (translation can change edge/corner semantics). ``--intra`` files are checked
only within each file, never across two ``--intra`` files or against ``--tune/--blind/--extra``.

Usage
  check_isomorphism_disjoint.py --tune A.jsonl --blind B.jsonl [--extra C.jsonl ...] --report audit.json
  check_isomorphism_disjoint.py --intra FILE [--intra FILE ...]
  check_isomorphism_disjoint.py --selftest

Exit codes: 0 disjoint, 1 collision found, 2 usage or input error.
"""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

SCRIPT = Path(__file__).resolve()


def _load(path: Path) -> tuple[dict[str, tuple[str, str, str]], dict[str, bc.ProblemView]]:
    keys: dict[str, tuple[str, str, str]] = {}
    views: dict[str, bc.ProblemView] = {}
    validator = jl.Validator.from_file(bc.SCHEMA_DIR / "problem_jsonl.schema.json")
    for line_no, _raw, obj in bc.iter_jsonl(path):
        faults = validator.validate(obj)
        if faults:
            raise bc.DataError(f"{path.name}:{line_no}: {faults[0]}")
        if any(type(v) is not int for v in obj.get("budget", {}).values()):
            raise bc.DataError(f"{path.name}:{line_no}: budget fields require integer literals")
        view = bc.problem_view(obj)
        bc.replay_history(view)
        if view.problem_id in keys:
            raise bc.DataError(f"{path.name}: duplicate problem_id {view.problem_id!r}")
        iso_key, layout_only = bc.problem_keys(view)
        keys[view.problem_id] = (iso_key, layout_only, bc.translation_key(view))
        views[view.problem_id] = view
    return keys, views


def load_keys(path: Path) -> dict[str, tuple[str, str, str]]:
    """problem_id -> (isomorphism key, layout key, translation review key), validating input first."""
    return _load(path)[0]


def _near_groups(groups: dict[str, list[tuple[str, str]]], iso_sets: set[frozenset]) -> list[list[tuple[str, str]]]:
    return sorted(sorted(members) for members in groups.values()
                  if len(members) > 1 and frozenset(members) not in iso_sets)


def _merge_sorted_lists(*lists: list) -> list:
    merged: list = []
    seen: set[Any] = set()
    for items in lists:
        for item in items:
            marker = json.dumps(item, ensure_ascii=False)
            if marker not in seen:
                seen.add(marker)
                merged.append(item)
    return sorted(merged)


def find_collisions(files: dict[str, dict[str, tuple[str, str, str]]]) -> dict[str, Any]:
    """Collision report across the given files (intra-set and cross-set of this group)."""
    iso: dict[str, list[tuple[str, str]]] = {}
    layout: dict[str, list[tuple[str, str]]] = {}
    trans: dict[str, list[tuple[str, str]]] = {}
    for name, keys in files.items():
        for pid, key_tuple in keys.items():
            iso_key, layout_only = key_tuple[0], key_tuple[1]
            iso.setdefault(iso_key, []).append((name, pid))
            layout.setdefault(layout_only, []).append((name, pid))
            if len(key_tuple) > 2:
                trans.setdefault(key_tuple[2], []).append((name, pid))
    intra = sorted(sorted(members) for members in iso.values()
                   if len(members) > 1 and len({m[0] for m in members}) == 1)
    cross = sorted(sorted(members) for members in iso.values() if len({m[0] for m in members}) > 1)
    iso_member_sets = {frozenset(members) for members in iso.values()}
    return {
        "files": {name: len(keys) for name, keys in files.items()},
        "distinct_isomorphism_classes": len(iso),
        "intra_set_collisions": intra,
        "cross_set_collisions": cross,
        "layout_only_near_duplicates": _near_groups(layout, iso_member_sets),
        "translation_near_duplicates": _near_groups(trans, iso_member_sets),
    }


def _write_report(path: Path, report: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes((json.dumps(report, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))


def load_forbidden_layout_hashes(files: list[str] | None, inline: list[str] | None) -> set[str]:
    forbidden: set[str] = set()
    for text in inline or []:
        if not isinstance(text, str) or bc.SHA256_RE.fullmatch(text) is None:
            raise bc.DataError(f"--forbid-layout-sha256 expects 64-hex sha256, got {text!r}")
        forbidden.add(text)
    for path_str in files or []:
        raw = Path(path_str).read_text(encoding="utf-8")
        file_forbidden: set[str] = set()
        stripped = raw.lstrip()
        if stripped.startswith("["):
            try:
                items = json.loads(raw)
            except json.JSONDecodeError as exc:
                raise bc.DataError(f"{path_str}: invalid JSON array ({exc.msg})") from exc
            if not isinstance(items, list) or any(not isinstance(x, str) or bc.SHA256_RE.fullmatch(x) is None for x in items):
                raise bc.DataError(f"{path_str}: JSON array must contain only 64-hex sha256 strings")
            file_forbidden.update(items)
        else:
            for line_no, line in enumerate(raw.splitlines(), 1):
                token = line.split("#", 1)[0].strip()
                if not token:
                    continue
                if bc.SHA256_RE.fullmatch(token) is None:
                    raise bc.DataError(f"{path_str}:{line_no}: expected 64-hex layout_key sha256, got {token!r}")
                file_forbidden.add(token)
        forbidden.update(file_forbidden)
        if not file_forbidden:
            raise bc.DataError(f"{path_str}: explicit seen-layout exclusion list is empty")
    return forbidden


def run_check(args: argparse.Namespace) -> int:
    specs = ([("tune", args.tune), ("blind", args.blind)]
             + [(f"extra[{i}]", p) for i, p in enumerate(args.extra or []) if p]
             + [(f"intra[{i}]", p) for i, p in enumerate(args.intra or []) if p])
    main_names = {name for name, _ in specs if not name.startswith("intra[")}
    files: dict[str, dict[str, tuple[str, str, str]]] = {}
    views_by_file: dict[str, dict[str, bc.ProblemView]] = {}
    for name, value in specs:
        if value:
            files[name], views_by_file[name] = _load(Path(value))
    if not files:
        print("error: nothing to check (pass --tune/--blind/--extra or --intra)", file=sys.stderr)
        return 2

    main_files = {name: keys for name, keys in files.items() if name in main_names}
    main_report = find_collisions(main_files) if main_files else {
        "intra_set_collisions": [], "cross_set_collisions": [],
        "layout_only_near_duplicates": [], "translation_near_duplicates": [],
    }
    intra_only_reports = [find_collisions({name: files[name]}) for name in files if name not in main_names]
    iso_classes = {key_tuple[0] for keys in files.values() for key_tuple in keys.values()}
    report: dict[str, Any] = {
        "files": {name: len(keys) for name, keys in files.items()},
        "distinct_isomorphism_classes": len(iso_classes),
        "intra_set_collisions": _merge_sorted_lists(
            main_report["intra_set_collisions"],
            *(r["intra_set_collisions"] for r in intra_only_reports)),
        "cross_set_collisions": _merge_sorted_lists(main_report["cross_set_collisions"]),
        "layout_only_near_duplicates": _merge_sorted_lists(
            main_report["layout_only_near_duplicates"],
            *(r["layout_only_near_duplicates"] for r in intra_only_reports)),
        "translation_near_duplicates": _merge_sorted_lists(
            main_report["translation_near_duplicates"],
            *(r["translation_near_duplicates"] for r in intra_only_reports)),
    }

    report["sha256"] = {name: bc.sha256_file(value) for name, value in specs if value}
    catalogs = {"tune": args.tune_catalog, "blind": args.blind_catalog}
    if any(catalogs.values()):
        for name, path in catalogs.items():
            if not path or name not in files:
                raise bc.DataError("both input/catalog pairs required for freeze audit")
            doc = bc.load_json_file(Path(path))
            errors = jl.Validator.from_file(bc.SCHEMA_DIR / "benchmark_catalog.schema.json").validate(doc)
            if errors or doc["dataset"] != {"tune": "tune_200", "blind": "blind_500"}[name]:
                raise bc.DataError(f"{name}: invalid catalog or dataset name")
            if doc.get("input_file") and Path(doc["input_file"]).name != Path(dict(specs)[name]).name:
                raise bc.DataError(f"{name}: catalog input_file does not name its input file")
            bc.check_catalog_labels(doc, views_by_file[name])
            if (not doc.get("dataset_version") or
                    len(doc.get("problems", [])) != len(files[name]) or
                    {e["problem_id"] for e in doc["problems"]} != set(files[name])):
                raise bc.DataError(f"{name}: catalog version or problem ids invalid")
            report["sha256"][name + "_catalog"] = bc.sha256_file(path)
        versions = {bc.load_json_file(Path(path))["dataset_version"] for path in catalogs.values()}
        if len(versions) != 1:
            raise bc.DataError("catalog dataset_version mismatch")
        report["dataset_version"] = next(iter(versions))
    forbidden = load_forbidden_layout_hashes(args.seen_layout_hashes, args.forbid_layout_sha256)
    seen_hits: list[dict[str, str]] = []
    if forbidden:
        for name, keys in files.items():
            for pid, key_tuple in keys.items():
                digest = bc.sha256_bytes(key_tuple[1].encode("utf-8"))
                if digest in forbidden:
                    seen_hits.append({"file": name, "problem_id": pid, "layout_sha256": digest})
        seen_hits.sort(key=lambda h: (h["file"], h["problem_id"], h["layout_sha256"]))
    report["seen_layout_exclusion_count"] = len(forbidden)
    report["seen_layout_hits"] = seen_hits
    if args.report:
        report_path = Path(args.report)
        protected = ([value for _name, value in specs if value] + [p for p in catalogs.values() if p]
                     + list(args.seen_layout_hashes or []))
        bc.check_output_file_collisions([report_path], protected)
        _write_report(report_path, report)
    for members in report["intra_set_collisions"]:
        print(f"error: intra-set isomorphism collision: {members}", file=sys.stderr)
    for members in report["cross_set_collisions"]:
        print(f"error: cross-set isomorphism collision: {members}", file=sys.stderr)
    for members in report["layout_only_near_duplicates"]:
        print(f"note: same layout, different target (not a collision): {members}", file=sys.stderr)
    for members in report["translation_near_duplicates"]:
        print(f"note: translation near duplicate (review clue, not a collision): {members}", file=sys.stderr)
    for hit in report["seen_layout_hits"]:
        print(f"error: seen layout exclusion hit: {hit['file']}/{hit['problem_id']} ({hit['layout_sha256']})", file=sys.stderr)
    collisions = len(report["intra_set_collisions"]) + len(report["cross_set_collisions"])
    failed = collisions + len(seen_hits)
    status = (f"FAILED with {collisions} collision(s) and {len(seen_hits)} seen-layout hit(s)" if failed else "disjoint")
    print(f"check_isomorphism_disjoint: {status} "
          f"({report['distinct_isomorphism_classes']} classes over {sum(report['files'].values())} problems)")
    return 1 if failed else 0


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
    rotated_black = [(18 - c, r) for r, c in corner_black]
    rotated_white = [(18 - c, r) for r, c in corner_white]
    swapped = _record("swapped", corner_white, corner_black, "W")
    distinct = _record("distinct", [(9, 9), (9, 10), (10, 9)], [(5, 5)])

    def check(label: str, ok: bool) -> None:
        if not ok:
            failures.append(label)
        print(f"  [{'ok' if ok else 'FAIL'}] {label}")

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        cases = [
            ("rotated variant across sets is caught", 1,
             [_record("a", corner_black, corner_white), _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [_record("rot", rotated_black, rotated_white)]),
            ("color-swapped variant within one set is caught", 1,
             [_record("a", corner_black, corner_white), swapped, _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [distinct]),
            ("unrelated shapes are disjoint", 0,
             [_record("a", corner_black, corner_white), _record("b", [(0, 2), (1, 2), (2, 2)], [(9, 9), (9, 10)])],
             [distinct]),
            ("different points of the same chain collide", 1,
             [_record("a", corner_black, corner_white, target_coord=bc.coord_to_sgf(1, 2))],
             [_record("b", corner_black, corner_white, target_coord=bc.coord_to_sgf(0, 2))]),
        ]
        for index, (label, expected_code, tune_records, blind_records) in enumerate(cases):
            tune = tmp_path / f"tune_{index}.jsonl"
            blind = tmp_path / f"blind_{index}.jsonl"
            audit = tmp_path / f"audit_{index}.json"
            _write_jsonl(tune, tune_records)
            _write_jsonl(blind, blind_records)
            code = _run_cli(["--tune", str(tune), "--blind", str(blind), "--report", str(audit)])
            check(f"{label}: exit={code} expected={expected_code}", code == expected_code)
            if index in (0, 1, 3) and audit.exists():
                report = json.loads(audit.read_text(encoding="utf-8"))
                field = "cross_set_collisions" if index in (0, 3) else "intra_set_collisions"
                check(f"{label}: audit report has non-empty {field}", bool(report[field]))

        key_a = bc.isomorphism_key(set(corner_black), set(corner_white), "B", {(0, 0)})
        key_rot = bc.isomorphism_key(set(rotated_black), set(rotated_white), "B", {(18, 0)})
        key_swap = bc.isomorphism_key(set(corner_white), set(corner_black), "W", {(0, 0)})
        key_other = bc.isomorphism_key(set(corner_black), set(corner_white), "W", {(0, 0)})
        check("rotation invariance", key_a == key_rot)
        check("color-swap invariance (stones + side to move)", key_a == key_swap)
        check("side to move distinguishes keys", key_a != key_other)
        check("layout key ignores target",
              bc.layout_key(set(corner_black), set(corner_white), "B")
              == bc.layout_key(set(rotated_black), set(rotated_white), "B"))

        # Whole-chain target: different target_zone subsets on the same chain still collide.
        whole_zone = ["bb", "bc", "cb", "db"]
        t_zone_a = tmp_path / "zone_a.jsonl"
        t_zone_b = tmp_path / "zone_b.jsonl"
        base_b = [(1, 1), (1, 2), (2, 1), (2, 2)]
        _write_jsonl(t_zone_a, [_record("za", base_b, [(4, 4)], target_coord="bb", target_zone=whole_zone)])
        _write_jsonl(t_zone_b, [_record("zb", base_b, [(4, 4)], target_coord="bc", target_zone=["bb"])])
        code = _run_cli(["--tune", str(t_zone_a), "--blind", str(t_zone_b), "--report", str(tmp_path / "z.json")])
        check(f"whole-chain target ignores partial zone subsets: exit={code} expected=1", code == 1)

        # Pure translation away from edges: not a D4 collision, reported as a review clue.
        center_b = [(8, 8), (9, 8), (10, 8)]
        center_w = [(8, 9)]
        tr_a = tmp_path / "tr_a.jsonl"
        tr_b = tmp_path / "tr_b.jsonl"
        tr_rep = tmp_path / "tr.json"
        _write_jsonl(tr_a, [_record("ta", center_b, center_w)])
        _write_jsonl(tr_b, [_record("tb", [(r, c + 2) for r, c in center_b], [(8, 11)])])
        code = _run_cli(["--tune", str(tr_a), "--blind", str(tr_b), "--report", str(tr_rep)])
        tr_doc = json.loads(tr_rep.read_text(encoding="utf-8"))
        check(f"pure translation is a review clue not a collision: exit={code} expected=0", code == 0)
        check("pure translation reported in translation_near_duplicates", bool(tr_doc["translation_near_duplicates"]))

        # --intra checks each file only within itself, never across two --intra files.
        in1 = tmp_path / "in1.jsonl"
        in2 = tmp_path / "in2.jsonl"
        _write_jsonl(in1, [_record("x", corner_black, corner_white)])
        _write_jsonl(in2, [_record("y", rotated_black, rotated_white)])
        code = _run_cli(["--intra", str(in1), "--intra", str(in2)])
        check(f"two --intra files with cross duplicates are disjoint per-file: exit={code} expected=0", code == 0)
        _write_jsonl(in1, [_record("a", corner_black, corner_white), _record("b", rotated_black, rotated_white)])
        code = _run_cli(["--intra", str(in1)])
        check(f"--intra deliberate collision: exit={code} expected=1", code == 1)

        # Invalid input schema / illegal history -> exit 2, not a collision report.
        bad = tmp_path / "bad.jsonl"
        _write_jsonl(bad, [_record("bad", corner_black, corner_white, budget={"total_query_budget": 32.5})])
        code = _run_cli(["--intra", str(bad)])
        check(f"non-integer budget literal refused as input error: exit={code} expected=2", code == 2)
        bad_hist = tmp_path / "bad_hist.jsonl"
        _write_jsonl(bad_hist, [{
            "problem_id": "bh", "sgf": "(;SZ[19]PL[W]AB[aa])", "history_origin": "kGameHistory",
            "pre_moves": [["B", "cc"]],
        }])
        code = _run_cli(["--intra", str(bad_hist)])
        check(f"unreplayable pre_moves refused as input error: exit={code} expected=2", code == 2)

        # Seen layout hash exclusion blocks same layout with a different target (SEEN.md rule 2).
        sb_a = tmp_path / "seen_a.jsonl"
        sb_b = tmp_path / "seen_b.jsonl"
        sgf_common_b = [(8, 8), (9, 8), (10, 8)]
        sgf_common_w = [(12, 12), (14, 14)]
        s_rec_a = _record("sa", sgf_common_b, sgf_common_w, target_coord=bc.coord_to_sgf(8, 8))
        s_rec_b = _record("sb", sgf_common_b, sgf_common_w, target_coord=bc.coord_to_sgf(12, 12))
        _write_jsonl(sb_a, [s_rec_a])
        _write_jsonl(sb_b, [s_rec_b])
        no_seen_code = _run_cli(["--tune", str(sb_a), "--blind", str(sb_b)])
        view_a = bc.problem_view(s_rec_a)
        lk_sha = bc.sha256_bytes(bc.problem_keys(view_a)[1].encode("utf-8"))
        seen_file = tmp_path / "seen_layouts.txt"
        seen_file.write_bytes((f"# seen layout_key sha256\n{lk_sha}  # note\n").encode("utf-8"))
        seen_rep = tmp_path / "seen_audit.json"
        seen_code = _run_cli(["--tune", str(sb_a), "--blind", str(sb_b),
                              "--seen-layout-hashes", str(seen_file), "--report", str(seen_rep)])
        seen_doc = json.loads(seen_rep.read_text(encoding="utf-8"))
        check(f"same layout different target alone is disjoint: exit={no_seen_code} expected=0", no_seen_code == 0)
        check(f"seen layout hash blocks different target variant: exit={seen_code} expected=1",
              seen_code == 1 and bool(seen_doc["seen_layout_hits"]) and not seen_doc["cross_set_collisions"])
        bad_seen = tmp_path / "bad_seen.txt"
        bad_seen.write_bytes(b"not-a-hash\n")
        bad_seen_code = _run_cli(["--intra", str(sb_a), "--seen-layout-hashes", str(bad_seen)])
        check(f"malformed seen layout hash file is input error: exit={bad_seen_code} expected=2", bad_seen_code == 2)
        for name, content in (("empty.txt", ""), ("comments.txt", "# no hashes\n"), ("empty.json", "[]")):
            empty_seen = tmp_path / name
            empty_seen.write_bytes(content.encode("utf-8"))
            empty_code = _run_cli(["--intra", str(tr_a), "--seen-layout-hashes", str(empty_seen)])
            check(f"explicit empty seen list {name} is input error: exit={empty_code} expected=2", empty_code == 2)

        # Report path may not overwrite an input file.
        before = tr_a.read_bytes()
        code = _run_cli(["--intra", str(tr_a), "--report", str(tr_a)])
        check(f"--report overwriting input refused without writing: exit={code} expected=2",
              code == 2 and tr_a.read_bytes() == before)

        # A different path name may still be the same exclusion-list file through a hard link.
        linked_seen = tmp_path / "linked_seen_report.json"
        unrelated_seen = tmp_path / "unrelated_seen.txt"
        unrelated_seen.write_bytes(("0" * 64 + "\n").encode("utf-8"))
        try:
            os.link(unrelated_seen, linked_seen)
        except OSError as exc:
            print(f"  [skip] hard-link alias check unavailable: {exc}")
        else:
            seen_before = unrelated_seen.read_bytes()
            code = _run_cli(["--intra", str(tr_a), "--seen-layout-hashes", str(unrelated_seen),
                             "--report", str(linked_seen)])
            check(f"--report hard-linked to seen-layout hashes refused: exit={code} expected=2",
                  code == 2 and unrelated_seen.read_bytes() == seen_before and linked_seen.read_bytes() == seen_before)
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
    parser.add_argument("--seen-layout-hashes", action="append", default=[],
                        help="text/JSON file of forbidden layout_key sha256 values (SEEN exclusion; hits exit 1)")
    parser.add_argument("--forbid-layout-sha256", action="append", default=[],
                        help="inline forbidden 64-hex layout_key sha256 (repeatable)")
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
