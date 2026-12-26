"""CLI-level tests for validate_dataset.py and check_isomorphism_disjoint.py."""
import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import trace_factory as tf  # noqa: E402

VALIDATE = SCRIPTS / "validate_dataset.py"


def coord(index: int) -> str:
    return bc.coord_to_sgf(index // 19, index % 19)


def problem(pid: str, i: int = 0, **extra) -> dict:
    a, b = coord((i * 3) % 361), coord((i * 3 + 1) % 361)
    rec = {"problem_id": pid, "sgf": f"(;FF[4]GM[1]SZ[19]PL[B]AB[{a}][{b}])", "history_origin": "kSetupPosition", "target_coord": a}
    rec.update(extra)
    return rec


def catalog_entry(pid: str, group: str = "basic_life_kill", status: str = "kDead") -> dict:
    move = {"move": coord(360), "defender_status": status}
    if group == "sente_score":
        move.update(sente=True, score_order=1)
    return {"problem_id": pid, "group": group, "rank": "5d", "source": {"name": "unit"},
            "classification_reason": "unit test", "history_origin_review": "explicit setup",
            "accepted_first_moves": [move]}


def write_jsonl(path: pathlib.Path, records: list[dict], crlf: bool = False) -> None:
    blob = b"".join(bc.dump_json_line(r) for r in records)
    path.write_bytes(blob.replace(b"\n", b"\r\n") if crlf else blob)


def run(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run([sys.executable, str(VALIDATE), *args], capture_output=True, text=True, encoding="utf-8")


class ValidateDatasetCliTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def write(self, name: str, records: list[dict], crlf: bool = False) -> pathlib.Path:
        path = self.tmp / name
        write_jsonl(path, records, crlf)
        return path

    def test_valid_file_with_catalog_and_crlf(self):
        records = [problem(f"p{i}", i, budget={"total_query_budget": 32}) for i in range(5)]
        path = self.write("tune.jsonl", records, crlf=True)
        catalog = self.tmp / "tune_catalog.json"
        catalog.write_text(json.dumps({"schema_version": 1, "dataset": "tune", "dataset_version": "v1", "usage_scope": "unit",
                                       "problems": [catalog_entry(f"p{i}") for i in range(5)]}), encoding="utf-8")
        report = self.tmp / "report.json"
        result = run("--input", str(path), "--expected-count", "5", "--catalog", str(catalog),
                     "--check-intra-dedup", "--report", str(report))
        self.assertEqual(result.returncode, 0, result.stderr)
        data = json.loads(report.read_text(encoding="utf-8"))
        self.assertEqual(data["records"], 5)
        self.assertEqual(data["effective_budget"]["p0"], bc.DEFAULT_BUDGET)
        self.assertEqual(data["isomorphism_collisions"], [])

    def test_expected_count_mismatch(self):
        path = self.write("a.jsonl", [problem("p1", 1)])
        result = run("--input", str(path), "--expected-count", "200")
        self.assertEqual(result.returncode, 1)
        self.assertIn("expected 200 records, found 1", result.stderr)

    def test_invalid_json_line_reports_line_number(self):
        path = self.tmp / "bad.jsonl"
        path.write_bytes(bc.dump_json_line(problem("p1", 1)) + b"{not json}\n")
        result = run("--input", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("bad.jsonl:2: invalid JSON", result.stderr)

    def test_bom_and_blank_lines_are_rejected(self):
        bom = self.tmp / "bom.jsonl"
        bom.write_bytes(b"\xef\xbb\xbf" + bc.dump_json_line(problem("p1", 1)))
        self.assertEqual(run("--input", str(bom)).returncode, 1)
        blank = self.tmp / "blank.jsonl"
        blank.write_bytes(bc.dump_json_line(problem("p1", 1)) + b"\n" + bc.dump_json_line(problem("p2", 2)))
        result = run("--input", str(blank))
        self.assertEqual(result.returncode, 1)
        self.assertIn("blank.jsonl:2: blank line", result.stderr)

    def test_duplicate_problem_id(self):
        path = self.write("dup.jsonl", [problem("p1", 1), problem("p1", 2)])
        result = run("--input", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("duplicate problem_id", result.stderr)

    def test_intra_dedup_flags_rotated_variant_only_when_requested(self):
        black = [(0, 2), (1, 2), (2, 2), (0, 3), (2, 3), (1, 3)]
        white = [(0, 0), (1, 0), (2, 0), (0, 1)]
        rotated_black = [(18 - c, r) for r, c in black]
        rotated_white = [(18 - c, r) for r, c in white]
        recs = [problem("a", 1, sgf=f"(;FF[4]GM[1]SZ[19]PL[B]AB{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in black)}"
                                         f"AW{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in white)})", target_coord="ca"),
                problem("b", 2, sgf=f"(;FF[4]GM[1]SZ[19]PL[B]AB{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in rotated_black)}"
                                         f"AW{''.join('[' + bc.coord_to_sgf(r, c) + ']' for r, c in rotated_white)})", target_coord="aq")]
        path = self.write("iso.jsonl", recs)
        self.assertEqual(run("--input", str(path)).returncode, 0)
        result = run("--input", str(path), "--check-intra-dedup")
        self.assertEqual(result.returncode, 1)
        self.assertIn("intra-set isomorphism collision", result.stderr)

    def test_semantic_sgf_rules(self):
        bad_cases = {
            "non-19": problem("p", 1, sgf="(;FF[4]GM[1]SZ[9]PL[B]AB[aa][bb])"),
            "move-node": problem("p", 1, sgf="(;FF[4]GM[1]SZ[19]PL[B]AB[aa][bb](;B[cc]))"),
            "no-pl": problem("p", 1, sgf="(;FF[4]GM[1]SZ[19]AB[aa][bb])"),
            "gtp-coord": problem("p", 1, sgf="(;FF[4]GM[1]SZ[19]PL[B]AB[C18][K10])"),
        }
        for label, rec in bad_cases.items():
            with self.subTest(label):
                path = self.write(f"{label}.jsonl", [rec])
                result = run("--input", str(path))
                self.assertEqual(result.returncode, 1, label)
                self.assertEqual(result.stderr.count("error:"), 1, result.stderr)

    def test_target_rules(self):
        empty_target = self.write("t1.jsonl", [problem("p", 1, target_coord="ss")])
        result = run("--input", str(empty_target))
        self.assertEqual(result.returncode, 1)
        self.assertIn("target_coord must point to a stone", result.stderr)
        disjoint = self.write("t2.jsonl", [problem("p", 1, target_zone=["ss", "sr", "rs"])])
        result = run("--input", str(disjoint))
        self.assertEqual(result.returncode, 1)
        self.assertIn("disjoint", result.stderr)

    def test_history_rules(self):
        base = "(;FF[4]GM[1]SZ[19]PL[B]AB[dd])"
        same_color = problem("h1", 1, history_origin="kGameHistory", history_base_board=base,
                             pre_moves=[["B", "pp"], ["B", "qq"]])
        path = self.write("h.jsonl", [same_color])
        result = run("--input", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("colors must alternate", result.stderr)
        wrong_tail = problem("h2", 1, history_origin="kGameHistory", history_base_board=base,
                             pre_moves=[["B", "pp"]], sgf="(;FF[4]GM[1]SZ[19]PL[B]AB[dd][pp])")
        path = self.write("h.jsonl", [wrong_tail])
        result = run("--input", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("last pre_move must be played by the opponent", result.stderr)
        valid = problem("h3", 1, history_origin="kGameHistory", history_base_board=base,
                        pre_moves=[["B", "pp"], ["W", "qq"]],
                        sgf="(;FF[4]GM[1]SZ[19]PL[B]AB[dd][pp]AW[qq])", target_coord="dd")
        path = self.write("h.jsonl", [valid])
        self.assertEqual(run("--input", str(path)).returncode, 0)
        ko_only = problem("h4", 1, history_origin="kKoOnlyWithoutHistory", initial_ko_point="ss")
        path = self.write("h.jsonl", [ko_only])
        self.assertEqual(run("--input", str(path)).returncode, 0)
        ko_on_stone = problem("h5", 1, history_origin="kKoOnlyWithoutHistory", initial_ko_point=coord(3))
        path = self.write("h.jsonl", [ko_on_stone])
        self.assertEqual(run("--input", str(path)).returncode, 1)

    def test_annotation_hygiene_and_regression_mode(self):
        annotated = problem("p", 1, purpose="ko bank", expected={"framing_supported": True})
        path = self.write("a.jsonl", [annotated])
        result = run("--input", str(path))
        self.assertEqual(result.returncode, 1)
        self.assertIn("must not carry label fields", result.stderr)
        plain = self.write("b.jsonl", [problem("p", 1)])
        result = run("--input", str(plain), "--expected-framing-positive-count", "1")
        self.assertEqual(result.returncode, 1)
        self.assertIn("must carry purpose/expected", result.stderr)
        path = self.write("c.jsonl", [annotated, problem("q", 2, purpose="negative",
                                                          expected={"framing_supported": False, "framing_error": "kRoiTooLarge"})])
        self.assertEqual(run("--input", str(path), "--expected-framing-positive-count", "1").returncode, 0)
        self.assertEqual(run("--input", str(path), "--expected-framing-positive-count", "200").returncode, 1)

    def test_split_and_budget_tiers(self):
        sizes = {"basic_life_kill": 200, "ko_seki": 100, "sente_score": 80, "advanced": 120}
        records, entries, serial = [], [], 0
        for group, count in sizes.items():
            for i in range(count):
                serial += 1
                pid = f"{group}_{i:03d}"
                records.append(problem(pid, serial, budget={"total_query_budget": 64 if group == "advanced" else 32}))
                entries.append(catalog_entry(pid, group))
        # Keep layouts unique: move the pair of stones along the diagonal of the board.
        for index, rec in enumerate(records):
            r = index % 19
            c = (index * 7) % 19
            rec["sgf"] = f"(;FF[4]GM[1]SZ[19]PL[B]AB[{bc.coord_to_sgf(r, c)}][{bc.coord_to_sgf(r, (c + 1) % 19)}])"
            rec["target_coord"] = bc.coord_to_sgf(r, c)
        data = self.write("blind.jsonl", records)
        catalog = self.tmp / "blind_catalog.json"
        catalog.write_text(json.dumps({"schema_version": 1, "dataset": "blind", "dataset_version": "v1", "usage_scope": "blind",
                                       "problems": entries}), encoding="utf-8")
        common = ["--input", str(data), "--catalog", str(catalog), "--expected-count", "500", "--check-split", "200,100,80,120"]
        result = run(*common)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("split {'basic_life_kill': 200", result.stdout)
        records[0]["budget"]["total_query_budget"] = 64
        write_jsonl(data, records)
        result = run(*common)
        self.assertEqual(result.returncode, 1)
        self.assertIn("must use total_query_budget=32", result.stderr)
        records[0]["budget"]["total_query_budget"] = 32
        del records[5]["budget"]
        write_jsonl(data, records)
        result = run(*common)
        self.assertEqual(result.returncode, 1)
        self.assertIn("must state budget.total_query_budget explicitly", result.stderr)
        result = run("--input", str(data), "--catalog", str(catalog), "--expected-count", "500", "--check-split", "200,100,80,121")
        self.assertEqual(result.returncode, 1)
        self.assertIn("group advanced has 120 problems, expected 121", result.stderr)
        records[5]["budget"] = {"total_query_budget": 32}
        write_jsonl(data, records)
        self.assertEqual(run("--input", str(data), "--catalog", str(catalog), "--check-split", "200,100,80,120").returncode, 0)
        self.assertEqual(run("--input", str(data), "--check-split", "200,100,80,120").returncode, 2)

    def test_manifest_supplies_the_frozen_default_budget(self):
        manifest = tf.sample_manifest(with_solver_config=True)
        manifest["solver_config"]["default_budget"] = dict(bc.DEFAULT_BUDGET, total_query_budget=64, max_focus_queries=8)
        manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
        manifest_path = self.tmp / "engine_manifest.windows.json"
        manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
        records = [problem("omit", 1), problem("explicit32", 2, budget={"total_query_budget": 32}),
                   problem("one_field", 3, budget={"tier2_max_plies": 6})]
        path = self.write("m.jsonl", records)
        report = self.tmp / "report.json"
        result = run("--input", str(path), "--manifest", str(manifest_path), "--report", str(report))
        self.assertEqual(result.returncode, 0, result.stderr)
        budgets = json.loads(report.read_text(encoding="utf-8"))["effective_budget"]
        self.assertEqual(budgets["omit"], dict(bc.DEFAULT_BUDGET, total_query_budget=64, max_focus_queries=8))
        self.assertEqual(budgets["explicit32"]["total_query_budget"], 32)
        self.assertEqual(budgets["explicit32"]["max_focus_queries"], 8)
        self.assertEqual(budgets["one_field"], dict(bc.DEFAULT_BUDGET, total_query_budget=64, max_focus_queries=8, tier2_max_plies=6))

    def test_catalog_linkage_errors(self):
        path = self.write("c.jsonl", [problem("p1", 1)])
        catalog = self.tmp / "c_catalog.json"
        catalog.write_text(json.dumps({"schema_version": 1, "dataset": "c", "dataset_version": "v1", "usage_scope": "unit",
                                       "problems": [catalog_entry("p2")]}), encoding="utf-8")
        result = run("--input", str(path), "--catalog", str(catalog))
        self.assertEqual(result.returncode, 1)
        self.assertIn("catalog is missing entries", result.stderr)
        self.assertIn("entries not present in the input", result.stderr)


class IsomorphismCliTest(unittest.TestCase):
    def test_selftest_passes(self):
        result = subprocess.run([sys.executable, str(SCRIPTS / "check_isomorphism_disjoint.py"), "--selftest"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS", result.stdout)

    def test_report_records_hashes_and_counts(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            tune, blind, audit = tmp_path / "t.jsonl", tmp_path / "b.jsonl", tmp_path / "audit.json"
            write_jsonl(tune, [problem("t1", 1)])
            write_jsonl(blind, [problem("b1", 2), problem("b2", 3)])
            result = subprocess.run([sys.executable, str(SCRIPTS / "check_isomorphism_disjoint.py"),
                                     "--tune", str(tune), "--blind", str(blind), "--report", str(audit)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            report = json.loads(audit.read_text(encoding="utf-8"))
            self.assertEqual(report["files"], {"tune": 1, "blind": 2})
            self.assertEqual(report["sha256"]["tune"], bc.sha256_file(tune))
            self.assertEqual(report["cross_set_collisions"], [])


if __name__ == "__main__":
    unittest.main()
