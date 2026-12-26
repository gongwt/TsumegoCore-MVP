"""The two cancel latencies of a trajectory record: a pair of finite non-negative numbers, or a pair of nulls.

P2-2: where no latency had been measured one used to be made up (a hard-coded 0.0, and a 0.0 the exporter
wrote for a missing value), and a zero passes the L3 gates. The schema now demands that the two values of a
query are both present or both null, and present only on a cancelled query; the scorer counts what is present
and nothing else. A value that is not a finite number is refused before anything is counted: a percentile
does not look at every sample, so one such sample can hide behind the others.
"""
import contextlib
import io
import json
import pathlib
import sys
import tempfile
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402
import score_benchmark as sb  # noqa: E402
import trace_factory as tf  # noqa: E402

SCHEMA_FILE = bc.SCHEMA_DIR / "trajectory_record.schema.json"
TRAJECTORY = jl.Validator.from_file(SCHEMA_FILE)
REASONS = json.loads(SCHEMA_FILE.read_text(encoding="utf-8"))["$defs"]["query_diagnostic"]["properties"]["completion_reason"]["enum"]
OTHER_REASONS = tuple(reason for reason in REASONS if reason != "cancelled")
PROBLEM = {"problem_id": "cancel-sample-001", "sgf": "(;FF[4]GM[1]SZ[19]PL[B]AB[pp]AW[qq])", "history_origin": "kSetupPosition"}
LARGEST_DOUBLE = 1.7976931348623157e308


def built(*queries: dict) -> dict:
    """One problem's record with the given query diagnostics, as the factory makes it: no round trip through
    the project's writer, which refuses a non-finite float outright."""
    return tf.make_trajectory_record(
        PROBLEM, resolved_polarity="kKill", stop_reason="kSearchConverged", history_assumption="kFreshSetup",
        best=[tf.candidate("pp", "kDead", "kEngineEstimated", satisfies_target=True, is_sente_solver=True,
                           roi_strict=1.0, roi_lenient=1.0, roi_lead=1.0)],
        unresolved=[], unchecked=[], queries=list(queries), target_zone=["pp"], target_chains=["pp"])


def record(*queries: dict) -> dict:
    """A round-tripped record of one problem with the given query diagnostics."""
    return json.loads(bc.dump_json_line(built(*queries)))


def query(reason: str, dispatch, confirm) -> dict:
    return tf.query("q_sample", "root_probe", "equal", completion_reason=reason,
                    cancel_dispatch_ms=dispatch, stop_confirm_ms=confirm)


def cancelled(dispatch, confirm) -> dict:
    return {"completion_reason": "cancelled", "cancel_dispatch_ms": dispatch, "stop_confirm_ms": confirm}


class CancelSampleSchemaTest(unittest.TestCase):
    def errors(self, reason: str, dispatch, confirm) -> list[str]:
        return [str(e) for e in TRAJECTORY.validate(record(query(reason, dispatch, confirm)))]

    def test_a_cancelled_query_carries_a_pair_of_numbers_or_a_pair_of_nulls(self):
        self.assertEqual(self.errors("cancelled", 1.5, 20.0), [])
        self.assertEqual(self.errors("cancelled", 0.0, 0.0), [])  # a measured zero is a sample
        self.assertEqual(self.errors("cancelled", None, None), [])  # stopped before it was sent, or ended by itself
        # One side missing is neither.
        self.assertTrue(self.errors("cancelled", 1.5, None))
        self.assertTrue(self.errors("cancelled", None, 20.0))
        self.assertTrue(self.errors("cancelled", -0.1, 20.0))
        self.assertTrue(self.errors("cancelled", 1.5, -1.0))

    def test_a_query_that_ended_any_other_way_carries_no_sample(self):
        for reason in OTHER_REASONS:
            with self.subTest(reason=reason):
                self.assertEqual(self.errors(reason, None, None), [])
                self.assertTrue(self.errors(reason, 1.5, 20.0))
                self.assertTrue(self.errors(reason, 1.5, None))
                self.assertTrue(self.errors(reason, None, 20.0))

    def test_nan_and_infinity_cannot_enter_through_a_file(self):
        # The loader refuses the JSON constants outright, so none of them can pose as a sample.
        line = bc.dump_json_line(record(query("cancelled", 1.5, 20.0))).decode("utf-8")
        self.assertIn('"cancel_dispatch_ms":1.5', line)
        with tempfile.TemporaryDirectory() as tmp:
            for literal in ("NaN", "Infinity", "-Infinity"):
                with self.subTest(literal=literal):
                    path = pathlib.Path(tmp) / f"traces_{literal.strip('-')}.jsonl"
                    path.write_text(line.replace('"cancel_dispatch_ms":1.5', f'"cancel_dispatch_ms":{literal}'),
                                    encoding="utf-8")
                    with self.assertRaises(bc.DataError):
                        list(bc.iter_jsonl(path))


