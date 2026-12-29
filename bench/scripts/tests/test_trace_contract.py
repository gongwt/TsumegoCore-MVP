"""TrajectoryRecord schema and read-back fixtures (T0.3 acceptance file).

The sample record combines the three features named in task.md T0.3: a history sub-query (kGameHistory
pre_moves prefix on every query path), an out-of-zone unchecked move with its final reason, and
dual-probe ROI scores (strict / lenient / lead) on the ranked candidate.
"""
import copy
import json
import pathlib
import re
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


SETUP_PROBLEM = {
    "problem_id": "setup-sample-001",
    "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[bb][cb][bc][db]AW[cc])",
    "history_origin": "kSetupPosition",
    "target_coord": "bb",
    "target_zone": ["bb", "cb", "bc", "db", "ab", "ca", "dc", "bd"],
}
KO_ONLY_PROBLEM = dict(SETUP_PROBLEM, problem_id="ko-only-sample-001", history_origin="kKoOnlyWithoutHistory",
                       initial_ko_point="ss")
STOP_REASONS = ("kRuleTerminated", "kSearchConverged", "kBudgetExhausted", "kTimeout", "kCancelled",
                "kFramingUnsupported", "kEngineError", "kIncompleteHistory", "kInvalidHistory",
                "kAmbiguousGoal", "kInvalidProblemConfig")


def fault(field: str, reason: str) -> dict:
    """An `error_detail` as the exporter writes it."""
    return {"field": field, "reason": reason, "query_id": None, "actual_rules": None}


# The solver's own words for the ways a solve ends around its history (seventh review of T4.5).
REPLAY_FAULT = fault("pre_moves", "Replayed pre_moves stone layout does not match problem.initial_board.")
FRAMING_FAULT = fault("framing_config", "ko_swing_alpha must be finite in [1.0, 100.0].")
POLARITY_FAULT = fault("polarity", "Explicit polarity contradicts target defender_color and problem to_play.")
GOAL_FAULT = fault("polarity", "Cannot identify a unique enclosed target group on the board without target_coord.")
KO_FAULT = fault("history_origin", "kKoOnlyWithoutHistory lacks full PSK pre-move history under chinese-ogs.")

# The same position as PROBLEM, stated with a ko point alone: its solve ends before any query with the
# conclusion open.
KO_POINT_PROBLEM = dict(({key: value for key, value in PROBLEM.items()
                          if key not in ("history_base_board", "pre_moves")}),
                         history_origin="kKoOnlyWithoutHistory", initial_ko_point="ss")


def problem_of(stop_reason: str) -> dict:
    """The problem whose solve ends with this stop reason: the conclusion stays open over a ko point alone."""
    return KO_POINT_PROBLEM if stop_reason == "kIncompleteHistory" else PROBLEM


def history_fields(stop_reason: str) -> dict:
    """The history fields the solver writes next to a stop reason: the history is verified unless the
    replay failed, a configuration failure names the check that failed, and a ko point alone leaves the
    conclusion open."""
    if stop_reason == "kInvalidHistory":
        return {"history_assumption": "kFreshSetup", "error_detail": REPLAY_FAULT}
    if stop_reason == "kInvalidProblemConfig":
        return {"history_assumption": "kVerifiedHistory", "error_detail": POLARITY_FAULT}
    if stop_reason == "kIncompleteHistory":
        return {"history_assumption": "kIncompleteKoOnly", "error_detail": KO_FAULT}
    return {"history_assumption": "kVerifiedHistory"}


def read_back(problem, assumption, stop, *, queries=(), entered=False, detail=None, drop_detail=False,
              **record_options) -> list[str]:
    """The read-back's errors for a report with these history fields: nothing was selected, and only the
    query records given were made. Without `detail` the report's `error_detail` is null."""
    record = tf.make_trajectory_record(
        problem, resolved_polarity=None, stop_reason=stop, history_assumption=assumption,
        best=[], unresolved=[], unchecked=[], entered_move_selection=entered, queries=list(queries),
        target_zone=list(problem["target_zone"]), target_chains=["bb", "bc", "cb", "db"],
        error_detail=detail, **record_options)
    if drop_detail:
        del record["error_detail"]
    return bc.verify_trajectory_record(record, problem=problem)


