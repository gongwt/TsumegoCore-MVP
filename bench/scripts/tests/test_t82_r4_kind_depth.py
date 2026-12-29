"""T8.2 R4: production kind/probe identity and auxiliary continuation-depth contracts."""
import copy
import json
import pathlib
import struct
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc
import counterexample_matrix as cm
import trace_factory as tf
import test_trace_contract as tc


class R4KindDepthTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R5"
        if not (cls.bundle / "inputs_t8_1_r5.jsonl").is_file():
            raise unittest.SkipTest("role A R5 handoff bundle not present in this checkout")
        cls.problem = next(r for r in cls.load_jsonl("inputs_t8_1_r5.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        cls.trace = next(r for r in cls.load_jsonl("traces_t8_1_r5_supplemental.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        cls.raw = next(r for r in cls.load_jsonl("handoff_evidence_r5.jsonl") if r["problem_id"] == "f5-ko-ok-007")

    @classmethod
    def load_jsonl(cls, name):
        return [json.loads(line) for line in (cls.bundle / name).read_text(encoding="utf-8").splitlines() if line.strip()]

    def verify(self, trace, raw=None):
        return bc.verify_trajectory_record(trace, self.problem, dict(trace["effective_budget"]), None,
                                           require_complete_root_u=True, check_solution_sgf=True, raw_evidence=raw)

    @staticmethod
    def rename(trace, raw, index, qid):
        old = trace["query_diagnostics"][index]["query_id"]
        trace["query_diagnostics"][index]["query_id"] = qid
        for exchange in raw["raw_exchanges"]:
            if exchange["query_id"] == old:
                exchange["query_id"] = qid
        for candidate in raw["candidates"]:
            for adopted in candidate["adopted_probes"].values():
                if adopted and adopted["query_id"] == old:
                    adopted["query_id"] = qid

    @staticmethod
    def suffix(query):
        values = [query["max_visits_requested"], len(query["history_path"])]
        for color, move in query["history_path"]:
            ordinal = 361 if move == "pass" else ord(move[0]) - 97 + 19 * (ord(move[1]) - 97)
            values.extend(({"B": 1, "W": 2}[color], ordinal))
        value = 2166136261
        for item in values:
            for byte in struct.pack("<I", item):
                value = ((value ^ byte) * 16777619) & 0xFFFFFFFF
        return f"_v{query['max_visits_requested']}_h{value:08x}"

    def change_kind_or_probe(self, trace, raw, case):
        if case == "swap":
            for query in trace["query_diagnostics"][:3] + raw["raw_exchanges"][:3]:
                query["probe_id"] = {"strict": "equal", "equal": "strict"}.get(query["probe_id"], query["probe_id"])
            probes = raw["candidates"][0]["adopted_probes"]
            probes["strict"], probes["equal"] = probes["equal"], probes["strict"]
        elif case == "strict-id":
            self.rename(trace, raw, 2, trace["query_diagnostics"][2]["query_id"].replace("_root_equal_", "_root_strict_"))
        elif case == "stab":
            query = trace["query_diagnostics"][2]
            query.update(stage="tier2", history_path=[["W", "ca"]], visits=200)
            self.rename(trace, raw, 2, "g2_stab_strict_m2_r3_1_v800_h5ef8ad65")
            trace["budget_stats"].update(root_probe_queries=2, tier2_queries=3)
            raw["raw_exchanges"][2].update(budget_stage="tier2", exec_stage="stability_deepening",
                moves=["W:ca"], continuation_depth=1, root_visits=200, move_infos=[])
            raw["candidates"][0]["adopted_probes"]["equal"].update(
                response_location="root_visits", visits_source="stability_deepening")
        else:
            index, probe = (3, "strict") if case == "answer-strict" else (4, "lenient")
            query = trace["query_diagnostics"][index]
            self.rename(trace, raw, index, query["query_id"].replace("_equal_", f"_{probe}_"))
            query["probe_id"] = raw["raw_exchanges"][index]["probe_id"] = probe

    def test_01_probe_identity_and_kind_rules_on_trace_and_handoff(self):
        self.assertEqual(self.verify(copy.deepcopy(self.trace), copy.deepcopy(self.raw)), [])
        for case in ("swap", "strict-id", "stab", "answer-strict", "ignore-lenient"):
            trace, raw = copy.deepcopy((self.trace, self.raw))
            self.change_kind_or_probe(trace, raw, case)
            for with_raw in (False, True):
                with self.subTest(case=case, with_raw=with_raw):
                    errors = self.verify(trace, raw if with_raw else None)
                    self.assertTrue(errors, case)
                    expected = "permits only" if case in ("answer-strict", "ignore-lenient") else "encoded probe"
                    self.assertTrue(any(expected in error for error in errors), errors)

    def test_02_ko_auxiliary_depth_one_two_three_are_rejected_with_correct_fnv(self):
        for kind in ("ko_ans", "ko_ign"):
            for depth in (1, 2, 3):
                trace, raw = copy.deepcopy((self.trace, self.raw))
                index = 3 if kind == "ko_ans" else 4
                query = trace["query_diagnostics"][index]
                query["history_path"] = query["history_path"][:depth]
                qid = query["query_id"].split("_v800_")[0] + self.suffix(query)
                self.rename(trace, raw, index, qid)
                raw["raw_exchanges"][index].update(continuation_depth=depth,
                    moves=[":".join(item) for item in query["history_path"]])
                for with_raw in (False, True):
                    with self.subTest(kind=kind, depth=depth, with_raw=with_raw):
                        errors = self.verify(trace, raw if with_raw else None)
                        self.assertTrue(any(f"{kind} requires continuation_depth >= 4" in error for error in errors), errors)

    def test_03_sente_and_sente_ref_minimum_and_short_by_one(self):
        for kind, minimum in (("sente", 2), ("sente_ref", 3)):
            for depth in (minimum - 1, minimum):
                trace, raw = copy.deepcopy((self.trace, self.raw))
                query = trace["query_diagnostics"][3]
                query["history_path"] = query["history_path"][:depth]
                query["probe_id"] = "strict"
                base = f"g2_{kind}_strict_m2_r4_1"
                qid = base + self.suffix(query)
                self.rename(trace, raw, 3, qid)
                raw["raw_exchanges"][3].update(probe_id="strict", continuation_depth=depth,
                    moves=[":".join(item) for item in query["history_path"]])
                with self.subTest(kind=kind, depth=depth):
                    for with_raw in (False, True):
                        errors = self.verify(trace, raw if with_raw else None)
                        self.assertEqual(bool(errors), depth < minimum, errors)
                        if depth < minimum:
                            self.assertTrue(any(f"continuation_depth >= {minimum}" in error for error in errors), errors)

    def test_04_history_prefix_does_not_count_toward_auxiliary_depth_and_pass_is_legal(self):
        for include_pass in (False, True):
            trace = tc.sample_record()
            trace["solution_sgf"] = tc.PROBLEM["sgf"][:-1] + ";B[ba])"
            view = bc.problem_view(tc.PROBLEM)
            continuation = [[view.position.to_play, "ba"]] + cm.key_responses_sequence(view, "ba", 3)
            if include_pass:
                continuation[-1][1] = "pass"
            history = tc.PRE_MOVES + continuation
            query = tf.query("placeholder", "tier2", "equal", history_path=history)
            query["query_id"] = "g2_ko_ans_equal_m1_r4_1" + self.suffix(query)
            trace["query_diagnostics"].append(query)
            trace["budget_stats"]["tier2_queries"] += 1
            with self.subTest(include_pass=include_pass):
                self.assertEqual(bc.verify_trajectory_record(trace, tc.PROBLEM, dict(trace["effective_budget"]), None,
                    require_complete_root_u=False, check_solution_sgf=True), [])
            query["history_path"] = tc.PRE_MOVES + continuation[:3]
            query["query_id"] = "g2_ko_ans_equal_m1_r4_1" + self.suffix(query)
            with self.subTest(include_pass=include_pass, short=True):
                errors = bc.verify_trajectory_record(trace, tc.PROBLEM, dict(trace["effective_budget"]), None,
                    require_complete_root_u=False, check_solution_sgf=True)
                self.assertTrue(any("ko_ans requires continuation_depth >= 4" in error for error in errors), errors)

    def test_05_custom_id_and_restored_original_remain_valid(self):
        trace, raw = copy.deepcopy((self.trace, self.raw))
        self.rename(trace, raw, 4, "custom_external_ko_ign_without_binding_suffix")
        self.assertEqual(self.verify(trace, raw), [])
        self.assertEqual(self.verify(copy.deepcopy(self.trace), copy.deepcopy(self.raw)), [])
        self.assertEqual(self.trace["best_moves"][0]["visits_equal"], 200)
        self.assertIsNone(self.trace["ko_diagnostic"]["approach_extra_plies"])

    def test_06_original_problem_readback_without_handoff_is_unchanged(self):
        self.assertEqual(self.verify(copy.deepcopy(self.trace)), [])
        self.assertEqual(self.verify(copy.deepcopy(self.trace), copy.deepcopy(self.raw)), [])


if __name__ == "__main__":
    unittest.main()
