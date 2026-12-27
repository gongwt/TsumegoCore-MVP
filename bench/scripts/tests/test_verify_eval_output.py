"""verify_eval_output.py: the read-back of a tsumego-eval run (T5.1)."""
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
import bench_common as bc  # noqa: E402
import trace_factory as tf  # noqa: E402
import verify_eval_output as vo  # noqa: E402
# The ranker's outputs and the manifests that freeze a conflict policy are defined once, by the contract
# tests of the trajectory: the policy is read back here through the same records.
import test_trace_contract as tc  # noqa: E402

MANIFEST = tf.sample_manifest()
# The design document's example: black's corner with two eyes, already alive, so no move is recommended.
PROBLEM = {"problem_id": "corner-two-eyes",
           "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])",
           "target_coord": "cb", "polarity": "kLive", "history_origin": "kSetupPosition"}
SUMMARY = {"problem_id": "corner-two-eyes", "best_status": "kUnconditionalAlive", "evidence_level": "kRuleProven",
           "best_moves": [], "goal_proving_move": None, "status_goal_achieved": False,
           "tiebreak_optimization_completed": False, "all_candidates_evaluated": False,
           "root_optimality_confirmed": False, "history_assumption": "kFreshSetup", "stop_reason": "kRuleTerminated"}


def root_settled_trace(problem: dict, **overrides) -> dict:
    """The trace of a root that settled by rule: no query, no candidate, the status of the board itself."""
    record = tf.make_trajectory_record(
        problem, resolved_polarity="kLive", stop_reason="kRuleTerminated", history_assumption="kFreshSetup",
        best=[], unresolved=[], unchecked=[], queries=[], target_zone=None, target_chains=["aa", "ab", "ac", "ba",
        "ca", "cb", "da", "ea", "eb", "bc", "cc", "dc", "ec"], entered_move_selection=False,
        manifest_sha256=MANIFEST["manifest_sha256"])
    record["best_status"] = "kUnconditionalAlive"  # the factory leaves kUnknown when no candidate is ranked
    record["evidence_level"] = "kRuleProven"
    record.update(overrides)
    return record


class VerifyEvalOutputTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = pathlib.Path(self._tmp.name)
        self.problems = self.write("problems.jsonl", bc.dump_json_line(PROBLEM).replace(b"\n", b"\r\n"))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(SUMMARY))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)))
        self.manifest = self.write("manifest.json", json.dumps(MANIFEST).encode("utf-8"))

    def tearDown(self):
        self._tmp.cleanup()

    def write(self, name: str, data: bytes) -> pathlib.Path:
        path = self.tmp / name
        path.write_bytes(data)
        return path

    def run_tool(self, *extra: str) -> tuple[int, str]:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = vo.main(["--problems", str(self.problems), "--summary", str(self.summary), "--traces",
                            str(self.traces), "--manifest", str(self.manifest), *extra])
        return code, out.getvalue()

    def run_with(self, strict: bool = False, **option: str | None) -> tuple[int, str]:
        """The tool with the options of ``run_tool``, each of ``option`` replaced by its value or left out (None)."""
        values = {"--problems": str(self.problems), "--summary": str(self.summary), "--traces": str(self.traces),
                  "--manifest": str(self.manifest)}
        values.update(option)
        argv = [word for name, value in values.items() if value is not None for word in (name, value)]
        if strict:
            argv.append("--require-problem-readback")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = vo.main(argv)
        return code, out.getvalue()

    def test_a_consistent_run_passes_and_is_read_back_with_its_problem(self):
        code, text = self.run_tool()
        self.assertEqual(code, 0, text)
        self.assertIn("1 problems, 1 summaries, 1 traces; 1 read back with their problem", text)

    def test_the_summary_is_checked_alone_when_no_traces_are_asked_for(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = vo.main(["--problems", str(self.problems), "--summary", str(self.summary)])
        self.assertEqual(code, 0, out.getvalue())
        self.assertIn("1 problems, 1 summaries, 0 traces", out.getvalue())

    def test_a_cr_a_bom_or_a_last_line_without_lf_is_refused(self):
        for name, data in (("summary.jsonl", bc.dump_json_line(SUMMARY).replace(b"\n", b"\r\n")),
                           ("summary.jsonl", b"\xef\xbb\xbf" + bc.dump_json_line(SUMMARY)),
                           ("summary.jsonl", bc.dump_json_line(SUMMARY).rstrip(b"\n")),
                           ("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)).replace(b"\n", b"\r\n"))):
            with self.subTest(name=name, data=data[-6:]):
                saved = (self.tmp / name).read_bytes()
                (self.tmp / name).write_bytes(data)
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertRegex(text, "BOM|CR|no LF")
                (self.tmp / name).write_bytes(saved)

    def test_a_summary_that_parts_from_its_trace_is_refused(self):
        for field, value in (("stop_reason", "kSearchConverged"), ("best_status", "kDead"),
                             ("evidence_level", "kUnresolved"), ("history_assumption", "kVerifiedHistory"),
                             ("root_optimality_confirmed", True)):
            with self.subTest(field=field):
                changed = dict(SUMMARY, **{field: value})
                self.summary = self.write("summary.jsonl", bc.dump_json_line(changed))
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertIn(f"summary corner-two-eyes (line 1): {field}={value!r} does not mirror the trace's", text)
        self.summary = self.write("summary.jsonl", bc.dump_json_line(dict(SUMMARY, best_moves=["aa"])))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("summary corner-two-eyes (line 1): best_moves does not mirror", text)
        # A summary of another problem, in the other order: each line is held to the problem of its own number.
        self.summary = self.write("summary.jsonl", bc.dump_json_line(dict(SUMMARY, problem_id="another")))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("summary line 1: problem_id 'another' is not 'corner-two-eyes'", text)

    def test_a_line_count_that_differs_from_the_input_is_refused(self):
        self.summary = self.write("summary.jsonl", bc.dump_json_line(SUMMARY) * 2)
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("summary: 2 lines for 1 problems", text)
        self.traces.write_bytes(b"")
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("traces: 0 lines for 1 problems", text)

    def test_a_trace_read_against_another_problem_or_manifest_is_refused(self):
        other = dict(PROBLEM, polarity="kKill")
        record = root_settled_trace(PROBLEM)
        record["input_sha256"] = bc.input_sha256(other)  # the hash of a problem it is not
        self.traces = self.write("traces.jsonl", bc.dump_json_line(record))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn(f"input_sha256 {bc.input_sha256(other)} does not match the problem ({bc.input_sha256(PROBLEM)})",
                      text)
        # A manifest changed without a new self hash: named as such, and its hash is no longer the trace's.
        tampered = dict(MANIFEST, notes="changed without a new self hash")
        self.manifest = self.write("manifest.json", json.dumps(tampered).encode("utf-8"))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("manifest: manifest_sha256 does not match the recomputed self hash", text)
        sealed = dict(tampered, manifest_sha256=bc.manifest_self_hash(tampered))
        self.manifest = self.write("manifest.json", json.dumps(sealed).encode("utf-8"))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("manifest_sha256 differs from the loaded manifest", text)

    def test_a_problem_the_bench_reader_cannot_read_is_named(self):
        # A ko point given on a stone: the solver reports kInvalidProblemConfig for it and its trace is
        # written, but the bench reader has no problem to read back against.
        stone = dict(PROBLEM, problem_id="ko-on-stone", history_origin="kKoOnlyWithoutHistory", initial_ko_point="cb")
        summary = dict(SUMMARY, problem_id="ko-on-stone", best_status="kUnknown", evidence_level="kUnresolved",
                       stop_reason="kInvalidProblemConfig")
        record = root_settled_trace(PROBLEM, problem_id="ko-on-stone", stop_reason="kInvalidProblemConfig",
                                    best_status="kUnknown", evidence_level="kUnresolved", resolved_polarity=None,
                                    error_detail={"field": "initial_ko_point", "reason": "on a stone",
                                                  "query_id": None, "actual_rules": None})
        self.problems = self.write("problems.jsonl", bc.dump_json_line(PROBLEM) + bc.dump_json_line(stone))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(SUMMARY) + bc.dump_json_line(summary))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)) + bc.dump_json_line(record))
        code, text = self.run_tool()
        self.assertEqual(code, 0, text)
        self.assertIn("1 read back with their problem; 1 held to the schema only", text)
        self.assertIn("(ko-on-stone)", text)
        code, text = self.run_tool("--require-problem-readback")
        self.assertEqual(code, 1, text)
        self.assertIn("the bench reader cannot read the problem", text)

    def test_an_input_the_cli_would_not_have_taken_is_refused(self):
        self.problems = self.write("problems.jsonl", bc.dump_json_line(PROBLEM) + b'{"problem_id": "x"}\n')
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("problems.jsonl:2: $.sgf: required property is missing", text)

    # ---- the first review of T5.1 -----------------------------------------------------------------------------

    KO_ON_STONE = dict(PROBLEM, problem_id="ko-on-stone", history_origin="kKoOnlyWithoutHistory",
                       initial_ko_point="cb")  # the solver reports kInvalidProblemConfig; the bench reader cannot read it
    KO_ON_STONE_SUMMARY = dict(SUMMARY, problem_id="ko-on-stone", best_status="kUnknown",
                               evidence_level="kUnresolved", stop_reason="kInvalidProblemConfig")

    def ko_on_stone_trace(self, **overrides) -> dict:
        record = root_settled_trace(PROBLEM, problem_id="ko-on-stone", stop_reason="kInvalidProblemConfig",
                                    best_status="kUnknown", evidence_level="kUnresolved", resolved_polarity=None,
                                    error_detail={"field": "initial_ko_point", "reason": "on a stone",
                                                  "query_id": None, "actual_rules": None})
        record.update(overrides)
        return record

    def test_the_manifest_holds_where_the_problem_cannot_be_read(self):
        # P2-2: a problem the bench reader cannot read is read back without the problem, not without the
        # manifest: a trace under another manifest's identity is refused for it as for any other.
        self.problems = self.write("problems.jsonl", bc.dump_json_line(PROBLEM) + bc.dump_json_line(self.KO_ON_STONE))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(SUMMARY) + bc.dump_json_line(self.KO_ON_STONE_SUMMARY))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)) +
                                 bc.dump_json_line(self.ko_on_stone_trace()))
        code, text = self.run_tool()
        self.assertEqual(code, 0, text)
        self.assertIn("1 read back with their problem; 1 held to the schema only", text)
        for identity in ("0" * 64, "f" * 64):
            with self.subTest(identity=identity):
                self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)) +
                                         bc.dump_json_line(self.ko_on_stone_trace(manifest_sha256=identity)))
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertIn("trace ko-on-stone (line 2): manifest_sha256 differs from the loaded manifest", text)

    def test_the_frozen_conflict_policy_holds_where_the_problem_cannot_be_read(self):
        # P2-2: the policy the manifest freezes goes with it into that read-back. The strict probe orders the
        # estimate bc above the proven bb, the lenient probe the other way round: under
        # kSkipScoreKeyOnConflict the ranker skips the score key and a record that recommends bc is refused,
        # under kUseMean the leads are compared and the record stands.
        reversed_estimate = tc.ranked("bc", tc.ALIVE, "kEngineEstimated", lead=1.0, strict=3.0, lenient=-1.0)
        split = tc.achieved_record(tc.BEST_STATUS_PROBLEM, [reversed_estimate, tc.PROVEN_ZERO], proving="bb",
                                   manifest=tc.SKIP_CONFLICT_MANIFEST, tiebreak_optimization_completed=True)
        unreadable = dict(self.KO_ON_STONE, problem_id=split["problem_id"])
        summary = dict(SUMMARY, problem_id=split["problem_id"], best_status=tc.ALIVE, evidence_level="kEngineEstimated",
                       best_moves=["bc", "bb"], goal_proving_move="bb", status_goal_achieved=True,
                       tiebreak_optimization_completed=True, all_candidates_evaluated=True,
                       history_assumption="kVerifiedHistory", stop_reason="kSearchConverged")
        self.problems = self.write("problems.jsonl", bc.dump_json_line(unreadable))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(summary))
        for policy in ("kSkipScoreKeyOnConflict", "kUseMean"):
            with self.subTest(policy=policy):
                manifest = tc.manifest_with_policy(policy)
                split["manifest_sha256"] = manifest["manifest_sha256"]
                self.manifest = self.write("manifest.json", json.dumps(manifest).encode("utf-8"))
                self.traces = self.write("traces.jsonl", bc.dump_json_line(split))
                code, text = self.run_tool()
                if policy == "kSkipScoreKeyOnConflict":
                    self.assertEqual(code, 1, text)
                    self.assertIn("kEngineEstimated candidate bc precedes goal_proving_move bb without leading on "
                                  "sente or score lead", text)
                else:
                    self.assertEqual(code, 0, text)
                self.assertIn("0 read back with their problem; 1 held to the schema only", text)

    def test_a_trace_that_fails_its_schema_is_reported_not_read_and_the_rest_are_read(self):
        # P2-3: the semantic read-back goes by fields the schema guarantees. A line that fails the schema is
        # reported and skipped whole (it raised a KeyError before), the lines after it are still read, and
        # the exit is 1.
        second = dict(PROBLEM, problem_id="second")
        third = dict(PROBLEM, problem_id="third")
        summaries = [SUMMARY, dict(SUMMARY, problem_id="second"), dict(SUMMARY, problem_id="third")]
        self.problems = self.write("problems.jsonl", b"".join(bc.dump_json_line(p) for p in (PROBLEM, second, third)))
        self.summary = self.write("summary.jsonl", b"".join(bc.dump_json_line(s) for s in summaries))
        second_trace = root_settled_trace(second, problem_id="second")

        def missing(record: dict) -> dict:
            del record["query_diagnostics"]
            return record

        def wrong_type(record: dict) -> dict:
            record["query_diagnostics"] = "none"
            return record

        def candidate_no_object(record: dict) -> dict:
            record["unchecked_candidates"] = ["aa"]
            return record

        def extra_field(record: dict) -> dict:
            record["budget_stats"]["note"] = "the schema knows no such field"
            return record

        not_read = "2 read back with their problem; 1 not read back, their line failed the schema or is no JSON object (second)"
        for name, change, fragment in (
            ("a field that is missing", missing, "trace second (line 2): $.query_diagnostics: required property is missing"),
            ("a field of the wrong type", wrong_type, "trace second (line 2): $.query_diagnostics: expected array, got string"),
            ("a candidate that is no object", candidate_no_object,
             "trace second (line 2): $.unchecked_candidates[0]: expected object, got string"),
            ("a field the schema does not know", extra_field,
             "trace second (line 2): $.budget_stats.note: unexpected property (additionalProperties is false)"),
        ):
            with self.subTest(name=name):
                lines = [root_settled_trace(PROBLEM), change(copy.deepcopy(second_trace)),
                         root_settled_trace(third, problem_id="third")]
                self.traces = self.write("traces.jsonl", b"".join(bc.dump_json_line(record) for record in lines))
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertIn(fragment, text)
                self.assertIn("3 problems, 3 summaries, 3 traces; " + not_read, text)
        # A line that is no JSON object at all is reported the same way.
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)) + b"[1, 2]\n" +
                                 bc.dump_json_line(root_settled_trace(third, problem_id="third")))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("verify_eval_output: traces:2: each line must be a JSON object", text)
        self.assertIn(not_read, text)
        # A summary that fails its schema is reported and not mirrored; its trace is still read back.
        self.traces = self.write("traces.jsonl", b"".join(
            bc.dump_json_line(record) for record in (root_settled_trace(PROBLEM), second_trace,
                                                     root_settled_trace(third, problem_id="third"))))
        broken = dict(summaries[1], best_moves="aa")
        self.summary = self.write("summary.jsonl", bc.dump_json_line(summaries[0]) + bc.dump_json_line(broken) +
                                  bc.dump_json_line(summaries[2]))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("summary second (line 2): $.best_moves:", text)
        self.assertIn("3 traces; 3 read back with their problem", text)

    def test_the_count_of_read_backs_is_the_number_that_were_made(self):
        # P2-3: counted as they are made, not as the problems less the unreadable ones: lines that are not
        # there are not read back.
        second = dict(PROBLEM, problem_id="second")
        self.problems = self.write("problems.jsonl", bc.dump_json_line(PROBLEM) + bc.dump_json_line(second))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(SUMMARY) + bc.dump_json_line(dict(SUMMARY, problem_id="second")))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM)))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("traces: 1 lines for 2 problems", text)
        self.assertIn("2 problems, 2 summaries, 1 traces; 1 read back with their problem", text)
        self.traces.write_bytes(b"")
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("0 traces; 0 read back with their problem", text)
        # The unreadable one first, and nothing after it: nothing was read back with a problem.
        self.problems = self.write("problems.jsonl", bc.dump_json_line(self.KO_ON_STONE))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(self.KO_ON_STONE_SUMMARY))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(self.ko_on_stone_trace()))
        code, text = self.run_tool()
        self.assertEqual(code, 0, text)
        self.assertIn("0 read back with their problem; 1 held to the schema only", text)

    def test_a_manifest_that_cannot_be_trusted_is_reported_and_read_from_no_further(self):
        # P2-3: an invalid manifest is a reported violation, in each way it can be invalid; nothing is read
        # from its fields, and the records are still checked.
        for data, fragment in (
            (b"[1, 2]\n", "manifest.json: the manifest must be a JSON object, not [1, 2]"),
            (b'{"engine": 5, "solver_config": [1]}\n', "manifest: "),
            (b'{"engine": {}}\n', "manifest: "),
            (b"not json\n", "manifest.json: the manifest cannot be read as JSON"),
        ):
            with self.subTest(data=data):
                self.manifest = self.write("manifest.json", data)
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertIn(fragment, text)
                self.assertNotIn("Traceback", text)

    # ---- the second review of T5.1 -----------------------------------------------------------------------------

    def test_a_manifest_that_is_given_must_be_a_manifest(self):
        # R2-2: the manifest is optional; given, it must be one. JSON null (read as None) and an empty word
        # used to pass for an omitted option, and the identity of every trace went uncompared.
        self.traces = self.write("traces.jsonl", bc.dump_json_line(root_settled_trace(PROBLEM, manifest_sha256="0" * 64)))
        code, text = self.run_tool()
        self.assertEqual(code, 1, text)
        self.assertIn("manifest_sha256 differs from the loaded manifest", text)
        for data, fragment in (
            (b"null\n", "manifest.json: the manifest must be a JSON object, not null"),
            (b"[]\n", "manifest.json: the manifest must be a JSON object, not []"),
            (b'"a string"\n', "manifest.json: the manifest must be a JSON object"),
            (b"7\n", "manifest.json: the manifest must be a JSON object, not 7"),
            (b"true\n", "manifest.json: the manifest must be a JSON object, not true"),
            (b"{}\n", "verify_eval_output: manifest: "),
            (b"not json\n", "manifest.json: the manifest cannot be read as JSON"),
        ):
            with self.subTest(data=data):
                self.manifest = self.write("manifest.json", data)
                code, text = self.run_tool()
                self.assertEqual(code, 1, text)
                self.assertIn(fragment, text)
        for name, path in (("empty", ""), ("a blank", " "), ("not there", "no-such-manifest.json")):
            with self.subTest(name=name):
                code, text = self.run_with(**{"--manifest": path})
                self.assertEqual(code, 1, text)
                self.assertNotIn("Traceback", text)
                if name == "empty":
                    self.assertIn("verify_eval_output: --manifest: the path is empty", text)
                else:
                    self.assertIn("cannot be read as JSON", text)
        # The option left out is the one way to have no manifest: the trace is held to its schema then.
        code, text = self.run_with(**{"--manifest": None})
        self.assertEqual(code, 0, text)
        self.assertIn("1 problems, 1 summaries, 1 traces; 1 read back with their problem", text)

    def test_traces_given_as_an_empty_path_or_a_strict_read_back_without_traces_are_refused(self):
        # R2-3: an option given is answered for what it names. An empty --traces path used to pass for no
        # traces (exit 0, nothing read back), and the strict mode without traces read nothing back at all.
        code, text = self.run_with(**{"--traces": ""})
        self.assertEqual(code, 1, text)
        self.assertIn("verify_eval_output: --traces: the path is empty", text)
        for traces in (None, ""):
            with self.subTest(strict=True, traces=traces):
                code, text = self.run_with(strict=True, **{"--traces": traces})
                self.assertEqual(code, 1, text)
                wanted = "--traces: the path is empty" if traces == "" else "--require-problem-readback needs --traces"
                self.assertIn("verify_eval_output: " + wanted, text)
        # The legal forms: no --traces is the summary alone, and strict with traces is strict.
        code, text = self.run_with(**{"--traces": None})
        self.assertEqual(code, 0, text)
        self.assertIn("1 problems, 1 summaries, 0 traces", text)
        code, text = self.run_with(strict=True)
        self.assertEqual(code, 0, text)
        self.assertIn("1 traces; 1 read back with their problem", text)
        code, text = self.run_with(strict=True, **{"--traces": str(self.tmp / "no-such-traces.jsonl")})
        self.assertEqual(code, 1, text)
    def test_r4_equal_probe_raw_handoff_binding(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R4"
        if not (bundle / "inputs_t8_1_r4.jsonl").is_file():
            self.skipTest("role A T8.1 R4 handoff bundle not present in this checkout")
        def load_jsonl(name):
            return [json.loads(line) for line in (bundle / name).read_text(encoding="utf-8").splitlines() if line.strip()]
        problem = next(r for r in load_jsonl("inputs_t8_1_r4.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        trace = next(r for r in load_jsonl("traces_t8_1_r4_supplemental.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        handoff = next(r for r in load_jsonl("handoff_evidence_r4.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        summary = {key: trace[key] for key in vo.MIRRORED}
        summary["best_moves"] = [c["move"] for c in trace["best_moves"]]
        self.problems = self.write("problems.jsonl", bc.dump_json_line(problem))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(summary))
        raw_path = self.write("handoff.jsonl", bc.dump_json_line(handoff))
        self.manifest = None

        def run_with_raw(record):
            self.traces = self.write("traces.jsonl", bc.dump_json_line(record))
            return self.run_with(strict=True, **{"--manifest": None, "--handoff-evidence": str(raw_path)})

        code, text = run_with_raw(trace)
        self.assertEqual(code, 0, text)
        for value in (400, None):
            forged = copy.deepcopy(trace)
            forged["best_moves"][0]["visits_equal"] = value
            code, text = run_with_raw(forged)
            self.assertEqual(code, 1, text)
    def test_empty_or_unrelated_raw_handoff_is_rejected(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R4"
        if not (bundle / "inputs_t8_1_r4.jsonl").is_file():
            self.skipTest("role A T8.1 R4 handoff bundle not present in this checkout")
        def load_jsonl(name):
            return [json.loads(line) for line in (bundle / name).read_text(encoding="utf-8").splitlines() if line.strip()]
        problem = next(r for r in load_jsonl("inputs_t8_1_r4.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        trace = next(r for r in load_jsonl("traces_t8_1_r4_supplemental.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        handoff = next(r for r in load_jsonl("handoff_evidence_r4.jsonl") if r["problem_id"] == "f5-ko-ok-007")
        summary = {key: trace[key] for key in vo.MIRRORED}
        summary["best_moves"] = [c["move"] for c in trace["best_moves"]]
        self.problems = self.write("problems.jsonl", bc.dump_json_line(problem))
        self.summary = self.write("summary.jsonl", bc.dump_json_line(summary))
        self.traces = self.write("traces.jsonl", bc.dump_json_line(trace))
        empty = self.write("empty.jsonl", b"")
        unrelated = self.write("unrelated.jsonl", bc.dump_json_line(dict(handoff, problem_id="other")))
        code, text = self.run_with(strict=True, **{"--manifest": None})
        self.assertEqual(code, 0, text)
        for raw_path in ("", empty, unrelated):
            with self.subTest(raw_path=raw_path):
                code, text = self.run_with(strict=True, **{
                    "--manifest": None,
                    "--handoff-evidence": str(raw_path),
                })
                self.assertEqual(code, 1, text)


if __name__ == "__main__":
    unittest.main()
