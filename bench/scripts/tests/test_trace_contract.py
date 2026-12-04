"""TrajectoryRecord schema and read-back fixtures (T0.3 acceptance file).

The sample record combines the three features named in task.md T0.3: a history sub-query (kGameHistory
pre_moves prefix on every query path), an out-of-zone unchecked move with its final reason, and
dual-probe ROI scores (strict / lenient / lead) on the ranked candidate.
"""
import copy
import json
import pathlib
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402
import manifest_tool  # noqa: E402
import trace_factory as tf  # noqa: E402

TRAJECTORY = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")
MANIFEST = tf.sample_manifest()
MANIFEST_SHA = MANIFEST["manifest_sha256"]

PRE_MOVES = [["B", "db"], ["W", "cc"]]
PROBLEM = {
    "problem_id": "history-sample-001",
    "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[bb][cb][bc][db]AW[cc])",
    "history_origin": "kGameHistory",
    "history_base_board": "(;FF[4]GM[1]SZ[19]PL[B]AB[bb][cb][bc])",
    "pre_moves": PRE_MOVES,
    "target_coord": "bb",
    "target_zone": ["bb", "cb", "bc", "db", "ab", "ca", "dc", "bd"],
    "polarity": "kLive",
    "survival_semantics": "kKeepOriginalChain",
    "budget": {"total_query_budget": 32},
}


def sample_record() -> dict:
    best = [tf.candidate("ba", "kUnconditionalAlive", "kEngineEstimated", satisfies_target=True,
                         source="strict+lenient", visits_strict=800, visits_lenient=800,
                         is_sente_solver=False, roi_strict=3.0, roi_lenient=5.0, roi_lead=4.0, pv=["ba", "ab"])]
    unresolved = [tf.candidate("ab", "kUnknown", "kUnresolved", source="low_visits_gate", visits_strict=40,
                               visits_lenient=1, missing_metric_reason="lenient_below_min_visits")]
    unchecked = [{"move": "ss", "reason": "outside_roi", "detail": "far from ROI"},
                 {"move": "pass", "reason": "legal_short_circuit", "detail": None}]
    sub_path = PRE_MOVES + [["B", "ba"], ["W", "ab"]]
    queries = [
        tf.query("q_strict", "root_probe", "strict", history_path=PRE_MOVES, calibrated_komi=1.5),
        tf.query("q_lenient", "root_probe", "lenient", history_path=PRE_MOVES, calibrated_komi=-1.5),
        tf.query("q_t2_ba", "tier2", "strict", history_path=sub_path,
                 reference_state=tf.reference_state("throwin-lg", "qs", sente_dame_point="or")),
        tf.query("q_refill_ab", "focus_refill", "lenient", history_path=PRE_MOVES + [["B", "ab"]], visits=12, max_visits=800),
    ]
    return tf.make_trajectory_record(
        PROBLEM, resolved_polarity="kLive", stop_reason="kSearchConverged", history_assumption="kVerifiedHistory",
        best=best, unresolved=unresolved, unchecked=unchecked, queries=queries,
        target_zone=list(PROBLEM["target_zone"]), target_chains=["bb", "bc", "cb", "db"],
        tier2_branches=[{"root_candidate": "ba", "reached_plies": 1, "branch_stop_reason": "kSettled",
                         "line": [["B", "ba"], ["W", "ab"]]}],
        manifest_sha256=MANIFEST_SHA)


def round_trip(record: dict) -> dict:
    return json.loads(bc.dump_json_line(record).decode("utf-8"))


def violations(record: dict, problem=PROBLEM) -> list[str]:
    errors = [str(e) for e in TRAJECTORY.validate(record)]
    return errors + bc.verify_trajectory_record(record, problem=problem, manifest=MANIFEST)


