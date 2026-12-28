"""Second limited T8.2 review: candidate-local equal evidence and raw handoff integrity."""
import contextlib
import copy
import io
import json
import pathlib
import sys
import tempfile
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc
import trace_factory as tf
import verify_eval_output as vo


class SecondLimitedR5Test(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R5"
        required = ["inputs_t8_1_r5.jsonl", "handoff_evidence_r5.jsonl", "traces_t8_1_r5_samples.jsonl",
                    "traces_t8_1_r5_legacy_samples.jsonl", "traces_t8_1_r5_supplemental.jsonl"]
        if any(not (cls.bundle / name).is_file() for name in required):
            raise unittest.SkipTest("role A R5 handoff bundle not present in this checkout")
        cls.inputs = {r["problem_id"]: r for r in cls.load_jsonl(required[0])}
        cls.handoff = {r["problem_id"]: r for r in cls.load_jsonl(required[1])}
        cls.traces = {}
        for name in required[2:]:
            for trace in cls.load_jsonl(name):
                cls.traces[trace["problem_id"]] = trace

    @classmethod
    def load_jsonl(cls, name):
        return [json.loads(line) for line in (cls.bundle / name).read_text(encoding="utf-8").splitlines() if line.strip()]

    def read_back(self, pid, trace=None, raw=None, with_raw=True):
        trace = copy.deepcopy(self.traces[pid] if trace is None else trace)
        raw = copy.deepcopy(self.handoff[pid] if raw is None else raw)
        return bc.verify_trajectory_record(
            trace, self.inputs[pid], dict(trace["effective_budget"]), None,
            require_complete_root_u=True, check_solution_sgf=True,
            raw_evidence=raw if with_raw else None)

    def cli_verify(self, pid, raw_records):
        trace = self.traces[pid]
        summary = {key: trace[key] for key in vo.MIRRORED}
        summary["best_moves"] = [c["move"] for c in trace["best_moves"]]
        errors, _ = vo.verify([(1, bc.dump_json_line(self.inputs[pid]).decode("utf-8"), self.inputs[pid])],
                              [bc.dump_json_line(summary).decode("utf-8")],
                              [bc.dump_json_line(trace).decode("utf-8")], None, True, raw_records)
        return errors

    @staticmethod
    def evaluated(raw, move):
        return next(c for c in raw["candidates"] if c["move"] == move and c["section"] != "unchecked_candidates")

    @staticmethod
    def exchange(raw, qid):
        return next(q for q in raw["raw_exchanges"] if q["query_id"] == qid)

    def test_01_equal_source_label_cannot_remove_required_evidence(self):
        for source in ("single_ko_equal_probe_unfavorable", "strict+lenient", "renamed-source", "benson_original_board"):
            for value in (None, 0, 29, 30, 200):
                with self.subTest(source=source, visits_equal=value):
                    trace = copy.deepcopy(self.traces["f5-ko-ok-007"])
                    trace["best_moves"][0]["proof_or_probe_source"] = source
                    trace["best_moves"][0]["visits_equal"] = value
                    errors = self.read_back("f5-ko-ok-007", trace, with_raw=False)
                    self.assertEqual(bool(errors), value is None or value < 30, errors)
        trace = copy.deepcopy(self.traces["f5-ko-ok-007"])
        raw = copy.deepcopy(self.handoff["f5-ko-ok-007"])
        trace["best_moves"][0].update(proof_or_probe_source="strict+lenient", visits_equal=None)
        candidate = self.evaluated(raw, "ca")
        candidate["visits_equal"] = None
        candidate["adopted_probes"].pop("equal")
        self.assertTrue(self.read_back("f5-ko-ok-007", trace, raw))

    def test_02_equal_requirement_is_per_candidate_with_positive_exemptions(self):
        proven = tf.candidate("aa", "kDefenderFavorableKo", "kRuleProven", source="benson_original_board",
                              visits_strict=0, visits_lenient=0)
        ordinary = tf.candidate("bb", "kUnconditionalAlive", "kEngineEstimated", source="renamed",
                                visits_strict=30, visits_lenient=30)
        ko = tf.candidate("cc", "kDefenderUnfavorableKo", "kEngineEstimated", source="strict+lenient",
                          visits_strict=30, visits_lenient=30)
        trace = {"effective_budget": {"min_candidate_visits": 30}, "best_moves": [ordinary, proven, ko],
                 "unresolved_moves": [], "ko_diagnostic": {"involved": False}, "query_diagnostics": []}
        errors = []
        bc._check_candidate_query_evidence(trace, None, errors)
        self.assertTrue(any("cc" in error and "visits_equal is null" in error for error in errors), errors)
        self.assertFalse(any("aa" in error or "bb" in error for error in errors), errors)
        ko["visits_equal"] = 30
        errors = []
        bc._check_candidate_query_evidence(trace, None, errors)
        self.assertEqual(errors, [])

    def test_03_explicit_handoff_requires_exact_batch_coverage(self):
        self.assertEqual(self.cli_verify("i6-measured", {"i6-measured": self.handoff["i6-measured"]}), [])
        self.assertTrue(self.cli_verify("i6-measured", {}))
        other = copy.deepcopy(self.handoff["i6-null"])
        other["problem_id"] = "unrelated-other"
        errors = self.cli_verify("i6-measured", {"i6-measured": self.handoff["i6-measured"],
                                                "unrelated-other": other})
        self.assertTrue(any("do not belong" in error for error in errors), errors)

    def test_04_auxiliary_substitution_and_wrong_visits_source_are_rejected(self):
        trace = copy.deepcopy(self.traces["f5-ko-ok-007"])
        raw = copy.deepcopy(self.handoff["f5-ko-ok-007"])
        trace["best_moves"][0]["visits_equal"] = 400
        candidate = self.evaluated(raw, "ca")
        candidate["visits_equal"] = 400
        candidate["adopted_probes"]["equal"].update(
            query_id="g2_ko_ans_equal_m2_r4_1_v800_hae224d8e", visits=400,
            response_location="root_visits", visits_source="stability_deepening")
        errors = self.read_back("f5-ko-ok-007", trace, raw)
        self.assertTrue(any("conflicts with the adopted query stages" in error for error in errors), errors)
        raw = copy.deepcopy(self.handoff["i6-measured"])
        self.evaluated(raw, "da")["adopted_probes"]["strict"]["visits_source"] = "fallback_single_step"
        self.assertTrue(self.read_back("i6-measured", raw=raw))

    def test_05_wire_reply_and_source_pv_are_bound_even_when_effective_fields_survive(self):
        raw = copy.deepcopy(self.handoff["r5-root-pass-pv"])
        self.exchange(raw, "g2_root_strict_r1_v800_hab0d3e94")["move_infos"][0]["raw_first_reply"] = "aa"
        self.assertTrue(self.read_back("r5-root-pass-pv", raw=raw))
        pid = "r5-stab-inherited-pv"
        for field, value in (("raw_first_reply", "aa"), ("pv", ["da", "bb"])):
            raw = copy.deepcopy(self.handoff[pid])
            info = self.exchange(raw, "g2_root_strict_r1_v800_hab0d3e94")["move_infos"][0]
            info[field] = value
            with self.subTest(inherited_mutation=field):
                self.assertTrue(self.read_back(pid, raw=raw))
        for positive in ("r5-root-pass-pv", "r5-root-missing-head-pv", "r5-focus-refill-child-empty-pv",
                         "r5-stab-inherited-pv", "r5-hist-root-and-child-empty-pv"):
            with self.subTest(positive=positive):
                self.assertEqual(self.read_back(positive), [])

    def test_06_adopted_root_visits_cannot_be_associated_with_another_candidate(self):
        pid = "r4-multi-cand-partial-art-mixed"
        raw = copy.deepcopy(self.handoff[pid])
        self.evaluated(raw, "da")["adopted_probes"]["strict"]["query_id"] = \
            "g2_stab_strict_m22_r5_3_v800_h49988112"
        errors = self.read_back(pid, raw=raw)
        self.assertTrue(any("different candidate/path" in error for error in errors), errors)

    def test_07_inherited_source_must_be_complete_prior_same_probe_path_prefix(self):
        pid = "r5-stab-inherited-pv"
        raw = copy.deepcopy(self.handoff[pid])
        adopted = self.evaluated(raw, "da")["adopted_probes"]["strict"]
        adopted["inherited_from_query_id"] = "external-wrong-history"
        raw["raw_exchanges"].insert(0, {
            "query_id": "external-wrong-history", "probe_id": "strict", "budget_stage": "root_probe",
            "exec_stage": "tier1_probes", "continuation_depth": 0, "root_pre_moves_len": 0,
            "moves": ["B:db"], "root_visits": 400,
            "move_infos": [{"move": "da", "pv": ["da", "ab"], "raw_first_reply": "ab",
                            "visits": 200, "is_artificial_reply": False}],
        })
        self.assertTrue(self.read_back(pid, raw=raw))
        for source in ("g2_stab_strict_m3_r3_1_v800_hd7b1cb57", "g2_root_lenient_r2_v800_hab0d3e94"):
            raw = copy.deepcopy(self.handoff[pid])
            self.evaluated(raw, "da")["adopted_probes"]["strict"]["inherited_from_query_id"] = source
            with self.subTest(inherited_source=source):
                self.assertTrue(self.read_back(pid, raw=raw))

    def test_08_malformed_raw_arrays_return_normal_errors_without_traceback(self):
        for mutate in (
                lambda raw: raw.update(raw_exchanges=[None]),
                lambda raw: raw.update(candidates=[None]),
                lambda raw: self.evaluated(raw, "da").update(adopted_probes=[]),
                lambda raw: self.exchange(raw, "g2_root_strict_r1_v800_hab0d3e94").update(move_infos=[None])):
            raw = copy.deepcopy(self.handoff["i6-measured"])
            mutate(raw)
            with self.subTest(mutation=mutate):
                self.assertTrue(self.read_back("i6-measured", raw=raw))
        with tempfile.TemporaryDirectory() as tmp_name:
            tmp = pathlib.Path(tmp_name)
            trace = self.traces["i6-measured"]
            summary = {key: trace[key] for key in vo.MIRRORED}
            summary["best_moves"] = [c["move"] for c in trace["best_moves"]]
            paths = {}
            for name, record in (("problems", self.inputs["i6-measured"]), ("summary", summary), ("traces", trace)):
                paths[name] = tmp / f"{name}.jsonl"
                paths[name].write_bytes(bc.dump_json_line(record))
            raw = copy.deepcopy(self.handoff["i6-measured"])
            raw["raw_exchanges"] = [None]
            handoff_path = tmp / "handoff.jsonl"
            handoff_path.write_bytes(bc.dump_json_line(raw))
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                code = vo.main(["--problems", str(paths["problems"]), "--summary", str(paths["summary"]),
                                "--traces", str(paths["traces"]), "--handoff-evidence", str(handoff_path),
                                "--require-problem-readback"])
            self.assertEqual(code, 1)
            self.assertNotIn("Traceback", out.getvalue())
            self.assertIn("raw_exchanges[0] must be an object", out.getvalue())

    def test_09_external_ids_and_distinct_root_candidate_visits_remain_valid(self):
        for candidate_visits in (200, 400):
            trace = copy.deepcopy(self.traces["i6-measured"])
            raw = copy.deepcopy(self.handoff["i6-measured"])
            replacements = {"g2_root_strict_r1_v800_hab0d3e94": "external-root-strict",
                            "g2_root_lenient_r2_v800_hab0d3e94": "external-root-lenient"}
            for query in trace["query_diagnostics"]:
                query["query_id"] = replacements[query["query_id"]]
            for query in raw["raw_exchanges"]:
                query["query_id"] = replacements[query["query_id"]]
                query["move_infos"][0]["visits"] = candidate_visits
            candidate = self.evaluated(raw, "da")
            for probe, adopted in candidate["adopted_probes"].items():
                adopted["query_id"] = replacements[adopted["query_id"]]
                adopted["visits"] = candidate_visits
                candidate[f"visits_{probe}"] = candidate_visits
                trace["best_moves"][0][f"visits_{probe}"] = candidate_visits
            with self.subTest(candidate_visits=candidate_visits):
                self.assertEqual(self.read_back("i6-measured", trace, raw), [])

    def test_10_missing_auxiliary_duplicates_and_unchecked_fabrication_are_rejected(self):
        raw = copy.deepcopy(self.handoff["f5-ko-ok-007"])
        raw["raw_exchanges"] = [q for q in raw["raw_exchanges"] if "_ko_ans_" not in q["query_id"]]
        self.assertTrue(self.read_back("f5-ko-ok-007", raw=raw))
        raw = copy.deepcopy(self.handoff["i6-measured"])
        raw["raw_exchanges"].append(copy.deepcopy(raw["raw_exchanges"][0]))
        self.assertTrue(self.read_back("i6-measured", raw=raw))
        raw = copy.deepcopy(self.handoff["i6-measured"])
        unchecked = next(c for c in raw["candidates"] if c["section"] == "unchecked_candidates")
        unchecked["status"] = "kUnconditionalAlive"
        self.assertTrue(self.read_back("i6-measured", raw=raw))

    def test_11_production_request_id_binds_first_continuation_without_handoff(self):
        trace = copy.deepcopy(self.traces["r1-stab-clean-control"])
        trace["query_diagnostics"][2]["history_path"] = [["B", "bb"]]
        errors = self.read_back("r1-stab-clean-control", trace, with_raw=False)
        self.assertTrue(any("encoded candidate ordinal 3" in error and "ordinal 20" in error
                            for error in errors), errors)
        trace["query_diagnostics"][2]["query_id"] = "external-custom-id"
        self.assertEqual(self.read_back("r1-stab-clean-control", trace, with_raw=False), [])

    def test_12_external_pass_root_adoption_is_not_rejected_by_successor_visits(self):
        trace = copy.deepcopy(self.traces["i6-measured"])
        raw = copy.deepcopy(self.handoff["i6-measured"])
        trace["best_moves"][0]["pv"] = ["da", "pass"]
        for exchange in raw["raw_exchanges"]:
            exchange["move_infos"][0].update(pv=["da", "pass"], raw_first_reply="pass")
        candidate = self.evaluated(raw, "da")
        for adopted in candidate["adopted_probes"].values():
            adopted.update(first_reply_source="raw_response", raw_first_reply="pass",
                           effective_first_reply="pass", effective_pv=["da", "pass"])
        for probe in ("strict", "lenient"):
            query = next(copy.deepcopy(q) for q in self.traces["r5-root-pass-pv"]["query_diagnostics"]
                         if "_t2_" in q["query_id"] and q["probe_id"] == probe)
            exchange = next(copy.deepcopy(q) for q in self.handoff["r5-root-pass-pv"]["raw_exchanges"]
                            if "_t2_" in q["query_id"] and q["probe_id"] == probe)
            query["visits"] = 400
            exchange["root_visits"] = 400
            trace["query_diagnostics"].append(query)
            trace["budget_stats"]["tier2_queries"] += 1
            raw["raw_exchanges"].append(exchange)
        self.assertEqual(self.read_back("i6-measured", trace, raw), [])
        self.assertEqual(candidate["adopted_probes"]["strict"]["visits"], 200)
        self.assertEqual([q["visits"] for q in trace["query_diagnostics"] if "_t2_" in q["query_id"]], [400, 400])


if __name__ == "__main__":
    unittest.main()