class HistoryContractTest(unittest.TestCase):
    """`history_assumption` against the problem's `history_origin`, the stop reason and how far the solve got:
    the three history origins of the design document, reported as the solver reports them."""

    NOT_EXPORTED = "must not be exported with history_assumption="
    NO_QUERY = "requires no query_diagnostics"
    NOT_ENTERED = "requires entered_move_selection=false"
    NAMES_FAULT = "requires error_detail naming the fault"

    def assert_accepted(self, problem, assumption, stop, **options):
        with self.subTest(origin=problem["history_origin"], assumption=assumption, stop=stop):
            # The status a rule-terminated report must name is the fourth review's table, not the history's.
            table = "entered_move_selection=false with stop_reason=kRuleTerminated requires"
            self.assertEqual([error for error in read_back(problem, assumption, stop, **options)
                              if not error.startswith(table)], [])

    def assert_refused_because(self, problem, assumption, stop, reason, **options):
        with self.subTest(origin=problem["history_origin"], assumption=assumption, stop=stop, reason=reason):
            errors = read_back(problem, assumption, stop, **options)
            self.assertTrue(any(reason in error for error in errors), errors)

    def test_a_setup_position_always_assumes_a_fresh_setup(self):
        for stop in STOP_REASONS:
            if stop in ("kInvalidHistory", "kIncompleteHistory"):
                # There are no pre_moves to replay, and the conclusion is not open over a ko point.
                self.assert_refused_because(SETUP_PROBLEM, "kFreshSetup", stop, "must not be exported with stop_reason=" + stop)
                continue
            self.assert_accepted(SETUP_PROBLEM, "kFreshSetup", stop)
            for foreign in ("kVerifiedHistory", "kIncompleteKoOnly"):
                self.assert_refused_because(SETUP_PROBLEM, foreign, stop, self.NOT_EXPORTED + foreign)

    def test_a_game_history_is_verified_unless_the_replay_failed(self):
        # A failed replay leaves nothing verified, so kInvalidHistory goes with the default kFreshSetup alone.
        # kIncompleteKoOnly is the assumption of a problem without history, kIncompleteHistory its stop. A
        # configuration failure is the one other exit that may keep the default, as an early failure.
        for stop in STOP_REASONS:
            detail = POLARITY_FAULT if stop == "kInvalidProblemConfig" else None
            if stop == "kInvalidHistory":
                self.assert_refused_because(PROBLEM, "kVerifiedHistory", stop,
                                            self.NOT_EXPORTED + "kVerifiedHistory", detail=REPLAY_FAULT)
            elif stop == "kIncompleteHistory":
                self.assert_refused_because(PROBLEM, "kVerifiedHistory", stop,
                                            "must not be exported with stop_reason=kIncompleteHistory")
            else:
                self.assert_accepted(PROBLEM, "kVerifiedHistory", stop, detail=detail)
                if stop == "kInvalidProblemConfig":
                    self.assert_refused_because(PROBLEM, "kFreshSetup", stop, self.NAMES_FAULT)
                else:
                    self.assert_refused_because(PROBLEM, "kFreshSetup", stop, self.NOT_EXPORTED + "kFreshSetup")
            self.assert_refused_because(PROBLEM, "kIncompleteKoOnly", stop,
                                        self.NOT_EXPORTED + "kIncompleteKoOnly", detail=detail)

    def test_the_default_of_an_unverified_history_belongs_to_an_early_failure(self):
        # Seventh review: a report that has queried or selected moves has read its history, whatever its stop
        # reason says. The default kFreshSetup is for an early failure that names its fault, and for nothing else.
        real = ((PROBLEM, "kInvalidHistory", REPLAY_FAULT),          # the replay failed
                (PROBLEM, "kInvalidProblemConfig", POLARITY_FAULT),  # a failed replay and a polarity conflict
                (PROBLEM, "kInvalidProblemConfig", FRAMING_FAULT),   # a check that runs before the history
                (KO_ONLY_PROBLEM, "kInvalidProblemConfig", FRAMING_FAULT))
        for problem, stop, detail in real:
            path = PRE_MOVES if problem["history_origin"] == "kGameHistory" else []
            query = tf.query("q_root", "root_probe", "strict", history_path=path)
            self.assert_accepted(problem, "kFreshSetup", stop, detail=detail)
            self.assert_refused_because(problem, "kFreshSetup", stop, self.NO_QUERY, detail=detail, queries=[query])
            self.assert_refused_because(problem, "kFreshSetup", stop, self.NOT_ENTERED, detail=detail, entered=True)
            self.assert_refused_because(problem, "kFreshSetup", stop, self.NAMES_FAULT)
            self.assert_refused_because(problem, "kFreshSetup", stop, self.NAMES_FAULT, drop_detail=True)
            for broken in ({"field": "pre_moves"}, fault("pre_moves", ""), fault("", "replayed"), "pre_moves", []):
                self.assert_refused_because(problem, "kFreshSetup", stop, self.NAMES_FAULT, detail=broken)

    def test_a_configuration_check_that_runs_before_the_history_forbids_a_verified_one(self):
        # The solver validates the budget, the framing configuration and the acceptable statuses before it
        # reads the history: a report that ended there knows nothing about the history, whichever way the
        # problem states it.
        for field in ("budget", "framing_config", "acceptable_statuses"):
            detail = fault(field, "out of range")
            self.assert_accepted(PROBLEM, "kFreshSetup", "kInvalidProblemConfig", detail=detail)
            self.assert_refused_because(PROBLEM, "kVerifiedHistory", "kInvalidProblemConfig",
                                        self.NOT_EXPORTED + "kVerifiedHistory", detail=detail)
            self.assert_accepted(KO_ONLY_PROBLEM, "kFreshSetup", "kInvalidProblemConfig", detail=detail)
            self.assert_refused_because(KO_ONLY_PROBLEM, "kIncompleteKoOnly", "kInvalidProblemConfig",
                                        self.NOT_EXPORTED + "kIncompleteKoOnly", detail=detail)
        # Later checks come with the history the problem states, and a failed replay can end on the same
        # one: the field does not tell the two reports apart, so both stay legal.
        for field in ("polarity", "root_candidates", "tier1"):
            detail = fault(field, "failed")
            self.assert_accepted(PROBLEM, "kVerifiedHistory", "kInvalidProblemConfig", detail=detail)
            self.assert_accepted(PROBLEM, "kFreshSetup", "kInvalidProblemConfig", detail=detail)
            self.assert_accepted(KO_ONLY_PROBLEM, "kIncompleteKoOnly", "kInvalidProblemConfig", detail=detail)
        # Without the check named, no assumption can be told from a check that ran first.
        for problem, assumption in ((PROBLEM, "kVerifiedHistory"), (KO_ONLY_PROBLEM, "kIncompleteKoOnly")):
            self.assert_refused_because(problem, assumption, "kInvalidProblemConfig", self.NAMES_FAULT)
            self.assert_refused_because(problem, assumption, "kInvalidProblemConfig", self.NAMES_FAULT,
                                        drop_detail=True)

    def test_the_four_exports_of_the_seventh_review_stay_legal(self):
        # Real solves and real exports: two configuration failures with one field and different histories,
        # and the two other ways a problem that only knows its ko point ends.
        for problem, assumption, stop, detail in (
                (PROBLEM, "kVerifiedHistory", "kInvalidProblemConfig", POLARITY_FAULT),  # verified, then a polarity conflict
                (PROBLEM, "kFreshSetup", "kInvalidProblemConfig", POLARITY_FAULT),       # replay failed and a polarity conflict
                (KO_ONLY_PROBLEM, "kIncompleteKoOnly", "kAmbiguousGoal", GOAL_FAULT),    # ko point only, ambiguous goal
                (KO_ONLY_PROBLEM, "kFreshSetup", "kInvalidProblemConfig", FRAMING_FAULT)):  # ko point only, framing configuration
            self.assert_accepted(problem, assumption, stop, detail=detail)

    KO_EXITS = (("kIncompleteHistory", None), ("kAmbiguousGoal", GOAL_FAULT), ("kInvalidProblemConfig", POLARITY_FAULT))

    def test_a_ko_point_alone_ends_its_solve_before_any_query(self):
        # Eighth review: the solver returns such a problem at its first look, so its report ends with the open
        # conclusion or with what outranks it (a goal it cannot resolve, a configuration error), has not
        # entered move selection, has queried nothing and recommends nothing. Only the configuration error
        # may keep the default, as the early failure it is.
        for stop in STOP_REASONS:
            detail = next((fault_of for exit_stop, fault_of in self.KO_EXITS if exit_stop == stop), None)
            if any(exit_stop == stop for exit_stop, _ in self.KO_EXITS):
                self.assert_accepted(KO_ONLY_PROBLEM, "kIncompleteKoOnly", stop, detail=detail)
            else:
                self.assert_refused_because(KO_ONLY_PROBLEM, "kIncompleteKoOnly", stop,
                                            "must not be exported with stop_reason=" + stop)
            self.assert_refused_because(KO_ONLY_PROBLEM, "kVerifiedHistory", stop,
                                        self.NOT_EXPORTED + "kVerifiedHistory")
            if stop != "kInvalidProblemConfig":
                self.assert_refused_because(KO_ONLY_PROBLEM, "kFreshSetup", stop, self.NOT_EXPORTED + "kFreshSetup")
        self.assert_refused_because(KO_ONLY_PROBLEM, "kFreshSetup", "kInvalidProblemConfig", self.NAMES_FAULT)
        self.assert_refused_because(KO_ONLY_PROBLEM, "kFreshSetup", "kInvalidProblemConfig", self.NO_QUERY,
                                    detail=FRAMING_FAULT, queries=[tf.query("q_root", "root_probe", "strict")])
        self.assert_refused_because(KO_ONLY_PROBLEM, "kIncompleteKoOnly", "kIncompleteHistory", self.NO_QUERY,
                                    detail=KO_FAULT, queries=[tf.query("q_root", "root_probe", "strict")])
        self.assert_refused_because(KO_ONLY_PROBLEM, "kIncompleteKoOnly", "kIncompleteHistory", self.NOT_ENTERED,
                                    detail=KO_FAULT, entered=True)

    def test_the_six_counterexamples_of_the_eighth_review(self):
        # On real exports: a stop reason that needs what the problem does not state, a rule-proven status on
        # a ko point alone, and two queries on a solve that returns before any query.
        self.assert_refused_because(SETUP_PROBLEM, "kFreshSetup", "kInvalidHistory",
                                    "must not be exported with stop_reason=kInvalidHistory", detail=GOAL_FAULT)
        solved = round_trip(sample_record())
        solved["stop_reason"] = "kIncompleteHistory"
        self.assertIn("kGameHistory problem must not be exported with stop_reason=kIncompleteHistory", violations(solved))

        def ko_report(**options):
            options.setdefault("queries", [])
            record = tf.make_trajectory_record(
                KO_ONLY_PROBLEM, resolved_polarity=None, history_assumption="kIncompleteKoOnly",
                best=[], unresolved=[], unchecked=[], entered_move_selection=False,
                target_zone=list(KO_ONLY_PROBLEM["target_zone"]), target_chains=["bb", "bc", "cb", "db"],
                error_detail=KO_FAULT, **options)
            return round_trip(record)

        for stop, status, evidence in (("kSearchConverged", "kUnknown", "kUnresolved"),
                                       ("kInvalidHistory", "kUnknown", "kUnresolved"),
                                       ("kRuleTerminated", "kUnconditionalAlive", "kRuleProven")):
            with self.subTest(stop=stop, status=status, evidence=evidence):
                record = ko_report(stop_reason=stop)
                record["best_status"], record["evidence_level"] = status, evidence
                self.assertIn(f"kKoOnlyWithoutHistory problem must not be exported with stop_reason={stop}",
                              violations(record, KO_ONLY_PROBLEM))
                if stop == "kRuleTerminated":
                    for name, wanted in (("best_status", "kUnknown"), ("evidence_level", "kUnresolved")):
                        self.assertIn(f"kKoOnlyWithoutHistory problem requires {name}={wanted}",
                                      violations(record, KO_ONLY_PROBLEM))
        record = ko_report(stop_reason="kIncompleteHistory", queries=[
            tf.query("q_strict", "root_probe", "strict"), tf.query("q_lenient", "root_probe", "lenient")])
        self.assertEqual(record["budget_stats"]["root_probe_queries"], 2)  # the budget was synced, as in the counterexample
        self.assertIn("kKoOnlyWithoutHistory problem requires no query_diagnostics", violations(record, KO_ONLY_PROBLEM))

    def test_a_verified_history_needs_the_pre_moves_on_every_query_path(self):
        for stop in ("kSearchConverged", "kInvalidProblemConfig", "kAmbiguousGoal"):
            detail = POLARITY_FAULT if stop == "kInvalidProblemConfig" else None
            for path in (PRE_MOVES, PRE_MOVES + [["B", "ba"]]):
                self.assert_accepted(PROBLEM, "kVerifiedHistory", stop, detail=detail,
                                     queries=[tf.query("q_root", "root_probe", "strict", history_path=path)])
            for path in ([], PRE_MOVES[1:], PRE_MOVES[:1]):
                self.assert_refused_because(PROBLEM, "kVerifiedHistory", stop, "does not start with the problem's pre_moves",
                                            detail=detail,
                                            queries=[tf.query("q_root", "root_probe", "strict", history_path=path)])

    def test_a_history_frame_conflict_needs_a_verified_history(self):
        # The framed probes could not replay the pre_moves, so the history itself was verified.
        conflict = "kHistoryFrameConflict requires history_assumption=kVerifiedHistory"
        self.assert_accepted(PROBLEM, "kVerifiedHistory", "kFramingUnsupported", framing_error="kHistoryFrameConflict")
        for problem, assumption in ((PROBLEM, "kFreshSetup"), (PROBLEM, "kIncompleteKoOnly"),
                                    (SETUP_PROBLEM, "kFreshSetup"), (KO_ONLY_PROBLEM, "kIncompleteKoOnly")):
            self.assert_refused_because(problem, assumption, "kFramingUnsupported", conflict,
                                        framing_error="kHistoryFrameConflict")

    def test_a_report_that_queried_cannot_fall_back_to_the_default(self):
        # Seventh review: a new stop reason and the default assumption dropped the prefix check from a report
        # that had entered move selection and kept its queries. Such a report has read its history.
        solved = round_trip(sample_record())
        self.assertEqual(violations(solved), [])
        changes = (
            {"stop_reason": "kInvalidProblemConfig", "history_assumption": "kFreshSetup"},
            {"stop_reason": "kInvalidProblemConfig", "history_assumption": "kFreshSetup", "error_detail": POLARITY_FAULT},
            {"stop_reason": "kInvalidHistory", "history_assumption": "kFreshSetup", "error_detail": REPLAY_FAULT},
            {"stop_reason": "kInvalidProblemConfig", "history_assumption": "kFreshSetup",
             "entered_move_selection": False, "error_detail": FRAMING_FAULT},
        )
        for change in changes:
            with self.subTest(change=change):
                forged = copy.deepcopy(solved)
                forged.update(change)
                forged["query_diagnostics"][0]["history_path"] = []
                self.assertIn("history_assumption=kFreshSetup on a kGameHistory problem requires no query_diagnostics",
                              violations(forged))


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

    def test_estimated_candidate_visits_must_clear_gate_and_match_query_evidence(self):
        for field, value in (("visits_strict", 0), ("visits_lenient", 1), ("visits_strict", 799)):
            with self.subTest(field=field, value=value):
                record = sample_record()
                if field == "visits_strict" and value == 799:
                    query = record["query_diagnostics"][2]
                    query["stage"] = "focus_refill"
                    query["history_path"] = PRE_MOVES + [["B", "ba"]]
                    query["query_id"] = "g2_refill_strict_m19_r3" + bc._expected_query_binding_suffix(
                        query["max_visits_requested"], query["history_path"])
                    record["budget_stats"]["tier2_queries"] -= 1
                    record["budget_stats"]["focus_and_refill_queries"] += 1
                record["best_moves"][0][field] = value
                self.assert_violated(record, field)

    def test_tier2_branch_must_match_first_move_budget_and_original_board(self):
        record = sample_record()
        record["tier2_branches"][0]["root_candidate"] = "ab"
        self.assert_violated(record, "first move")

        record = sample_record()
        record["tier2_branches"][0]["reached_plies"] = 5
        self.assert_violated(record, "tier2_max_plies")

        record = sample_record()
        branch = record["tier2_branches"][0]
        branch["line"].append(["B", "ba"])
        branch["reached_plies"] = 2
        self.assert_violated(record, "occupied")

    def test_query_history_and_candidate_pv_replay_on_original_board(self):
        record = sample_record()
        record["query_diagnostics"][2]["history_path"].append(["B", "ba"])
        self.assert_violated(record, "occupied")

        record = sample_record()
        record["best_moves"][0]["pv"] = ["ba", "ab", "ba"]
        self.assert_violated(record, "occupied")

    def test_explicit_target_zone_and_anchor_chain_are_bound_to_input(self):
        record = sample_record()
        record["target_zone"].append("ss")
        self.assert_violated(record, "target_zone differs")

        record = sample_record()
        record["target_chains"] = ["bb"]
        self.assert_violated(record, "target_chains differs")

    def test_equal_minimum_and_insufficient_branch_allow_independent_proof_and_unresolved(self):
        record = sample_record()
        record["best_moves"][0]["evidence_level"] = "kRuleProven"
        record["best_moves"][0]["proof_or_probe_source"] = "benson_original_board"
        record["evidence_level"] = "kRuleProven"
        record["best_moves"][0]["visits_equal"] = 0
        record["tier2_branches"][0]["branch_stop_reason"] = "kInsufficientEvidence"
        self.assertEqual(violations(record), [])

        record = sample_record()
        record["unresolved_moves"][0]["visits_equal"] = 0
        self.assertEqual(violations(record), [])

    def test_pre_move_swap_changes_the_input_hash(self):
        swapped = copy.deepcopy(PROBLEM)
        swapped["pre_moves"] = [PRE_MOVES[1], PRE_MOVES[0]]
        with self.assertRaises(bc.DataError):
            bc.input_sha256(swapped)  # colors no longer start with the base side to move