class SampleRecordTest(unittest.TestCase):
    def test_sample_record_is_schema_valid_and_consistent_after_round_trip(self):
        record = round_trip(sample_record())
        self.assertEqual(violations(record), [])

    def test_effective_budget_and_budget_stats_are_bound_to_the_problem(self):
        record = sample_record()
        self.assertEqual(record["effective_budget"]["total_query_budget"], 32)
        self.assertEqual(record["effective_budget"]["max_tier2_queries"], 20)  # inherited from the frozen default
        self.assertEqual(record["budget_stats"], {"root_probe_queries": 2, "focus_and_refill_queries": 1,
                                                  "tier2_queries": 1, "fallback_queries": 0, "total_wall_ms": 12})
        self.assertTrue(record["entered_move_selection"])

    def test_identity_hashes_and_targets(self):
        record = sample_record()
        self.assertEqual(record["input_sha256"], bc.input_sha256(PROBLEM))
        self.assertEqual(record["manifest_sha256"], bc.manifest_self_hash(MANIFEST))
        self.assertEqual(record["target_zone"], bc.sorted_coords(PROBLEM["target_zone"]))
        self.assertEqual(record["target_chains"], bc.sorted_coords(["bb", "bc", "cb", "db"]))
        self.assertEqual(record["target_coord"], "bb")
        self.assertIsNone(record["target_zone_reason"])

    def test_unchecked_reasons_and_query_reference_states(self):
        record = sample_record()
        self.assertEqual([u["reason"] for u in record["unchecked_candidates"]], ["outside_roi", "legal_short_circuit"])
        by_id = {q["query_id"]: q for q in record["query_diagnostics"]}
        self.assertEqual(by_id["q_t2_ba"]["reference_state"]["instances"][0]["template_id"], "throwin-lg")
        self.assertEqual(by_id["q_t2_ba"]["reference_state"]["sente_dame_point"], "or")
        self.assertEqual(by_id["q_t2_ba"]["history_path"], PRE_MOVES + [["B", "ba"], ["W", "ab"]])
        self.assertEqual(by_id["q_strict"]["calibrated_komi"], 1.5)
        self.assertEqual(by_id["q_lenient"]["calibrated_komi"], -1.5)
        self.assertEqual(record["legal_root_candidate_count"], 4)
        self.assertFalse(record["all_candidates_evaluated"])

    def test_dual_probe_scores_are_kept_before_averaging(self):
        top = sample_record()["best_moves"][0]
        self.assertEqual((top["roi_score_strict_solver"], top["roi_score_lenient_solver"], top["roi_score_lead_solver"]),
                         (3.0, 5.0, 4.0))
        self.assertIsNone(top["missing_metric_reason"])


class TamperDetectionTest(unittest.TestCase):
    """Deleting a required reason, swapping history or forging usage must produce an assertion error."""

    def assert_violated(self, record, *fragments: str) -> str:
        errors = violations(record)
        self.assertTrue(errors, "expected a violation")
        joined = "\n".join(errors)
        for fragment in fragments:
            self.assertIn(fragment, joined)
        return joined

    def test_deleting_the_missing_metric_reason_is_rejected(self):
        record = sample_record()
        record["unresolved_moves"][0]["missing_metric_reason"] = None
        self.assert_violated(record, "missing_metric_reason")

    def test_replacing_a_null_metric_with_zero_is_rejected(self):
        record = sample_record()
        cand = record["unresolved_moves"][0]
        cand["roi_score_lead_solver"] = 0.0  # zero-filling hides the missing lenient score
        cand["roi_score_strict_solver"] = 0.0
        cand["roi_score_lenient_solver"] = 0.0
        cand["is_sente_solver"] = False
        self.assert_violated(record, "all metrics present but missing_metric_reason is set")

    def test_removing_the_unchecked_reason_fails_the_schema(self):
        record = sample_record()
        del record["unchecked_candidates"][0]["reason"]
        self.assert_violated(record, "$.unchecked_candidates[0].reason: required property is missing")

    def test_removing_the_seki_reason_fails_the_schema(self):
        record = sample_record()
        record["seki_check_reason"] = None
        self.assert_violated(record, "seki_check_reason")

    def test_swapped_history_prefix_is_detected(self):
        record = sample_record()
        record["query_diagnostics"][2]["history_path"][0] = ["B", "cc"]  # swapped pre-move
        self.assert_violated(record, "q_t2_ba", "does not start with the problem's pre_moves")

    def test_dropped_history_prefix_is_detected(self):
        record = sample_record()
        record["query_diagnostics"][0]["history_path"] = []
        self.assert_violated(record, "q_strict", "does not start with the problem's pre_moves")

    def test_history_assumption_downgrade_is_detected(self):
        record = sample_record()
        record["history_assumption"] = "kFreshSetup"
        self.assert_violated(record, "history_assumption=kFreshSetup")

    def test_forged_stage_usage_is_detected(self):
        record = sample_record()
        record["budget_stats"]["tier2_queries"] = 2
        self.assert_violated(record, "tier2=2 but query_diagnostics has 1 records")

    def test_untracked_query_is_detected(self):
        record = sample_record()
        record["query_diagnostics"].append(tf.query("q_ghost", "fallback", "equal", history_path=PRE_MOVES))
        self.assert_violated(record, "fallback=0 but query_diagnostics has 1 records")

    def test_usage_above_total_budget_is_detected(self):
        record = sample_record()
        record["effective_budget"]["total_query_budget"] = 3
        self.assert_violated(record, "exceeding total_query_budget 3")

    def test_ledger_count_mismatch_is_detected(self):
        record = sample_record()
        record["legal_root_candidate_count"] = 5
        self.assert_violated(record, "legal_root_candidate_count=5 but ledger has 4 moves")

    def test_overlapping_ledger_is_detected(self):
        record = sample_record()
        record["unchecked_candidates"].append({"move": "ba", "reason": "not_dispatched", "detail": None})
        record["legal_root_candidate_count"] = 5
        self.assert_violated(record, "pairwise disjoint")

    def test_mirror_violation_is_detected(self):
        record = sample_record()
        record["best_status"] = "kDead"
        self.assert_violated(record, "best_status=kDead does not mirror")

    def test_goal_without_proven_candidate_is_detected(self):
        record = sample_record()
        record["status_goal_achieved"] = True
        record["goal_proving_move"] = "ba"  # best_moves[0] is only kEngineEstimated
        self.assert_violated(record, "kRuleProven")

    def test_input_hash_tamper_is_detected(self):
        record = sample_record()
        record["input_sha256"] = "0" * 64
        self.assert_violated(record, "input_sha256")

    def test_manifest_hash_tamper_is_detected(self):
        record = sample_record()
        record["manifest_sha256"] = "0" * 64
        self.assert_violated(record, "manifest_sha256")

    def test_pre_move_swap_changes_the_input_hash(self):
        swapped = copy.deepcopy(PROBLEM)
        swapped["pre_moves"] = [PRE_MOVES[1], PRE_MOVES[0]]
        with self.assertRaises(bc.DataError):
            bc.input_sha256(swapped)  # colors no longer start with the base side to move


