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
        self.assertGreaterEqual(summary["total"], 163)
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
        ):
            self.assertIn(required, ids)


if __name__ == "__main__":
    unittest.main()