# Query modes for the goal_proving_move relation: the sample problem is kFindBestStatus with the optimization on.
BEST_STATUS_PROBLEM = dict(PROBLEM, problem_id="best-status-sample-001")
NO_OPTIMIZATION_PROBLEM = dict(BEST_STATUS_PROBLEM, optimize_sente_and_score=False)
SATISFYING_PROBLEM = dict(PROBLEM, problem_id="satisfying-sample-001", objective_mode="kFindSatisfyingMove",
                          acceptable_statuses=["kUnconditionalAlive", "kSeki"])
KILL_PROBLEM = dict(BEST_STATUS_PROBLEM, problem_id="kill-sample-001", polarity="kKill")
ALIVE = "kUnconditionalAlive"


def manifest_with_policy(policy: str) -> dict:
    """A pre_blind manifest whose solver_config freezes the ROI tie-break conflict ``policy``."""
    manifest = tf.sample_manifest(with_solver_config=True)
    manifest["solver_config"]["roi_tiebreak_conflict_policy"] = policy
    manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
    return manifest


SKIP_CONFLICT_MANIFEST = manifest_with_policy("kSkipScoreKeyOnConflict")
MEAN_CONFLICT_MANIFEST = manifest_with_policy("kUseMean")


AS_LEAD = object()  # ranked(): no probe score was given for this candidate, so it defaults to the lead