class BudgetMergeTest(unittest.TestCase):
    DEFAULT_64 = dict(bc.DEFAULT_BUDGET, total_query_budget=64, max_focus_queries=8)

    def test_omitted_budget_inherits_the_frozen_default(self):
        self.assertEqual(bc.effective_budget({}, self.DEFAULT_64)["total_query_budget"], 64)

    def test_explicit_32_overrides_default_64(self):
        self.assertEqual(bc.effective_budget({"budget": {"total_query_budget": 32}}, self.DEFAULT_64)["total_query_budget"], 32)

    def test_changing_one_field_keeps_the_other_defaults(self):
        merged = bc.effective_budget({"budget": {"tier2_max_plies": 6}}, self.DEFAULT_64)
        self.assertEqual(merged, dict(self.DEFAULT_64, tier2_max_plies=6))

    def test_m0_defaults_apply_without_a_manifest(self):
        self.assertEqual(bc.effective_budget({}), bc.DEFAULT_BUDGET)

    def test_canonical_input_text_is_stable_and_order_insensitive(self):
        self.assertEqual(bc.canonical_input_text(PROBLEM), bc.canonical_input_text(dict(reversed(list(PROBLEM.items())))))
        self.assertTrue(bc.canonical_input_text(PROBLEM).endswith("budget.timeout_ms=5000\n"))
        # Cross-language vector for the C++ importers (T5.1 / T6.1): same text -> same input_sha256.
        self.assertEqual(bc.input_sha256(PROBLEM), bc.sha256_bytes(bc.canonical_input_text(PROBLEM).encode("utf-8")))
        self.assertEqual(len(bc.input_sha256(PROBLEM)), 64)


