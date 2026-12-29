"""Runs the full synthetic T8.2 single-condition counterexample matrix inside unittest discovery."""
import pathlib
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import counterexample_matrix as cm  # noqa: E402


class CounterexampleMatrixTest(unittest.TestCase):
    def test_all_single_condition_cases_match_expected_exit_codes(self):
        report = cm.run_matrix(None)
        summary = report["summary"]
        self.assertEqual(summary["total"], 219)
        if summary["mismatched"]:
            lines = [f"{r['id']}: expected={r['expected_exit']} actual={r['actual_exit']} "
                     f"post={r['post_check_failures']} tail={r['stderr_excerpt'][:300]}"
                     for r in report["cases"] if not r["matched"]]
            self.fail(f"{summary['mismatched']}/{summary['total']} counterexample mismatches:\n" + "\n".join(lines))
        ids = {r["id"] for r in report["cases"]}
        for required in (
            "R-CORE-BUDGET-64", "R-ADV-BUDGET-32", "R-INVALID-PRE-MOVES",
            "S-CORE-TIER-64-ISOLATED", "S-INPUT-TAMPER-NO-REHASH", "K5-ROOT-NOT-PASS",
            "T-U-COUNT-SHRUNK", "T-U-ILLEGAL-SUBSTITUTION", "K5-KEY-RESP-MISSING",
            "T06-CROSS-COLLISION-BLOCKS-FREEZE", "T06-SYNTH-FREEZE-OK-AND-SUMS",
            "ISO-SEEN-LAYOUT-HASH-BLOCKS-DIFF-TARGET", "ISO-SEEN-HASH-FILE-MALFORMED-EXIT2",
            "K5-GOAL-PROVING-NON-RULEPROVEN-REJECTED", "K5-RULEPROVEN-SUSPECT-REPORTED",
            "GATE-L2-L3-196-POSITIVE", "P0-GATE-VISITS-STRICT-ZERO", "P0-GATE-VISITS-LENIENT-ONE",
            "P0-GATE-TIER2-ROOT-MISMATCH", "P0-GATE-TIER2-DEPTH-OVER-BUDGET", "P0-GATE-TIER2-REPEAT-OCCUPIED",
            "P0-SCORE-REPORT-CATALOG-HARDLINK", "P0-ISO-REPORT-SEEN-HASH-HARDLINK-EXIT2",
            "F-METRICS-FINISHED-BEFORE-STARTED", "K15-CONTROLLED-CANCEL-FAIL-INDEPENDENT",
            "F1-EXPLICIT-ANCHOR-ZONE-EXPANSION-COLLIDES", "F1-EXPLICIT-ANCHOR-TWO-CHAINS-NOT-COLLISION",
            "P0-NECESSARY-EQUAL-30-OK", "P0-NECESSARY-EQUAL-29-REJECT", "P0-NECESSARY-EQUAL-0-REJECT",
            "P0-INSUFFICIENT-BRANCH-WITH-ESTIMATED-RESULT", "P0-INSUFFICIENT-BRANCH-INDEPENDENT-RULE-PROOF-OK",
            "F-METRICS-EQUAL-START-POSITIVE-SAMPLES", "F-METRICS-SAMPLE-AFTER-FINISH", "F-METRICS-SAMPLE-BEFORE-START",
            "F-METRICS-ZERO-DURATION-VALID", "P1-EXPLICIT-EMPTY-SEEN-FILE-REJECTED",
            "P0-EQUAL-GATE93-RESTORE-200", "P0-EQUAL-GATE93-NULL-ORIGINAL",
            "P0-EQUAL-GATE93-SOURCE-NULL", "P0-EQUAL-GATE93-SOURCE-ZERO",
            "P0-EQUAL-GATE93-SOURCE-29", "P0-EQUAL-GATE93-SOURCE-30-OK",
            "P0-EQUAL-GATE93-RENAMED-200-OK", "P0-HANDOFF-VALID-OK",
            "P0-HANDOFF-MISSING-ORDINARY", "P0-HANDOFF-UNRELATED-EXTRA",
            "P0-HANDOFF-RAW-NULL-NO-TRACEBACK", "P0-HANDOFF-WRONG-VISITS-SOURCE",
            "P0-HANDOFF-MISSING-EXCHANGE", "P0-HANDOFF-UNCHECKED-FABRICATED",
            "P0-HANDOFF-AUXILIARY-SUBSTITUTION-400", "P0-HANDOFF-ROOT-CANDIDATE-400-OK",
            "P0-HANDOFF-EXTERNAL-PASS-ROOT-200-SUCCESSOR-400-OK", "P0-PRODUCTION-ID-PATH-MISMATCH",
            "P0-PRODUCTION-ID-PATH-OK", "P0-EXTERNAL-ID-COMPATIBILITY-OK",
            "P0-D1-FNV-CORRECT-OK", "P0-D1-WRONG-SECOND", "P0-D1-WRONG-MAX-VISITS",
            "P0-D1-WRONG-SUFFIX", "P0-D3-ROOT-EQUAL-OK", "P0-D3-STAB-EQUAL-REJECT",
            "P0-D5-G1-WRONG-CANDIDATE", "P0-D5-G12-WRONG-CANDIDATE", "P0-D4-PASS-WITHOUT-HANDOFF-OK",
            "P0-D2-ROOT-SEKI-REJECT", "P0-D2-ROOT-DEAD-LIVE-ZONE-REJECT",
            "P0-D2-ROOT-KEEP-ORIGINAL-DEAD-OK", "P0-D2-RULE-PROVEN-KO-REJECT", "P0-D2-RULE-PROVEN-ALIVE-OK",
        ):
            self.assertIn(required, ids)


if __name__ == "__main__":
    unittest.main()