def ranked(
    move: str, status: str, evidence_level: str, *, sente: bool | None = True, lead: float | None = 0.0,
    strict: float | None | object = AS_LEAD, lenient: float | None | object = AS_LEAD,
    satisfying: bool | None = None, missing_reason: str | None = None,
) -> dict:
    """A classified candidate of one status tier with its optimization metrics (None = value missing).

    Both probe scores default to the lead; pass None for a probe score the candidate is missing.
    ``satisfying`` defaults to what the ranker derives for kLive.
    """
    return tf.candidate(
        move, status, evidence_level,
        satisfies_target=(status == ALIVE) if satisfying is None else satisfying,
        source="benson_original_board" if evidence_level == "kRuleProven" else "strict+lenient",
        is_sente_solver=sente, roi_strict=lead if strict is AS_LEAD else strict,
        roi_lenient=lead if lenient is AS_LEAD else lenient, roi_lead=lead,
        missing_metric_reason=missing_reason)


PROVEN_ZERO = ranked("bb", ALIVE, "kRuleProven", lead=0.0)
ESTIMATED_ONE = ranked("bc", ALIVE, "kEngineEstimated", lead=1.0)


def achieved_record(
    problem: dict, best: list[dict], *, proving: str = "", polarity: str | None = "auto",
    manifest: dict | None = MANIFEST, **flags,
) -> dict:
    """A round-tripped record whose goal is achieved over the given ranked candidates.

    ``polarity`` defaults to the problem's; pass None for a record that leaves it unresolved.
    """
    return round_trip(tf.make_trajectory_record(
        problem, resolved_polarity=problem.get("polarity", "kLive") if polarity == "auto" else polarity,
        stop_reason="kSearchConverged", history_assumption="kVerifiedHistory",
        best=best, unresolved=[], unchecked=[],
        queries=[tf.query("q_strict", "root_probe", "strict", history_path=PRE_MOVES)],
        target_zone=list(PROBLEM["target_zone"]), target_chains=["bb", "bc", "cb", "db"],
        status_goal_achieved=True, goal_proving_move=proving,
        manifest_sha256=manifest["manifest_sha256"] if manifest else "0" * 64, **flags))