STAGES = ("root_probe_queries", "focus_and_refill_queries", "tier2_queries", "fallback_queries")


class NonFiniteSampleTest(unittest.TestCase):
    """A latency that no double can hold is refused before anything is counted.

    A percentile does not look at every sample: of twenty, the 95th is the nineteenth smallest. Nineteen
    ordinary confirmations and one that a file wrote as 1e999 therefore used to pass the gates with that
    sample read as an infinity, although a single such sample failed them.
    """

    def errors(self, altered: dict) -> list[str]:
        """What the scorer's validation says about a record handed over directly, without a file."""
        return [str(e) for e in TRAJECTORY.validate(altered)] + bc.verify_trajectory_record(altered)

    def test_the_loader_refuses_a_number_that_overflows_where_it_stands(self):
        line = bc.dump_json_line(record(query("cancelled", 1.5, 20.0))).decode("utf-8")
        self.assertIn('"stop_confirm_ms":20.0', line)
        self.assertIn('"calibrated_komi":0.0,', line)
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp) / "traces.jsonl"
            for old, new in (('"stop_confirm_ms":20.0', '"stop_confirm_ms":1e999'),
                             ('"stop_confirm_ms":20.0', '"stop_confirm_ms":-1e999'),
                             ('"stop_confirm_ms":20.0', '"stop_confirm_ms":1e309'),
                             ('"calibrated_komi":0.0,', '"calibrated_komi":1e999,')):  # any field, not a latency only
                with self.subTest(new=new):
                    path.write_text(line.replace(old, new, 1), encoding="utf-8")
                    with self.assertRaises(bc.DataError) as caught:
                        list(bc.iter_jsonl(path))
                    self.assertIn(f"{path}:1: number", str(caught.exception))
                    self.assertIn("is not finite", str(caught.exception))
            # The largest double is a number, and goes through like any other.
            path.write_text(line.replace('"stop_confirm_ms":20.0', f'"stop_confirm_ms":{LARGEST_DOUBLE!r}', 1),
                            encoding="utf-8")
            self.assertEqual(list(bc.iter_jsonl(path))[0][2]["query_diagnostics"][0]["stop_confirm_ms"], LARGEST_DOUBLE)

    def test_a_record_handed_over_directly_is_refused_too(self):
        # The schema says number or null, and an infinity is a number to it that is not below zero. The
        # read-back sees what it is. An integer is read as written; one too large for a double is no sample.
        prefix = "query q_sample: cancel_dispatch_ms must be a finite number or null, got "
        for value, shown in ((float("inf"), "inf"), (float("nan"), "nan"), (float("-inf"), "-inf"),
                             (10 ** 400, "an integer of 401 digits"), (-(10 ** 400), "an integer of 401 digits")):
            with self.subTest(value=shown, sign="-" if str(value)[0] == "-" else "+"):
                errors = self.errors(built(query("cancelled", value, 20.0)))
                named = [e for e in errors if "finite number" in e]
                self.assertEqual(named, [prefix + shown])
        # A measured zero, a finite value, an integer and the largest double are samples.
        for value in (0.0, 1.5, 25, 2 ** 53, LARGEST_DOUBLE):
            with self.subTest(value=value):
                self.assertEqual(self.errors(built(query("cancelled", value, 20.0))), [])

    def test_an_integer_beyond_what_python_prints_is_still_an_error_list(self):
        # Python refuses to turn an integer of more than 4300 digits into a decimal string. That refusal
        # must not decide how the validation ends: to say how many digits the integer has needs no such
        # string. The schema's own message for a negative one is asked for as well.
        huge = 10 ** 5000
        limit = sys.get_int_max_str_digits()
        for value in (huge, -huge):
            with self.subTest(sign="-" if value < 0 else "+"):
                errors = self.errors(built(query("cancelled", value, 20.0)))
                named = [e for e in errors if "finite number" in e]
                self.assertEqual(named, ["query q_sample: cancel_dispatch_ms must be a finite number or null, "
                                         "got an integer of 5001 digits"])
                self.assertTrue(errors and all("an integer of 5001 digits" in e for e in errors), errors)
        # The limit of the process is left as it was.
        self.assertEqual(sys.get_int_max_str_digits(), limit)