class ManifestMappingTest(unittest.TestCase):
    def test_frozen_config_mapping_defaults(self):
        config = bc.effective_config_from_manifest(MANIFEST)
        self.assertEqual(config["max_roi_area"], 64)
        self.assertEqual(config["komi_alpha"], 0.55)
        self.assertEqual(config["ko_swing_alpha"], 2.0)
        self.assertTrue(config["sente_dame_enabled"])
        self.assertEqual(config["max_visits"], 800)
        self.assertEqual(config["default_budget"], bc.DEFAULT_BUDGET)
        for key in ("max_roi_area", "komi_alpha", "ko_swing_alpha", "sente_dame_enabled"):
            self.assertIn(key, bc.CONFIG_MAPPING)

    def test_solver_config_overrides_follow_the_mapping(self):
        manifest = tf.sample_manifest(with_solver_config=True)
        manifest["solver_config"].update({"max_roi_area": 48, "komi_alpha": 0.5, "ko_swing_alpha": 1.5, "sente_dame_enabled": False})
        manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
        self.assertEqual(bc.check_manifest_semantics(manifest), [])
        config = bc.effective_config_from_manifest(manifest)
        self.assertEqual((config["max_roi_area"], config["komi_alpha"], config["ko_swing_alpha"], config["sente_dame_enabled"]),
                         (48, 0.5, 1.5, False))

    def check_rejected(self, mutate, fragment: str) -> None:
        manifest = tf.sample_manifest()
        mutate(manifest)
        manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
        errors = [str(e) for e in jl.Validator.from_file(bc.SCHEMA_DIR / "engine_manifest.schema.json").validate(manifest)]
        errors += bc.check_manifest_semantics(manifest)
        self.assertTrue(any(fragment in e for e in errors), (fragment, errors))

    def test_wrong_engine_version_is_rejected(self):
        self.check_rejected(lambda m: m["engine"].__setitem__("version", "1.18.1"), "version")

    def test_tensorrt_prebuilt_is_rejected(self):
        def mutate(m):
            m["engine"]["backend"] = "tensorrt"
            m["engine"]["source"]["url"] = "https://github.com/lightvector/KataGo/releases/download/v1.18.1/katago-v1.18.1-tensorrt10.9-windows-x64.zip"
            m["analysis_config"]["trt_engine_cache_dir"] = "trt-cache"
            m["platform"]["backend_version"] = "TensorRT 10.9"
        self.check_rejected(mutate, "TensorRT backend must be built from the v1.18.2 tag source")

    def test_asset_from_another_release_is_rejected(self):
        self.check_rejected(lambda m: m["engine"]["source"].__setitem__(
            "url", "https://github.com/lightvector/KataGo/releases/download/v1.18.1/katago-v1.18.1-cuda12.8-cudnn9.8.0-windows-x64.zip"),
            "official v1.18.2 release asset")

    def test_wrong_weight_is_rejected(self):
        self.check_rejected(lambda m: m["model"].__setitem__("name", "kata1-b40c384nbt-s1234567890-d1234567890"), "model.name")

    def test_viewpoint_and_history_locks(self):
        self.check_rejected(lambda m: m["analysis_config"].__setitem__("report_analysis_winrates_as", "SIDETOMOVE"), "report_analysis_winrates_as")
        self.check_rejected(lambda m: m["analysis_config"].__setitem__("ignore_pre_root_history", True), "ignore_pre_root_history")
        self.check_rejected(lambda m: m["analysis_config"].__setitem__("rules", "chinese"), "rules")

    def test_self_hash_tamper_is_rejected(self):
        manifest = tf.sample_manifest()
        manifest["created_by"] = "someone-else"
        self.assertTrue(any("manifest_sha256 does not match" in e for e in bc.check_manifest_semantics(manifest)))

    def test_canonical_numbers_match_the_cross_language_vectors(self):
        for value, text in bc.CANONICAL_NUMBER_VECTORS:
            with self.subTest(value=value):
                self.assertEqual(bc.canonical_number_text(value), text)
        # A whole manifest self-hash is stable under float values that repr() would print with exponents.
        manifest = tf.sample_manifest(with_solver_config=True)
        manifest["solver_config"]["suboptimal_score_gap"] = 0.00001
        manifest["solver_config"]["ko_swing_alpha"] = 1e16
        manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
        self.assertEqual(bc.check_manifest_semantics(manifest), [])
        self.assertIn(b'"suboptimal_score_gap":0.00001', bc.canonical_json_bytes(manifest))
        self.assertIn(b'"ko_swing_alpha":10000000000000000.0', bc.canonical_json_bytes(manifest))
        self.assertEqual(bc.canonical_json_bytes({"b": 1, "a": [None, True, False, "é中", {"y": 2.0, "x": -0.0}]}),
                         b'{"a":[null,true,false,"\xc3\xa9\xe4\xb8\xad",{"x":-0.0,"y":2.0}],"b":1}')
        for bad in (float("nan"), float("inf"), 2 ** 63, {1: "x"}):
            with self.subTest(bad=bad), self.assertRaises(bc.DataError):
                bc.canonical_json_bytes({"v": bad})
        with self.assertRaises(bc.DataError):  # booleans are JSON literals, never numbers
            bc.canonical_number_text(True)