# What RankCandidates returns for these candidates, in F5 order: name -> problem, best_moves, proving move
# ("" = best_moves[0]), tiebreak_optimization_completed, root_optimality_confirmed.
RANKER_OUTPUTS = {
    "s4": (BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], "bb", True, False),
    "s4_on_sente": (BEST_STATUS_PROBLEM, [ranked("bc", ALIVE, "kEngineEstimated", lead=0.0),
                                          ranked("bb", ALIVE, "kRuleProven", sente=False, lead=2.0)], "bb", True, False),
    "s4_sente_key_skipped": (BEST_STATUS_PROBLEM, [ranked("bc", ALIVE, "kEngineEstimated", sente=False, lead=1.0),
                                                   ranked("ca", ALIVE, "kEngineEstimated", sente=None, lead=0.5),
                                                   PROVEN_ZERO], "bb", False, False),
    "s4_score_key_kept_in_its_subgroup": (
        BEST_STATUS_PROBLEM,
        [ESTIMATED_ONE, PROVEN_ZERO, ranked("ca", ALIVE, "kEngineEstimated", sente=False, lead=None)], "bb", True, False),
    "s1": (SATISFYING_PROBLEM, [PROVEN_ZERO, ESTIMATED_ONE], "", True, False),
    "s2a": (dict(SATISFYING_PROBLEM, optimize_sente_and_score=False), [PROVEN_ZERO, ESTIMATED_ONE], "", False, True),
    "kill": (KILL_PROBLEM, [ranked("bb", "kDead", "kRuleProven", satisfying=True),
                            ranked("bc", "kUnconditionalAlive", "kEngineEstimated", lead=5.0, satisfying=False)],
             "", True, False),
}


