"""Third limited T8.2 review: production rule proof and complete query binding."""
import copy
import json
import pathlib
import struct
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc


class ThirdLimitedR5Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R5"
        if not (cls.bundle / "inputs_t8_1_r5.jsonl").is_file():
            raise unittest.SkipTest("role A R5 handoff bundle not present in this checkout")
        cls.inputs = {r["problem_id"]: r for r in cls.load_jsonl("inputs_t8_1_r5.jsonl")}
        cls.handoff = {r["problem_id"]: r for r in cls.load_jsonl("handoff_evidence_r5.jsonl")}
        cls.traces = {}
        cls.bound_traces = []
        for name in ("traces_t8_1_r5_samples.jsonl", "traces_t8_1_r5_legacy_samples.jsonl",
                     "traces_t8_1_r5_supplemental.jsonl"):
            for trace in cls.load_jsonl(name):
                cls.traces[trace["problem_id"]] = trace
                if name != "traces_t8_1_r5_legacy_samples.jsonl":
                    cls.bound_traces.append(trace)

    @classmethod
    def load_jsonl(cls, name):
        return [json.loads(line) for line in (cls.bundle / name).read_text(encoding="utf-8").splitlines() if line.strip()]

    def verify(self, pid, trace, raw=None, with_raw=False, synthetic=False):
        return bc.verify_trajectory_record(
            trace, self.inputs[pid], dict(trace["effective_budget"]), None,
            require_complete_root_u=True, check_solution_sgf=True,
            raw_evidence=raw if with_raw else None, allow_synthetic_rule_proof=synthetic)

    @staticmethod
    def independent_suffix(query):
        values = [query["max_visits_requested"], len(query["history_path"])]
        for color, move in query["history_path"]:
            ordinal = 361 if move == "pass" else ord(move[0]) - 97 + 19 * (ord(move[1]) - 97)
            values.extend(({"B": 1, "W": 2}[color], ordinal))
        value = 2166136261
        for item in values:
            for byte in struct.pack("<I", item):
                value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
        return f"_v{query['max_visits_requested']}_h{value:08x}"

    def test_01_fnv_binds_all_139_queries_and_complete_path_controls(self):
        queries = [q for trace in self.bound_traces for q in trace["query_diagnostics"]]
        self.assertEqual(len(queries), 139)
        for query in queries:
            with self.subTest(query_id=query["query_id"]):
                self.assertTrue(query["query_id"].endswith(self.independent_suffix(query)))
        base = self.traces["r1-stab-clean-control"]
        self.assertEqual(self.verify(base["problem_id"], base), [])
        mutations = []
        for mode in ("wrong-second", "wrong-second-both", "wrong-visits", "wrong-suffix"):
            trace = copy.deepcopy(base)
            raw = copy.deepcopy(self.handoff[base["problem_id"]])
            query = trace["query_diagnostics"][4]
            if mode in ("wrong-second", "wrong-second-both"):
                query["history_path"][1][1] = "bb"
                if mode == "wrong-second-both":
                    raw["raw_exchanges"][4]["moves"][1] = "W:bb"
            elif mode == "wrong-visits":
                query["max_visits_requested"] = 799
            else:
                query["query_id"] = query["query_id"][:-8] + "11e73af2"
            with self.subTest(mode=mode):
                errors = self.verify(base["problem_id"], trace, raw, with_raw=mode != "wrong-second")
                self.assertTrue(any("FNV" in error for error in errors), errors)
        self.assertEqual(bc._move_ordinal("pass"), 361)

    def test_02_generation_and_candidate_ordinal_are_not_g2_special_cases(self):
        base = self.traces["r1-stab-clean-control"]
        for generation in (1, 2, 12):
            for bad in (False, True):
                trace = copy.deepcopy(base)
                query = trace["query_diagnostics"][4]
                query["query_id"] = query["query_id"].replace("g2_", f"g{generation}_").replace(
                    "_c3_", "_c4_" if bad else "_c3_")
                with self.subTest(generation=generation, bad=bad):
                    self.assertEqual(bool(self.verify(base["problem_id"], trace)), bad)
        trace = copy.deepcopy(base)
        trace["query_diagnostics"][4]["query_id"] = "custom_diag_probe_strict_001"
        self.assertEqual(self.verify(base["problem_id"], trace), [])

    def test_03_stability_equal_is_rejected_with_and_without_handoff(self):
        pid = "f5-ko-ok-007"
        trace = copy.deepcopy(self.traces[pid])
        raw = copy.deepcopy(self.handoff[pid])
        query = trace["query_diagnostics"][2]
        query.update(stage="tier2", history_path=[["W", "ca"]], visits=200)
        query["query_id"] = "g2_stab_equal_m2_r3_1" + self.independent_suffix(query)
        self.assertEqual(query["query_id"], "g2_stab_equal_m2_r3_1_v800_h5ef8ad65")
        trace["budget_stats"].update(root_probe_queries=2, tier2_queries=3)
        exchange = raw["raw_exchanges"][2]
        exchange.update(query_id=query["query_id"], budget_stage="tier2", exec_stage="stability_deepening",
                        moves=["W:ca"], continuation_depth=1, root_visits=200, move_infos=[])
        adopted = raw["candidates"][0]["adopted_probes"]["equal"]
        adopted.update(query_id=query["query_id"], response_location="root_visits", visits_source="stability_deepening")
        for with_raw in (False, True):
            with self.subTest(with_raw=with_raw):
                errors = self.verify(pid, trace, raw, with_raw=with_raw)
                self.assertTrue(any("strict/lenient" in error or "cannot adopt" in error for error in errors), errors)
        self.assertEqual(self.verify(pid, self.traces[pid], self.handoff[pid], with_raw=True), [])

    def test_04_production_rule_proof_status_and_explicit_synthetic_mode(self):
        pid = "f5-ko-ok-007"
        for value in (None, 200):
            trace = copy.deepcopy(self.traces[pid])
            trace["evidence_level"] = "kRuleProven"
            trace["best_moves"][0].update(evidence_level="kRuleProven", visits_equal=value)
            with self.subTest(visits_equal=value):
                self.assertTrue(self.verify(pid, trace))
        trace = copy.deepcopy(self.traces[pid])
        trace["evidence_level"] = "kRuleProven"
        trace["best_moves"][0].update(evidence_level="kRuleProven", visits_equal=None)
        self.assertEqual(self.verify(pid, trace, synthetic=True), [])
        direct = copy.deepcopy(self.traces[pid])
        direct["best_moves"].append(copy.deepcopy(direct["best_moves"][0]))
        direct["best_moves"][1].update(move="db", status="kSeki", evidence_level="kRuleProven")
        errors = []
        bc._check_rule_proof_statuses(direct, errors)
        self.assertTrue(any("db" in error and "kSeki" in error for error in errors), errors)

    def test_05_d4_pass_with_or_without_handoff_and_unique_single_step_mismatch(self):
        pid = "r5-root-pass-pv"
        trace = copy.deepcopy(self.traces[pid])
        raw = copy.deepcopy(self.handoff[pid])
        trace["best_moves"][0]["pv"] = ["da", "pass"]
        for query in trace["query_diagnostics"]:
            if query["stage"] == "tier2":
                query["visits"] = 400
        for exchange in raw["raw_exchanges"]:
            if exchange["budget_stage"] == "tier2":
                exchange["root_visits"] = 400
        self.assertEqual(trace["best_moves"][0]["visits_strict"], 200)
        for with_raw in (False, True):
            with self.subTest(with_raw=with_raw):
                self.assertEqual(self.verify(pid, trace, raw, with_raw=with_raw), [])
        clean = copy.deepcopy(self.traces["r1-stab-clean-control"])
        clean["query_diagnostics"][2]["visits"] = 71
        errors = self.verify("r1-stab-clean-control", clean)
        self.assertTrue(any("unique single-step" in error for error in errors), errors)

    def test_06_true_equal_visits_and_unknown_approach_plies_are_preserved(self):
        pid = "f5-ko-ok-007"
        trace = self.traces[pid]
        self.assertEqual(trace["best_moves"][0]["visits_equal"], 200)
        self.assertIsNone(trace["ko_diagnostic"]["approach_extra_plies"])
        self.assertIsNone(self.handoff[pid]["approach_extra_plies"])
        self.assertEqual(self.verify(pid, trace, self.handoff[pid], with_raw=True), [])


if __name__ == "__main__":
    unittest.main()