class KataGoConfigTest(unittest.TestCase):
    def test_flat_config_parsing_follows_upstream_rules(self):
        values = bc.parse_katago_config(tf.SAMPLE_ANALYSIS_CFG + 'logDir = "a#b"  # quoted\nnnCacheSizePowerOfTwo 23\n')
        self.assertEqual(values["rules"], "chinese-ogs")
        self.assertEqual(values["logDir"], "a#b")
        self.assertEqual(values["nnCacheSizePowerOfTwo"], "23")
        with self.assertRaises(bc.DataError):
            bc.parse_katago_config("a = 1\na = 2\n")
        with self.assertRaises(bc.DataError):
            bc.parse_katago_config("@include other.cfg")
        self.assertEqual(bc.parse_katago_override_settings("wideRootNoise = 0.08, rootFpuReductionMax = 0.2"),
                         {"wideRootNoise": 0.08, "rootFpuReductionMax": 0.2})

    def test_manifest_agrees_with_the_sample_config(self):
        self.assertEqual(manifest_tool.check_analysis_config(MANIFEST, tf.SAMPLE_ANALYSIS_CFG), [])

    def test_config_tamper_is_detected(self):
        self.assertTrue(manifest_tool.check_analysis_config(MANIFEST, tf.SAMPLE_ANALYSIS_CFG.replace("BLACK", "SIDETOMOVE")))
        self.assertTrue(manifest_tool.check_analysis_config(MANIFEST, tf.SAMPLE_ANALYSIS_CFG.replace("= false\nnumAnalysisThreads", "= true\nnumAnalysisThreads")))
        self.assertTrue(manifest_tool.check_analysis_config(MANIFEST, tf.SAMPLE_ANALYSIS_CFG + "overrideSettings = wideRootNoise = 0.2\n"))
        # Removing a locked key is a mismatch too, not a silent default.
        self.assertTrue(manifest_tool.check_analysis_config(MANIFEST, "\n".join(
            line for line in tf.SAMPLE_ANALYSIS_CFG.splitlines() if not line.startswith("ignorePreRootHistory"))))

    def test_file_verification_detects_tampering(self):
        import tempfile
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            # Repo layout: <root>/.cache/engine/{engine,model}; the analysis config sits beside the
            # manifest (bench/manifests/) so the same relative path works in a release package.
            (root / ".cache" / "engine" / "engine").mkdir(parents=True)
            (root / ".cache" / "engine" / "model").mkdir(parents=True)
            (root / "bench" / "manifests").mkdir(parents=True)
            exe = root / ".cache" / "engine" / "engine" / "katago.exe"
            exe.write_bytes(b"fake engine")
            model = root / ".cache" / "engine" / "model" / (bc.FROZEN_MODEL_NAME + ".bin.gz")
            model.write_bytes(b"0" * 97898094)
            cfg = root / "bench" / "manifests" / "analysis.cfg"
            cfg.write_text(tf.SAMPLE_ANALYSIS_CFG, encoding="utf-8")
            manifest = tf.sample_manifest()
            manifest["analysis_config"]["file"] = "analysis.cfg"
            manifest["engine"]["executable_sha256"] = bc.sha256_file(exe)
            manifest["platform"]["runtime_dlls"][0]["sha256"] = bc.sha256_file(exe)
            manifest["model"]["sha256"] = bc.sha256_file(model)
            manifest["analysis_config"]["sha256"] = bc.sha256_file(cfg)
            manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
            manifest_path = root / "bench" / "manifests" / "engine_manifest.windows.json"
            manifest_path.write_text(json.dumps(manifest), encoding="utf-8")
            code, result = manifest_tool.verify(manifest_path, None, False, "engine")
            self.assertEqual((code, result["errors"]), (0, []))
            self.assertEqual(result["resolved"]["engine.executable"], str(exe))
            exe.write_bytes(b"tampered engine")
            code, result = manifest_tool.verify(manifest_path, None, False, "engine")
            self.assertEqual(code, 1)
            self.assertTrue(any("SHA-256 mismatch" in e for e in result["errors"]), result["errors"])
            code, result = manifest_tool.verify(manifest_path, None, True, "pre_blind")
            self.assertEqual(code, 1)
            self.assertTrue(any("freeze_stage" in e for e in result["errors"]))


if __name__ == "__main__":
    unittest.main()