class ProvingMoveRelationTest(unittest.TestCase):
    """goal_proving_move against best_moves[0] per query mode: F4 strict definition, F5 rules 1 / 2 / 3a."""

    def read_back(self, record: dict, problem: dict | None, manifest: dict | None = MANIFEST) -> list[str]:
        # problem=None is the scoring path: the record is read without the problem it was produced from.
        errors = [str(e) for e in TRAJECTORY.validate(record)]
        return errors + bc.verify_trajectory_record(record, problem=problem, manifest=manifest,
                                                     allow_synthetic_rule_proof=True)

    def assert_accepted(self, record: dict, problem: dict | None = BEST_STATUS_PROBLEM,
                        manifest: dict | None = MANIFEST) -> None:
        self.assertEqual(self.read_back(record, problem, manifest), [])

    def assert_rejected(self, record: dict, *fragments: str, problem: dict | None = BEST_STATUS_PROBLEM,
                        manifest: dict | None = MANIFEST) -> None:
        errors = self.read_back(record, problem, manifest)
        self.assertTrue(errors, "expected a violation")
        for fragment in fragments:
            self.assertIn(fragment, "\n".join(errors))

    def test_the_ranker_outputs_are_accepted(self):
        # T4.5 review P2-1: the design's S4 output was rejected as "must equal best_moves[0].move".
        for name in RANKER_OUTPUTS:
            with self.subTest(case=name):
                problem, best, proving, tiebreak, root_optimal = RANKER_OUTPUTS[name]
                record = achieved_record(problem, best, proving=proving, tiebreak_optimization_completed=tiebreak,
                                         root_optimality_confirmed=root_optimal)
                self.assert_accepted(record, problem)
                self.assert_accepted(record, None)  # the scoring path reads the record without its problem

    def test_an_estimate_only_recommendation_proves_nothing(self):
        # S8 (F5 rule 2 without a rule proof): the ranker recommends the sente estimate and proves nothing, so
        # evidence_level mirrors that estimate and the proving move stays empty.
        sente_estimate = ranked("bc", ALIVE, "kEngineEstimated", lead=1.0)
        gote_estimate = ranked("bb", ALIVE, "kEngineEstimated", sente=False, lead=0.0)
        record = round_trip(tf.make_trajectory_record(
            BEST_STATUS_PROBLEM, resolved_polarity="kLive", stop_reason="kSearchConverged",
            history_assumption="kVerifiedHistory", best=[sente_estimate, gote_estimate], unresolved=[], unchecked=[],
            queries=[tf.query("q_strict", "root_probe", "strict", history_path=PRE_MOVES)],
            target_zone=list(PROBLEM["target_zone"]), target_chains=["bb", "bc", "cb", "db"],
            tiebreak_optimization_completed=True, manifest_sha256=MANIFEST_SHA))
        self.assertEqual((record["status_goal_achieved"], record["goal_proving_move"], record["evidence_level"]),
                         (False, None, "kEngineEstimated"))
        self.assert_accepted(record)
        self.assert_accepted(record, None)

    def test_estimate_without_a_leading_key_cannot_head_the_proven_move(self):
        # Same status, sente and score: the evidence key keeps the proven move first.
        for sente in (True, False):
            with self.subTest(sente=sente):
                tied = ranked("bc", ALIVE, "kEngineEstimated", sente=sente, lead=0.0)
                self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [tied, PROVEN_ZERO], proving="bb"),
                                     "without leading on sente or score lead")
        # F5: the sente key applies to a tier only when every candidate of the tier has a value, so an
        # estimate's sente advantage is void while a third candidate of the tier has none.
        sente_estimate = ranked("bc", ALIVE, "kEngineEstimated", sente=True, lead=0.5)
        gote_proven = ranked("bb", ALIVE, "kRuleProven", sente=False, lead=1.0)
        no_sente = ranked("ca", ALIVE, "kEngineEstimated", sente=None, lead=0.5)
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [sente_estimate, gote_proven, no_sente], proving="bb"),
                             "without leading on sente or score lead")
        # The score key applies to a sente subgroup only when every candidate of the subgroup has a value.
        no_score = ranked("ca", ALIVE, "kEngineEstimated", lead=None)
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO, no_score], proving="bb"),
                             "without leading on sente or score lead")

    def test_no_unjustified_candidate_ranks_above_the_proving_move(self):
        lower_status = ranked("bc", "kSeki", "kEngineEstimated", lead=5.0, satisfying=False)
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [lower_status, PROVEN_ZERO], proving="bb"),
                             "of a lower status ranks above")
        same_tier_proven = ranked("ca", ALIVE, "kRuleProven", lead=2.0)
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [same_tier_proven, PROVEN_ZERO], proving="bb"),
                             "of the proven tier ranks above")
        seki_proven = ranked("ba", "kSeki", "kRuleProven", satisfying=False)
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [seki_proven, PROVEN_ZERO], proving="ba"),
                             "holds a higher status than goal_proving_move")
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [PROVEN_ZERO], proving="bc"),
                             "goal_proving_move must be one of best_moves")

    def test_s4_split_cannot_confirm_root_optimality(self):
        # Truth table A: best_moves[0] itself must be the kRuleProven move of the top status.
        split = achieved_record(BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb",
                                root_optimality_confirmed=True)
        self.assert_rejected(split, "root_optimality_confirmed=true requires best_moves[0]")
        # Positive controls, both ranker outputs: with the optimization off nothing outranks the proven move
        # (S5a), and the single legal candidate that proves the top status needs no same-level comparison.
        # With the optimization on and an estimate of the same tier present, the ranker recommends the estimate.
        self.assert_accepted(achieved_record(NO_OPTIMIZATION_PROBLEM, [PROVEN_ZERO, ESTIMATED_ONE],
                                             root_optimality_confirmed=True), NO_OPTIMIZATION_PROBLEM)
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [PROVEN_ZERO], tiebreak_optimization_completed=True,
                                             root_optimality_confirmed=True))

    def test_best_status_without_optimization_keeps_the_proving_move_at_the_top(self):
        # Rule 3a: sente and score are not compared, so an estimate never displaces the proven move.
        self.assert_accepted(achieved_record(NO_OPTIMIZATION_PROBLEM, [PROVEN_ZERO, ESTIMATED_ONE],
                                             root_optimality_confirmed=True), NO_OPTIMIZATION_PROBLEM)
        self.assert_rejected(achieved_record(NO_OPTIMIZATION_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb"),
                             "goal_proving_move must equal best_moves[0].move", problem=NO_OPTIMIZATION_PROBLEM)

    def test_record_alone_cannot_tell_rule_2_from_rule_3a(self):
        # The record carries no optimize_sente_and_score: without the problem only the rule-2 keys gate the split.
        s4 = achieved_record(BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb")
        self.assert_accepted(s4, None)
        self.assert_rejected(achieved_record(NO_OPTIMIZATION_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb"),
                             "goal_proving_move must equal best_moves[0].move", problem=NO_OPTIMIZATION_PROBLEM)

    def test_satisfying_mode_keeps_the_proving_move_at_the_top(self):
        # Rule 1 / S1, S2a: the better-scoring estimate stays behind the proven achieving move.
        for optimize, flags in ((True, {"tiebreak_optimization_completed": True}),
                                (False, {"root_optimality_confirmed": True})):
            problem = dict(SATISFYING_PROBLEM, optimize_sente_and_score=optimize)
            with self.subTest(optimize=optimize):
                self.assert_accepted(achieved_record(problem, [PROVEN_ZERO, ESTIMATED_ONE], **flags), problem)
                self.assert_rejected(achieved_record(problem, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb"),
                                     "goal_proving_move must equal best_moves[0].move", problem=problem)
        seki_only = dict(SATISFYING_PROBLEM, acceptable_statuses=["kSeki"])  # S7b: proven alive is not an accepted status
        self.assert_rejected(achieved_record(seki_only, [ranked("bb", ALIVE, "kRuleProven", satisfying=False)]),
                             "must reach one of acceptable_statuses", problem=seki_only)

    def test_status_tiers_follow_the_record_polarity_and_preference(self):
        kill = KILL_PROBLEM
        dead = ranked("bb", "kDead", "kRuleProven", satisfying=True)
        alive_estimate = ranked("bc", "kUnconditionalAlive", "kEngineEstimated", lead=5.0, satisfying=False)
        self.assert_accepted(achieved_record(kill, [dead, alive_estimate], polarity="kKill",
                                             tiebreak_optimization_completed=True), kill)
        self.assert_rejected(achieved_record(kill, [alive_estimate, dead], proving="bb", polarity="kKill"),
                             "of a lower status ranks above", problem=kill)
        # kKill + kSekiOverKo ranks kSeki below kDefenderFavorableKo; the default order ranks it above. The
        # accepted record is a ranker output once the higher statuses are strictly excluded.
        seki_proven = ranked("bb", "kSeki", "kRuleProven", satisfying=False)
        ko_estimate = ranked("bc", "kDefenderFavorableKo", "kEngineEstimated", satisfying=False)
        ko_estimate["visits_equal"] = 800
        seki_first = dict(kill, problem_id="kill-seki-first-001", preference_order="kSekiOverKo")
        self.assert_accepted(achieved_record(seki_first, [ko_estimate, seki_proven], proving="bb", polarity="kKill",
                                             tiebreak_optimization_completed=True), seki_first)
        self.assert_rejected(achieved_record(kill, [ko_estimate, seki_proven], proving="bb", polarity="kKill"),
                             "of a lower status ranks above", problem=kill)

    def test_a_proving_move_needs_a_resolved_polarity(self):
        # P2-1a: a null polarity used to leave every rank-based assertion, with the problem given or not.
        for problem in (BEST_STATUS_PROBLEM, None):
            with self.subTest(problem="given" if problem else "absent"):
                split = achieved_record(BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb",
                                        polarity=None, root_optimality_confirmed=True)
                self.assert_rejected(split, "requires resolved_polarity",
                                     "root_optimality_confirmed=true requires best_moves[0]", problem=problem)
                tied = achieved_record(BEST_STATUS_PROBLEM, [ranked("bc", ALIVE, "kEngineEstimated", lead=0.0),
                                                             PROVEN_ZERO], proving="bb", polarity=None)
                self.assert_rejected(tied, "requires resolved_polarity", problem=problem)
                equal = achieved_record(BEST_STATUS_PROBLEM, [PROVEN_ZERO, ESTIMATED_ONE], polarity=None)
                self.assert_rejected(equal, "requires resolved_polarity", problem=problem)

    def test_a_report_from_before_move_selection_may_leave_the_polarity_unresolved(self):
        # Nothing was ranked yet, so no polarity is needed: an early failure, and a rule-terminated root that
        # has no recommended move but a kRuleProven root status.
        for stop_reason, status, evidence, polarity in (("kEngineError", "kUnknown", "kUnresolved", None),
                                                        ("kRuleTerminated", ALIVE, "kRuleProven", "kLive")):
            with self.subTest(stop_reason=stop_reason):
                report = round_trip(tf.make_trajectory_record(
                    PROBLEM, resolved_polarity=polarity, stop_reason=stop_reason,
                    history_assumption="kVerifiedHistory", best=[], unresolved=[], unchecked=[], queries=[],
                    entered_move_selection=False, target_zone=None, target_chains=None, manifest_sha256=MANIFEST_SHA))
                report["best_status"], report["evidence_level"] = status, evidence
                self.assertEqual(violations(report), [])

    def test_a_report_from_before_move_selection_proves_nothing(self):
        # Third review P2: the early return after the ledger check let such a report carry a proving move and
        # any ranking flag. Nothing was ranked, so every report of this kind leaves them empty and false.
        early = (
            ("kEngineError", "kUnknown", "kUnresolved", None, None),
            ("kFramingUnsupported", "kUnknown", "kUnresolved", "kLive", "kFrameInvariantFailed"),
            ("kRuleTerminated", ALIVE, "kRuleProven", "kLive", None),
        )
        claims = {"goal_proving_move": "bb", "status_goal_achieved": True, "tiebreak_optimization_completed": True,
                  "all_candidates_evaluated": True, "root_optimality_confirmed": True}
        for stop_reason, status, evidence, polarity, framing_error in early:
            with self.subTest(stop_reason=stop_reason):
                report = round_trip(tf.make_trajectory_record(
                    PROBLEM, resolved_polarity=polarity, stop_reason=stop_reason, framing_error=framing_error,
                    history_assumption="kVerifiedHistory", best=[], unresolved=[], unchecked=[], queries=[],
                    entered_move_selection=False, target_zone=None, target_chains=None, manifest_sha256=MANIFEST_SHA))
                report["best_status"], report["evidence_level"] = status, evidence
                self.assert_accepted(report, PROBLEM)
                self.assert_accepted(report, None)  # the scoring path reads the record without its problem
                # The reviewer's counterexample: only the fields named are added to the legal report.
                for field in claims:
                    forged = dict(report, **{field: claims[field]})
                    for problem in (PROBLEM, None):
                        self.assert_rejected(forged, f"entered_move_selection=false requires {field}", problem=problem)
                self.assert_rejected(dict(report, **claims),
                                     *(f"entered_move_selection=false requires {field}" for field in claims),
                                     problem=PROBLEM)

    def test_a_report_from_before_move_selection_has_the_status_of_its_exit(self):
        # Fourth review: all 6 statuses x 3 evidence levels passed on a report from before move selection.
        # Design doc line 141: a settled root names its rule-proven status, every other such exit recommends
        # nothing. 198 combinations over every stop reason, each read with the problem and without it.
        # Seventh review: the fixture writes the history the solver writes next to each stop reason
        # (`history_fields`); the table of statuses and evidence is the fourth review's, unchanged.
        # Eighth review: the row of kIncompleteHistory reads a problem that states a ko point alone.
        prefix = "entered_move_selection=false with stop_reason="
        legal = 0
        for stop_reason in bc.STOP_REASONS:
            problem = problem_of(stop_reason)
            for status in bc.LIFE_STATUSES:
                for evidence in bc.EVIDENCE_LEVELS:
                    if stop_reason == "kRuleTerminated":
                        expected = [] if status in bc.DEFINED_LIFE_STATUSES else [
                            prefix + "kRuleTerminated requires best_status to be a defined status"]
                        expected += [] if evidence == "kRuleProven" else [
                            prefix + "kRuleTerminated requires evidence_level=kRuleProven"]
                    elif status == "kUnknown" and evidence == "kUnresolved":
                        expected = []
                    else:
                        expected = [prefix + f"{stop_reason} requires best_status=kUnknown and evidence_level=kUnresolved"]
                    with self.subTest(stop_reason=stop_reason, status=status, evidence=evidence):
                        report = round_trip(tf.make_trajectory_record(
                            problem, resolved_polarity="kLive", stop_reason=stop_reason,
                            framing_error="kFrameInvariantFailed" if stop_reason == "kFramingUnsupported" else None,
                            best=[], unresolved=[], unchecked=[], queries=[], entered_move_selection=False,
                            target_zone=None, target_chains=None, manifest_sha256=MANIFEST_SHA,
                            **history_fields(stop_reason)))
                        report["best_status"], report["evidence_level"] = status, evidence
                        for read_with in (problem, None):
                            self.assertEqual(self.read_back(report, read_with), expected)
                        legal += not expected
        # Five defined statuses on a rule-terminated root, and one shape for each of the ten other stop reasons.
        self.assertEqual(legal, len(bc.DEFINED_LIFE_STATUSES) + len(bc.STOP_REASONS) - 1)

    def test_a_rule_terminated_stop_after_move_selection_keeps_its_ranked_report(self):
        # problem_report.hpp: kRuleTerminated also ends a solve in which a proving candidate short-circuited
        # the search. That report entered move selection and keeps its ranked candidates, so the rule above
        # is for reports from before move selection only: with the optimization on, the ranker still puts the
        # better-scoring estimate ahead of the proven move.
        single = achieved_record(BEST_STATUS_PROBLEM, [PROVEN_ZERO], tiebreak_optimization_completed=True,
                                 root_optimality_confirmed=True)
        single["stop_reason"] = "kRuleTerminated"
        split = achieved_record(BEST_STATUS_PROBLEM, [ESTIMATED_ONE, PROVEN_ZERO], proving="bb",
                                tiebreak_optimization_completed=True)
        split["stop_reason"] = "kRuleTerminated"
        for record in (single, split):
            self.assert_accepted(record)
            self.assert_accepted(record, None)  # the scoring path reads the record without its problem

    def test_the_frozen_conflict_policy_decides_whether_a_reversed_estimate_may_lead(self):
        # P2-1b: the strict probe orders B above A, the lenient probe A above B. Under
        # kSkipScoreKeyOnConflict the ranker skips the score key and keeps the proven A first, so a record
        # that recommends B is inconsistent; under kUseMean the leads are compared and B is recommended.
        a = PROVEN_ZERO
        b = ranked("bc", ALIVE, "kEngineEstimated", lead=1.0, strict=3.0, lenient=-1.0)
        skip, mean = SKIP_CONFLICT_MANIFEST, MEAN_CONFLICT_MANIFEST
        self.assertEqual([bc.check_manifest_semantics(m) for m in (skip, mean)], [[], []])
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [b, a], proving="bb", manifest=skip),
                             "without leading on sente or score lead", manifest=skip)
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [a, b], manifest=skip), manifest=skip)
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [b, a], proving="bb", manifest=mean,
                                             tiebreak_optimization_completed=True), manifest=mean)
        # An engine-stage manifest or none at all freezes no policy: both shapes pass there.
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [b, a], proving="bb", tiebreak_optimization_completed=True))
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [b, a], proving="bb", manifest=None,
                                             tiebreak_optimization_completed=True), None, None)

    def test_only_a_reversal_inside_the_leading_subgroup_skips_its_score_key(self):
        # The ranker looks for reversed probe orders in the sente subgroup whose score key is at stake.
        skip = SKIP_CONFLICT_MANIFEST
        b = ESTIMATED_ONE
        other_subgroup = ranked("ca", ALIVE, "kEngineEstimated", sente=False, lead=0.0, lenient=2.0)
        split = achieved_record(BEST_STATUS_PROBLEM, [b, PROVEN_ZERO, other_subgroup], proving="bb", manifest=skip,
                                tiebreak_optimization_completed=True)
        self.assert_accepted(split, manifest=skip)  # B against C is reversed, but C is a gote subgroup of its own
        # The same C in the sente subgroup reverses B (the strict probe puts B first, the lenient one C first),
        # so the ranker skips the score key and the proven move stays ahead of the estimate.
        with_probes = ranked("ca", ALIVE, "kEngineEstimated", lead=0.5, strict=0.0, lenient=2.0)
        self.assertTrue(bc._has_probe_order_conflict([b, with_probes, PROVEN_ZERO]))
        split = achieved_record(BEST_STATUS_PROBLEM, [b, PROVEN_ZERO, with_probes], proving="bb", manifest=skip,
                                tiebreak_optimization_completed=True)
        self.assert_rejected(split, "without leading on sente or score lead", manifest=skip)
        # A candidate that lacks one probe score or both takes part in no pair at all, so this C reverses
        # nothing and the score key compares the leads again. The reasons are the ranker's own names.
        for missing, reason in (({"strict": None, "lenient": None}, "missing_strict_roi_score"),
                                ({"strict": None}, "missing_strict_roi_score"),
                                ({"lenient": None}, "missing_lenient_roi_score")):
            with self.subTest(missing=sorted(missing)):
                without = ranked("ca", ALIVE, "kEngineEstimated", lead=0.5, missing_reason=reason,
                                 **{"strict": 0.0, "lenient": 2.0, **missing})
                # The fixture first: it really lacks that probe score and names the reason.
                self.assertEqual([without[k] for k in ("roi_score_strict_solver", "roi_score_lenient_solver",
                                                       "roi_score_lead_solver")],
                                 [missing.get("strict", 0.0), missing.get("lenient", 2.0), 0.5])
                self.assertEqual(without["missing_metric_reason"], reason)
                self.assertFalse(bc._has_probe_order_conflict([b, without, PROVEN_ZERO]))
                split = achieved_record(BEST_STATUS_PROBLEM, [b, without, PROVEN_ZERO], proving="bb", manifest=skip,
                                        tiebreak_optimization_completed=True)
                self.assert_accepted(split, manifest=skip)

    def test_score_leads_compare_equal_within_the_ranker_tolerance(self):
        # P2-1c: the ranker's kScoreEps, so a lead advantage up to and including it changes nothing.
        eps = bc.SCORE_LEAD_EPS
        for advantage, leads in ((0.0, False), (eps / 10, False), (eps, False), (2 * eps, True), (10 * eps, True)):
            with self.subTest(advantage=advantage):
                b = ranked("bc", ALIVE, "kEngineEstimated", lead=advantage)
                record = achieved_record(BEST_STATUS_PROBLEM, [b, PROVEN_ZERO], proving="bb",
                                         tiebreak_optimization_completed=leads)
                if leads:
                    self.assert_accepted(record)
                else:
                    self.assert_rejected(record, "without leading on sente or score lead")
        # The ranker sorts by exact lead and then re-orders each run of leads that lie within the tolerance
        # of the run's first entry by evidence. A third estimate one tolerance up therefore splits the
        # proven move off into a run of its own; half a tolerance up keeps all three in one run.
        above, middle = ranked("bb", ALIVE, "kEngineEstimated", lead=eps), ranked("bc", ALIVE, "kEngineEstimated")
        proven = ranked("ca", ALIVE, "kRuleProven", lead=-eps)
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [above, middle, proven], proving="ca",
                                             tiebreak_optimization_completed=True))
        close = ranked("bb", ALIVE, "kEngineEstimated", lead=eps / 2)
        closer = ranked("ca", ALIVE, "kRuleProven", lead=-eps / 2)
        self.assert_accepted(achieved_record(BEST_STATUS_PROBLEM, [closer, close, middle],
                                             tiebreak_optimization_completed=True))
        self.assert_rejected(achieved_record(BEST_STATUS_PROBLEM, [close, middle, closer], proving="ca"),
                             "without leading on sente or score lead")
        # The reversed-order test of the conflict policy uses the same tolerance on both probes.
        skip = SKIP_CONFLICT_MANIFEST
        for strict_gap, reversed_orders in ((eps / 10, False), (eps, False), (2 * eps, True)):
            with self.subTest(strict_gap=strict_gap):
                b = ranked("bc", ALIVE, "kEngineEstimated", lead=1.0, strict=strict_gap, lenient=-1.0)
                split = achieved_record(BEST_STATUS_PROBLEM, [b, PROVEN_ZERO], proving="bb", manifest=skip,
                                        tiebreak_optimization_completed=True)
                if reversed_orders:
                    self.assert_rejected(split, "without leading on sente or score lead", manifest=skip)
                else:
                    self.assert_accepted(split, manifest=skip)


class RankerMirrorTest(unittest.TestCase):
    """The read-back mirrors the ranker's score tolerance; the two must not drift apart unnoticed."""

    def test_score_tolerance_equals_the_ranker_s(self):
        # T4.5 review P2-1c: the ranker's tolerance changed while this validator was being written.
        source = bc.REPO_ROOT / "src" / "solver" / "ranker.cpp"
        if not source.is_file():
            self.skipTest("src/solver/ranker.cpp is not in this tree")
        definition = re.search(r"\bkScoreEps\s*=\s*([0-9.eE+-]+)\s*;", source.read_text(encoding="utf-8"))
        self.assertIsNotNone(definition, "kScoreEps is no longer defined in ranker.cpp")
        self.assertEqual(float(definition.group(1)), bc.SCORE_LEAD_EPS)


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
