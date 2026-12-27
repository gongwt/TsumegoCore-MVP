"""Unit tests for score_benchmark.py (percentiles, judgement, report naming, gate self-test)."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import score_benchmark as sb  # noqa: E402
import trace_factory as tf  # noqa: E402


def summary(pid: str, status: str, evidence: str, moves: list[str]) -> dict:
    return {"problem_id": pid, "best_status": status, "evidence_level": evidence, "best_moves": moves,
            "goal_proving_move": None, "status_goal_achieved": False, "tiebreak_optimization_completed": False,
            "all_candidates_evaluated": True, "root_optimality_confirmed": False,
            "history_assumption": "kFreshSetup", "stop_reason": "kSearchConverged"}


def entry(pid: str, accepted: dict[str, str], group: str = "ko_seki") -> dict:
    return {"problem_id": pid, "group": group, "rank": "3d", "source": {"name": "unit"},
            "classification_reason": "unit", "history_origin_review": "unit",
            "accepted_first_moves": [{"move": m, "defender_status": s} for m, s in accepted.items()]}


def trace(pid: str, candidates: list[dict], polarity: str = "kKill") -> dict:
    return tf.make_trajectory_record(
        {"problem_id": pid, "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[pp]AW[qq])", "history_origin": "kSetupPosition"},
        resolved_polarity=polarity, stop_reason="kSearchConverged", history_assumption="kFreshSetup",
        best=[c for c in candidates if c["evidence_level"] != "kUnresolved"],
        unresolved=[c for c in candidates if c["evidence_level"] == "kUnresolved"], unchecked=[],
        queries=[tf.query(f"{pid}_s", "root_probe", "strict"), tf.query(f"{pid}_l", "root_probe", "lenient")],
        target_zone=["pp"], target_chains=["pp"])


class NearestRankTest(unittest.TestCase):
    def test_nearest_rank_percentiles(self):
        values = [float(i) for i in range(1, 101)]
        self.assertEqual(sb.nearest_rank(values, 50), 50.0)
        self.assertEqual(sb.nearest_rank(values, 95), 95.0)
        self.assertEqual(sb.nearest_rank(values, 100), 100.0)
        self.assertIsNone(sb.nearest_rank([], 95))
        # 380 samples: P95 is rank ceil(0.95 * 380) = 361, so 19 slow samples (exactly 5%) are not enough, 20 are.
        self.assertEqual(sb.nearest_rank([100.0] * 361 + [2300.0] * 19, 95), 100.0)
        self.assertEqual(sb.nearest_rank([100.0] * 360 + [2300.0] * 20, 95), 2300.0)


class JudgeTest(unittest.TestCase):
    def test_outcomes(self):
        accepted = {"pp": "kDead"}
        self.assertEqual(sb.judge(summary("a", "kDead", "kEngineEstimated", ["pp"]), entry("a", accepted),
                                  trace("a", [tf.candidate("pp", "kDead", "kEngineEstimated", is_sente_solver=True,
                                                           roi_strict=1, roi_lenient=1, roi_lead=1)]))["outcome"], "pass")
        self.assertEqual(sb.judge(summary("a", "kDead", "kEngineEstimated", ["qq"]), entry("a", accepted),
                                  trace("a", [tf.candidate("qq", "kDead", "kEngineEstimated", is_sente_solver=True,
                                                           roi_strict=1, roi_lenient=1, roi_lead=1)]))["outcome"], "wrong_move")
        self.assertEqual(sb.judge(summary("a", "kSeki", "kEngineEstimated", ["pp"]), entry("a", accepted),
                                  trace("a", [tf.candidate("pp", "kSeki", "kEngineEstimated", is_sente_solver=True,
                                                           roi_strict=1, roi_lenient=1, roi_lead=1)]))["outcome"], "wrong_status")
        self.assertEqual(sb.judge(summary("a", "kUnknown", "kUnresolved", []), entry("a", accepted),
                                  trace("a", [tf.candidate("pp", "kUnknown", "kUnresolved")]))["outcome"], "unresolved")

    def test_pass_and_terminal_are_distinct(self):
        gold = entry("a", {})
        gold["root_status"] = "kDead"
        root = summary("a", "kDead", "kRuleProven", [])
        root["stop_reason"] = "kRuleTerminated"
        self.assertTrue(sb.judge(root, gold, trace("a", []))["passed"])
        move = summary("a", "kDead", "kEngineEstimated", ["pass"])
        self.assertFalse(sb.judge(move, gold, trace("a", []))["passed"])
        self.assertTrue(sb.judge(move, entry("a", {"pass": "kDead"}), trace("a", []))["passed"])

    def test_history_replay_and_psk(self):
        record = {"problem_id": "x", "sgf": "(;SZ[19]PL[W]AB[bb])",
                  "history_origin": "kGameHistory", "pre_moves": [["B", "aa"]]}
        with self.assertRaises(bc.DataError):
            bc.replay_history(bc.problem_view(record))
        record["sgf"] = "(;SZ[19]PL[W]AB[aa])"
        view = bc.problem_view(record)
        seen = bc.replay_history(view)
        self.assertEqual(len(seen), 2)
        with self.assertRaises(bc.DataError):
            bc.replay_move(view.base_position, seen, "B", "aa")

    def test_solution_variation_order_and_legality(self):
        view = bc.problem_view({"problem_id": "x", "sgf": "(;SZ[19]PL[B]AW[cc])",
                                "history_origin": "kSetupPosition"})
        lines = bc.solution_lines(view, "(;SZ[19]PL[B]AW[cc](;B[aa];W[])(;B[bb]))")
        self.assertEqual(lines, [[["B", "aa"], ["W", "pass"]], [["B", "bb"]]])
        with self.assertRaises(bc.DataError):
            bc.solution_lines(view, "(;SZ[19]PL[B]AW[cc](;B[aa])(;B[cc]))")

    def test_rule_proven_defects(self):
        accepted = {"pp": "kDead"}
        # A proven status on an accepted move that contradicts the gold label is a defect.
        result = sb.judge(summary("a", "kSeki", "kRuleProven", ["pp"]), entry("a", accepted),
                          trace("a", [tf.candidate("pp", "kSeki", "kRuleProven", is_sente_solver=True,
                                                   roi_strict=1, roi_lenient=1, roi_lead=1)]))
        self.assertEqual(len(result["rule_proven_defects"]), 1)
        # A proven non-accepted move claiming a better status than any accepted move is a defect (kKill: Dead is top).
        result = sb.judge(summary("a", "kDead", "kRuleProven", ["qq"]), entry("a", {"pp": "kSeki"}),
                          trace("a", [tf.candidate("qq", "kDead", "kRuleProven", is_sente_solver=True,
                                                   roi_strict=1, roi_lenient=1, roi_lead=1)]))
        self.assertEqual(len(result["rule_proven_defects"]), 1)
        # The same proven claim on a worse status is only a suspect.
        result = sb.judge(summary("a", "kDefenderUnfavorableKo", "kRuleProven", ["qq"]), entry("a", {"pp": "kDead"}),
                          trace("a", [tf.candidate("qq", "kDefenderUnfavorableKo", "kRuleProven", is_sente_solver=True,
                                                   roi_strict=1, roi_lenient=1, roi_lead=1)]))
        self.assertEqual(result["rule_proven_defects"], [])
        self.assertEqual(len(result["rule_proven_suspects"]), 1)
        # Root-terminal proof must be one of the gold statuses.
        result = sb.judge(summary("a", "kSeki", "kRuleProven", []), entry("a", accepted),
                          trace("a", [], polarity=None))
        self.assertTrue(any("root-terminal" in d for d in result["rule_proven_defects"]))

    def test_status_rank_matches_f5(self):
        self.assertEqual(bc.status_rank("kUnconditionalAlive", "kLive"), 5)
        self.assertEqual([bc.status_rank(s, "kKill") for s in bc.DEFINED_LIFE_STATUSES],
                         [1, 2, 3, 4, 5])
        self.assertEqual(bc.status_rank("kDefenderFavorableKo", "kKill", "kSekiOverKo"), 3)
        self.assertEqual(bc.status_rank("kSeki", "kKill", "kSekiOverKo"), 2)


class EndToEndTest(unittest.TestCase):
    def run_case(self, tmp: pathlib.Path, name: str, flags: list[str], **kwargs) -> tuple[int, dict]:
        case_dir = tmp / name
        case_dir.mkdir()
        paths = sb._synthetic(case_dir, **kwargs)
        manifest_path = case_dir / "manifest.json"
        manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
        code, report = sb.run_main_quiet([
            "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
            "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
            "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
            "--catalog", str(paths["catalog"]), "--report-dir", str(case_dir / "reports"), *flags])
        return code, report

    def test_reports_are_named_by_dataset_os_backend_and_manifest8(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            code, report = self.run_case(tmp_path, "clean", ["--enforce-l2-gates", "--enforce-l3-gates"])
            self.assertEqual(code, 0)
            stem = f"blind_500_windows_cuda-cudnn_{tf.sample_manifest(True)['manifest_sha256'][:8]}"
            reports = tmp_path / "clean" / "reports"
            self.assertTrue((reports / f"{stem}.json").is_file())
            self.assertTrue((reports / f"{stem}.md").is_file())
            self.assertEqual(report["coverage"]["defined_outputs"], 500)
            self.assertEqual(report["overall"]["passed"], 500)
            self.assertEqual(report["l3"]["regular_samples"], 380)
            self.assertEqual(report["evidence_single_candidate"], {"kEngineEstimated": 500})
            text = (reports / f"{stem}.md").read_text(encoding="utf-8")
            self.assertIn("通过", text)
            code, report = self.run_case(tmp_path, "slow", ["--enforce-l2-gates", "--enforce-l3-gates"], slow_core=30)
            self.assertEqual(code, 1)
            self.assertTrue(report["l2"]["total"]["ok"])
            self.assertFalse(report["l3"]["regular_p95_ms_ok"])
            self.assertIn("L3 regular P95", report["gates"]["failures"][0])
            text = (tmp_path / "slow" / "reports" / f"{stem}.md").read_text(encoding="utf-8")
            self.assertIn("未通过项", text)

    def test_nonterminal_answer_to_root_gold_is_reported(self):
        with tempfile.TemporaryDirectory() as tmp:
            paths = sb._synthetic(pathlib.Path(tmp))
            gold = json.loads(paths["catalog"].read_text(encoding="utf-8"))
            first = gold["problems"][0]
            first.update(accepted_first_moves=[], root_status="kDead")
            def first_row(name):
                with paths[name].open(encoding="utf-8") as stream:
                    return json.loads(stream.readline())
            gold["problems"] = [first]
            report = sb.score([first_row("summary")], [first_row("traces")], None, gold,
                              tf.sample_manifest(True), "windows")
            failure = report["failures"][first["problem_id"]]
            self.assertIsNone(failure["accepted"])
            self.assertEqual(failure["root_status"], "kDead")
            self.assertEqual(report["overall"]["passed"], 0)

    def test_gate_rejects_mixed_runs(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = pathlib.Path(tmp)
            paths = sb._synthetic(base)
            manifest = base / "manifest.json"
            manifest.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            args = ["--os", "windows", "--manifest", str(manifest), "--enforce-l2-gates",
                    "--sha256sums", str(paths["sums"])]
            for name in ("summary", "traces", "metrics", "catalog", "input"):
                args.extend(["--" + name, str(paths[name])])
            metrics = json.loads(paths["metrics"].read_text(encoding="utf-8"))
            for change in ({"submit_mode": "pipelined"}, {"jobs": 2},
                           {"problems": metrics["problems"][:-1]}):
                paths["metrics"].write_text(json.dumps({**metrics, **change}), encoding="utf-8")
                self.assertEqual(sb.run_main_quiet(args)[0], 2)
            paths["metrics"].write_text(json.dumps(metrics), encoding="utf-8")
            with paths["traces"].open("ab") as out:
                out.write(paths["traces"].read_bytes().splitlines()[0] + b"\n")
            self.assertEqual(sb.run_main_quiet(args)[0], 2)

    def test_traces_and_summary_must_agree(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            case_dir = tmp_path / "case"
            case_dir.mkdir()
            paths = sb._synthetic(case_dir)
            lines = paths["summary"].read_bytes().splitlines(keepends=True)
            first = json.loads(lines[0])
            first["best_status"] = "kSeki"
            lines[0] = bc.dump_json_line(first)
            paths["summary"].write_bytes(b"".join(lines))
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            with self.assertRaises(sb.InputError):
                sb.run(sb.build_parser().parse_args([
                    "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                    "--traces", str(paths["traces"]), "--catalog", str(paths["catalog"])]))

    def test_catalog_bytes_cannot_change_between_parse_and_identity_checks(self):
        with tempfile.TemporaryDirectory() as tmp:
            case_dir = pathlib.Path(tmp)
            paths = sb._synthetic(case_dir, break_basic=5)
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            original = json.loads(paths["catalog"].read_text(encoding="utf-8"))
            alternate = json.loads(json.dumps(original))
            for problem in alternate["problems"][:5]:
                problem["accepted_first_moves"] = [{"move": "dd", "defender_status": "kDead",
                                                    "sente": True, "score_order": 1}]
            original_text = pathlib.Path.read_text
            original_bytes = pathlib.Path.read_bytes
            transient = {"text": False, "bytes": False}

            def read_text(path, *args, **kwargs):
                if path == paths["catalog"] and not transient["text"]:
                    transient["text"] = True
                    return json.dumps(alternate)
                return original_text(path, *args, **kwargs)

            def read_bytes(path):
                if path == paths["catalog"] and not transient["bytes"]:
                    transient["bytes"] = True
                    return json.dumps(alternate).encode("utf-8")
                return original_bytes(path)

            argv = ["--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                    "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
                    "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
                    "--catalog", str(paths["catalog"]), "--enforce-l2-gates"]
            with mock.patch.object(pathlib.Path, "read_text", new=read_text), \
                    mock.patch.object(pathlib.Path, "read_bytes", new=read_bytes):
                code, _report = sb.run_main_quiet(argv)
            self.assertEqual(code, 2, "JSON and catalog identity must come from one byte snapshot")

    def test_report_hardlink_to_catalog_is_refused_before_any_output_changes(self):
        with tempfile.TemporaryDirectory() as tmp:
            case_dir = pathlib.Path(tmp)
            paths = sb._synthetic(case_dir)
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            reports = case_dir / "reports"
            reports.mkdir()
            linked_json = reports / "linked.json"
            try:
                os.link(paths["catalog"], linked_json)
            except OSError as exc:
                self.skipTest(f"hard links unavailable: {exc}")
            linked_md = reports / "linked.md"
            linked_md.write_bytes(b"keep this other output\n")
            before = {p: p.read_bytes() for p in (paths["catalog"], linked_json, linked_md)}
            code, _report = sb.run_main_quiet([
                "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
                "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
                "--catalog", str(paths["catalog"]), "--report-dir", str(reports),
                "--report-name", "linked", "--enforce-l2-gates"])
            self.assertEqual(code, 2)
            for path, content in before.items():
                self.assertEqual(path.read_bytes(), content, str(path))

    def test_batch_and_sample_time_intervals(self):
        with tempfile.TemporaryDirectory() as tmp:
            case_dir = pathlib.Path(tmp)
            paths = sb._synthetic(case_dir)
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            original = json.loads(paths["metrics"].read_text(encoding="utf-8"))
            instant = "2026-01-01T00:00:00.000Z"

            def score(metrics):
                paths["metrics"].write_text(json.dumps(metrics), encoding="utf-8")
                return sb.run_main_quiet([
                    "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                    "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
                    "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
                    "--catalog", str(paths["catalog"]), "--enforce-l2-gates"])[0]

            metrics = json.loads(json.dumps(original))
            metrics["finished_utc"] = metrics["started_utc"]
            self.assertEqual(score(metrics), 2)
            metrics = json.loads(json.dumps(original))
            metrics["finished_utc"] = "2026-01-01T00:00:00.050Z"
            self.assertEqual(score(metrics), 2)
            metrics = json.loads(json.dumps(original))
            metrics["started_utc"] = "2026-01-01T00:00:01.000Z"
            self.assertEqual(score(metrics), 2)

            metrics = json.loads(json.dumps(original))
            metrics["started_utc"] = instant
            metrics["finished_utc"] = instant
            for sample in metrics["problems"]:
                sample.update(wall_ms=0, submit_utc=instant, complete_utc=instant)
            self.assertEqual(score(metrics), 0)

    def test_selftest_gates_via_cli(self):
        result = subprocess.run([sys.executable, str(SCRIPTS / "score_benchmark.py"), "--selftest-gates"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("L2 passes but L3 regular P95 exceeds 2200 ms -> non-zero: exit=1 expected=1", result.stdout)


if __name__ == "__main__":
    unittest.main()