class CancelSampleGateTest(unittest.TestCase):
    def score(self, cancel_queries: list[tuple[str, dict]],
              rewrite=None) -> tuple[int, dict | None, str]:
        """Scores the synthetic set, built without cancel samples, with the given queries added to its first
        problem. `rewrite` edits the text of that problem's line before it is written. Returns the exit code,
        the report when there is one, and what the scorer wrote to stderr."""
        with tempfile.TemporaryDirectory() as tmp:
            case_dir = pathlib.Path(tmp) / "case"
            case_dir.mkdir()
            paths = sb._synthetic(case_dir, cancel_samples=False)
            lines = paths["traces"].read_bytes().splitlines(keepends=True)
            first = json.loads(lines[0])
            for name, fields in cancel_queries:
                first["query_diagnostics"].append(
                    tf.query(f"{first['problem_id']}_{name}", "root_probe", "equal", **fields))
                # The read-back checks count the queries of each stage against the record's own budget table.
                first["budget_stats"]["root_probe_queries"] += 1
            used = sum(first["budget_stats"][stage] for stage in STAGES)
            self.assertLessEqual(used, first["effective_budget"]["total_query_budget"])
            lines[0] = bc.dump_json_line(first)
            if rewrite is not None:
                lines[0] = rewrite(lines[0].decode("utf-8")).encode("utf-8")
            paths["traces"].write_bytes(b"".join(lines))
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                code, report = sb.run_main_quiet([
                    "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                    "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
                    "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
                    "--catalog", str(paths["catalog"]), "--enforce-l2-gates", "--enforce-l3-gates"])
            return code, report, stderr.getvalue()

    def samples(self, l3: dict) -> tuple:
        return (l3["cancel_dispatch_samples"], l3["cancel_dispatch_max_ms"], l3["stop_confirm_samples"],
                l3["stop_confirm_p95_ms"])

    def test_cancelled_queries_without_a_sample_pass_no_gate(self):
        # What a made-up 0.0 used to hide: the queries were cancelled, but no latency was ever measured.
        code, report, _ = self.score([("c0", cancelled(None, None)), ("c1", cancelled(None, None))])
        self.assertEqual(code, 1)
        l3 = report["l3"]
        self.assertEqual(self.samples(l3), (0, None, 0, None))
        self.assertFalse(l3["cancel_dispatch_ms_ok"])
        self.assertFalse(l3["stop_confirm_p95_ms_ok"])
        self.assertEqual(sum("L3 cancel dispatch" in text for text in report["gates"]["failures"]), 1)
        self.assertEqual(sum("L3 stop confirm" in text for text in report["gates"]["failures"]), 1)

    def test_only_measured_samples_are_counted(self):
        code, report, _ = self.score([("none", cancelled(None, None)), ("real", cancelled(1.5, 20.0))])
        self.assertEqual(code, 0)
        l3 = report["l3"]
        self.assertEqual(self.samples(l3), (1, 1.5, 1, 20.0))
        self.assertTrue(l3["cancel_dispatch_ms_ok"] and l3["stop_confirm_p95_ms_ok"])

    def test_the_limits_are_strict(self):
        code, report, _ = self.score([("edge", cancelled(5.0, 49.0))])
        self.assertEqual(code, 1)
        self.assertFalse(report["l3"]["cancel_dispatch_ms_ok"])
        self.assertTrue(report["l3"]["stop_confirm_p95_ms_ok"])
        code, report, _ = self.score([("edge", cancelled(4.9, 50.0))])
        self.assertEqual(code, 1)
        self.assertTrue(report["l3"]["cancel_dispatch_ms_ok"])
        self.assertFalse(report["l3"]["stop_confirm_p95_ms_ok"])

    def test_a_measured_zero_is_a_sample(self):
        # Why a missing latency may never be written as 0: a real one passes both gates.
        code, report, _ = self.score([("zero", cancelled(0.0, 0.0))])
        self.assertEqual(code, 0)
        l3 = report["l3"]
        self.assertEqual(self.samples(l3), (1, 0.0, 1, 0.0))
        self.assertTrue(l3["cancel_dispatch_ms_ok"] and l3["stop_confirm_p95_ms_ok"])

    def assert_refused(self, name: str, fields: dict, message: str) -> None:
        code, report, stderr = self.score([(name, fields)])
        self.assertEqual((code, report), (2, None))
        # Refused by the pairing rule itself, and for the field that breaks it.
        self.assertIn("input error:", stderr)
        self.assertIn(message, stderr)

    def test_a_sample_on_a_query_that_was_not_cancelled_is_refused(self):
        # A cancel that the problem's deadline asked for is not an active cancel: its latencies stay out of the
        # record, whatever the engine measured.
        for reason in OTHER_REASONS:
            with self.subTest(reason=reason):
                self.assert_refused("x", {"completion_reason": reason, "cancel_dispatch_ms": 1.5,
                                          "stop_confirm_ms": 20.0}, "cancel_dispatch_ms: expected null, got number")

    def test_one_side_of_a_sample_on_its_own_is_refused(self):
        # The refusal names the field that breaks the pair.
        self.assert_refused("half", cancelled(1.5, None), "stop_confirm_ms: expected number, got null")
        self.assert_refused("half", cancelled(None, 20.0), "stop_confirm_ms: expected null, got number")

    @staticmethod
    def twenty() -> list[tuple[str, dict]]:
        return [(f"q{index:02d}", cancelled(1.5, 20.0)) for index in range(20)]

    @staticmethod
    def last_sample(field: str, literal: str):
        """A rewrite that puts `literal` in place of the last query's given latency, as a file could carry it."""
        old = f'"cancel_dispatch_ms":1.5' if field == "cancel_dispatch_ms" else '"stop_confirm_ms":20.0'

        def rewrite(text: str) -> str:
            head, found, tail = text.rpartition(old)
            assert found, old
            return head + f'"{field}":{literal}' + tail

        return rewrite

    def test_an_overflowing_sample_cannot_hide_behind_the_percentile(self):
        # Of twenty samples the 95th percentile is the nineteenth smallest, so the twentieth takes no part
        # in the gate: nineteen confirmations of 20 ms and one a file wrote as 1e999 left the run with a P95
        # of 20 ms and exit code 0. It is refused as an input now, whatever the arithmetic would have made of
        # it; nothing is dropped, replaced or clamped.
        code, report, stderr = self.score(self.twenty(), rewrite=self.last_sample("stop_confirm_ms", "1e999"))
        self.assertEqual((code, report), (2, None))
        self.assertIn("traces.jsonl:1: number 1e999 is not finite", stderr)
        code, report, stderr = self.score(self.twenty(), rewrite=self.last_sample("cancel_dispatch_ms", "1e999"))
        self.assertEqual((code, report), (2, None))
        self.assertIn("traces.jsonl:1: number 1e999 is not finite", stderr)

    def test_a_single_overflowing_sample_is_refused_as_input(self):
        # On its own it used to fail the gate by arithmetic, an infinity being neither below 5 nor below 50.
        code, report, _ = self.score([("inf", cancelled(1.5, 20.0))],
                                     rewrite=self.last_sample("stop_confirm_ms", "1e999"))
        self.assertEqual((code, report), (2, None))

    def test_an_integer_no_double_can_hold_is_refused_before_the_statistics(self):
        # The loader reads an integer as it is written and the schema counts it a number; the read-back is
        # the one that sees it is no sample.
        code, report, stderr = self.score(self.twenty(), rewrite=self.last_sample("stop_confirm_ms", "1" + "0" * 400))
        self.assertEqual((code, report), (2, None))
        self.assertIn("semantic violation: query basic_life_kill_000_q19: stop_confirm_ms must be a finite number "
                      "or null, got an integer of 401 digits", stderr)

    def test_an_integer_longer_than_python_prints_is_refused_as_input(self):
        # A file does not carry it far: the loader refuses to read the literal, before anything is counted.
        code, report, stderr = self.score(self.twenty(), rewrite=self.last_sample("stop_confirm_ms", "1" + "0" * 5000))
        self.assertEqual((code, report), (2, None))
        self.assertIn("traces.jsonl:1:", stderr)

    def test_twenty_finite_samples_are_counted_as_before(self):
        # The gate itself is unchanged: the twentieth sample stays as legitimate outside the percentile as it
        # was, and the percentile of twenty is the nineteenth smallest.
        code, report, _ = self.score(self.twenty())
        self.assertEqual(code, 0)
        l3 = report["l3"]
        self.assertEqual((l3["cancel_dispatch_samples"], l3["stop_confirm_samples"]), (20, 20))
        self.assertEqual((l3["cancel_dispatch_max_ms"], l3["stop_confirm_p95_ms"]), (1.5, 20.0))
        # A measured zero is a finite sample too, wherever it lands in the order.
        code, report, _ = self.score(self.twenty()[:-1] + [("q19", cancelled(1.5, 0.0))])
        self.assertEqual(code, 0)
        self.assertEqual((report["l3"]["stop_confirm_samples"], report["l3"]["stop_confirm_p95_ms"]), (20, 20.0))


if __name__ == "__main__":
    unittest.main()
