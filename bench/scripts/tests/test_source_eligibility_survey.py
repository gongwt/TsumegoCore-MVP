"""Synthetic-only unit tests for source_eligibility_survey (no external evidence packages required)."""
import copy
import json
import pathlib
import sys
import tempfile
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import check_isomorphism_disjoint as iso_tool  # noqa: E402
import source_eligibility_survey as ses  # noqa: E402


class SourceEligibilitySurveyTest(unittest.TestCase):
    def test_location_and_stones_box_rule(self):
        self.assertEqual(ses.normalize_location("centre"), "center")
        self.assertEqual(ses.normalize_location("corner"), "corner")
        with self.assertRaises(bc.DataError):
            ses.normalize_location("middle")
        self.assertEqual(ses.stones_box_location({(0, 5)}, {(4, 0)}), "corner")
        self.assertEqual(ses.stones_box_location({(5, 1)}, {(8, 8)}), "edge")
        self.assertEqual(ses.stones_box_location({(6, 6)}, {(12, 12)}), "center")
        self.assertEqual(ses.stones_box_location({(17, 10)}, set()), "edge")
        with self.assertRaises(bc.DataError):
            ses.stones_box_location(set(), set())

    def test_direction_classification_and_counts(self):
        for v in ("live", "kLive", "TOLIVE"):
            self.assertEqual(ses.classify_direction(v), "TOLIVE")
        for v in ("kill", "kKill", "TOKILL"):
            self.assertEqual(ses.classify_direction(v), "TOKILL")
        for v in ("no", "", None):
            self.assertEqual(ses.classify_direction(v), "UNSPECIFIED")
        with self.assertRaises(bc.DataError):
            ses.classify_direction("maybe")
        c = ses.direction_counts(["TOLIVE", "TOKILL", "TOLIVE", "UNSPECIFIED"])
        self.assertEqual(c, {"TOLIVE": 2, "TOKILL": 1, "UNSPECIFIED": 1, "stated_total": 3})

    def test_locator_index_ascii_and_one_based(self):
        self.assertEqual(ses.parse_locator_child_index("cho-2.sgf#444"), 444)
        for bad in ("cho-2.sgf#0", "cho-2.sgf#abc", "cho-2.sgf#１２", "cho-2.sgf"):
            with self.assertRaises(bc.DataError):
                ses.parse_locator_child_index(bad)

    def test_layout_and_isomorphism_cover_d4_and_color_swap_whole_target(self):
        # Cross-like asymmetric pattern and a disjoint target pair
        black = {(3, 3), (3, 4), (4, 3)}
        white = {(3, 5), (5, 3), (5, 5), (6, 6)}
        target = {(3, 3), (3, 4), (4, 3)}
        to_play = "B"
        # 90-degree rotation transform is d4_transforms()[1]: (r, c) -> (c, 18-r)
        t = bc.d4_transforms()[1]
        b_rot = {t(r, c) for r, c in black}
        w_rot = {t(r, c) for r, c in white}
        t_rot = {t(r, c) for r, c in target}
        lk = bc.layout_key(black, white, to_play)
        self.assertEqual(lk, bc.layout_key(b_rot, w_rot, to_play))
        self.assertEqual(lk, bc.layout_key(white, black, "W"))
        # color swap + side flip + rotation preserves both layout and whole-target isomorphism key
        self.assertEqual(lk, bc.layout_key(w_rot, b_rot, "W"))
        iso = bc.isomorphism_key(black, white, to_play, target)
        self.assertEqual(iso, bc.isomorphism_key(w_rot, b_rot, "W", t_rot))
        # Same board, different whole target chain -> same layout_key, different isomorphism_key
        t2 = {(5, 5)}
        self.assertEqual(lk, bc.layout_key(black, white, to_play))
        self.assertNotEqual(iso, bc.isomorphism_key(black, white, to_play, t2))
        # Production collision report separates target difference from true isomorphism collision
        files = {
            "f1": {
                "p1": (iso, lk, "tr1"),
                "p2": (bc.isomorphism_key(black, white, to_play, t2), lk, "tr2"),
            }
        }
        rep = iso_tool.find_collisions(files)
        self.assertEqual(rep["intra_set_collisions"], [])
        self.assertEqual(len(rep["layout_only_near_duplicates"]), 1)

    def test_explicit_anchor_ignores_zone_expansion_but_distinguishes_two_chains(self):
        black = {(3, 3), (3, 4), (10, 10)}
        white = {(15, 15)}
        base = {"problem_id": "a", "sgf": "(;SZ[19]PL[B]AB[dd][de][kk]AW[pp])",
                "history_origin": "kSetupPosition", "target_coord": "dd", "target_zone": ["dd"]}
        expanded = dict(base, target_zone=["dd", "kk"])
        other_anchor = dict(expanded, target_coord="kk")
        self.assertEqual(bc.problem_keys(bc.problem_view(base))[0],
                         bc.problem_keys(bc.problem_view(expanded))[0])
        self.assertNotEqual(bc.problem_keys(bc.problem_view(expanded))[0],
                            bc.problem_keys(bc.problem_view(other_anchor))[0])
        self.assertEqual(bc.target_chain_points(bc.problem_view(base)), {(3, 3), (4, 3)})
        self.assertEqual(bc.target_chain_points(bc.problem_view(other_anchor)), {(10, 10)})

    def test_translation_review_key_pure_translation_only(self):
        black = {(2, 3), (4, 4)}
        white = {(2, 5), (7, 2)}
        self.assertEqual(
            ses.translation_layout_key(black, white, "B"),
            ses.translation_layout_key({(r + 5, c + 4) for r, c in black}, {(r + 5, c + 4) for r, c in white}, "B"),
        )
        rotated_b = {(c, 18 - r) for r, c in black}
        rotated_w = {(c, 18 - r) for r, c in white}
        self.assertNotEqual(
            ses.translation_layout_key(black, white, "B"),
            ses.translation_layout_key(rotated_b, rotated_w, "B"),
        )
        self.assertEqual(ses.layout_key_without_side(black, white), ses.layout_key_without_side(white, black))

    def test_summarize_key_classes(self):
        items = {"a": "k1", "b": "k1", "c": "k2", "d": "k2", "e": "k3"}
        sources = {"a": "s1", "b": "s2", "c": "s1", "d": "s1", "e": "s3"}
        s = ses.summarize_key_classes(items, sources)
        self.assertEqual(s["items"], 5)
        self.assertEqual(s["distinct_classes"], 3)
        self.assertEqual(s["multi_member_classes"], 2)
        self.assertEqual(s["items_in_multi_member_classes"], 4)
        self.assertEqual(s["class_size_histogram"], {"2": 2})
        self.assertEqual(s["cross_source_classes"], 1)
        self.assertEqual(s["single_source_multi_member_classes"], 1)
        # No raw keys or member coordinates serialized
        self.assertEqual(ses.find_forbidden_serialization(s), [])

    def test_guard_output_paths_blocks_packages_inputs_and_duplicates(self):
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pkg = root / "evidence"
            pkg.mkdir()
            sibling = root / "evidence-sibling"
            sibling.mkdir()
            inp = pkg / "data.json"
            inp.write_text("{}", encoding="utf-8")
            with self.assertRaises(bc.DataError):
                ses.guard_output_paths([pkg / "sub/out.json"], [pkg], [inp])
            with self.assertRaises(bc.DataError):
                ses.guard_output_paths([pkg], [pkg], [inp])
            with self.assertRaises(bc.DataError):
                ses.guard_output_paths([inp], [pkg], [inp])
            with self.assertRaises(bc.DataError):
                ses.guard_output_paths([sibling / "a.json", sibling / "." / "a.json"], [pkg], [inp])
            # sibling prefix sharing string name or workspace sharing common parent must NOT be refused
            ws = root / "TsumegoCore-MVP" / "bench" / "reports"
            ses.guard_output_paths([sibling / "out.json", root / "out.csv", ws / "r.json"], [pkg], [inp])
            import os
            alias = sibling / "input-alias.json"
            try:
                os.link(inp, alias)
            except OSError as exc:
                self.skipTest(f"hard links unavailable: {exc}")
            with self.assertRaises(bc.DataError):
                ses.guard_output_paths([alias], [pkg], [inp])

    def test_forbidden_serialization_catches_sgf_and_raw_keys(self):
        self.assertTrue(ses.find_forbidden_serialization({"sgf": "(;FF[4])"}))
        self.assertTrue(ses.find_forbidden_serialization({"note": "(;AB[aa][bb])"}))
        self.assertTrue(ses.find_forbidden_serialization({"note": "B:1,2;W:3,4"}))
        self.assertTrue(ses.find_forbidden_text("example (;AW[dd])"))
        clean = {"summary": {"count": 3, "layout_sha256": "a" * 64}, "note": "PL[B] 与 chinese-ogs"}
        self.assertEqual(ses.find_forbidden_serialization(clean), [])
        self.assertEqual(ses.find_forbidden_text("PL[B] 与 chinese-ogs"), [])

    def test_policy_tiers_and_static_profiles(self):
        expected_tiers = {
            "A_cc_by_nc_sa_conditional": "CONDITIONAL_ONLY",
            "B_sl_ocl_conditional": "CONDITIONAL_ONLY",
            "C_classical_pd_conversion_unlicensed": "CONDITIONAL_ONLY",
            "D_modern_restricted": "QUARANTINED",
            "E_uligo_unlicensed_solutions": "QUARANTINED",
            "F_ogs_user_terms_restricted": "QUARANTINED",
            "G_tasuki_derivative_unlicensed": "QUARANTINED",
        }
        for tier, want in expected_tiers.items():
            ev = ses.evaluate_eligibility({"licence_tier": tier, "reasons": ["r"], "conditions": ["c"]})
            self.assertFalse(ev["unconditional_freeze_ready"])
            for k in ("t04_t05_freeze", "regression_200", "tune_200", "blind_500"):
                self.assertEqual(ev["verdicts"][k], want)

        profiles = ses.static_survey_profiles()
        self.assertEqual(len(profiles), 18)
        self.assertIn(ses.GGG_COMMIT_CORRECT, profiles["ggg"]["version_text"])
        self.assertEqual(len(ses.GGG_COMMIT_CORRECT), 40)
        self.assertEqual(ses.evaluate_eligibility({"licence_tier": "D_modern_restricted"})["verdicts"]["t04_t05_freeze"], "QUARANTINED")
        for sid, prof in profiles.items():
            self.assertEqual(ses.evaluate_eligibility(prof)["verdicts"]["blind_500"],
                             "QUARANTINED" if prof["licence_tier"][0] in "DEFG" else "CONDITIONAL_ONLY", sid)

    def test_candidate_review_keys_ignore_expected_and_framing_fields(self):
        sgf = "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ab][ba]AW[cc][cd])"
        base = {
            "problem_id": "syn-1",
            "sgf": sgf,
            "history_origin": "kSetupPosition",
            "target_coord": "aa",
            "polarity": "kLive",
            "expected": {"framing_supported": True, "framing_error": None},
            "purpose": "probe",
        }
        mutated = copy.deepcopy(base)
        mutated["expected"] = {"framing_supported": False, "framing_error": "kAreaTooLarge"}
        mutated["purpose"] = "decoy"
        mutated["framed"] = "no"
        k1, v1 = ses.candidate_review_keys(base)
        k2, v2 = ses.candidate_review_keys(mutated)
        self.assertEqual(k1, k2)
        self.assertEqual(v1.position.black, v2.position.black)
        # Policy output also unchanged by arbitrary extra metadata keys
        prof = {"licence_tier": "A_cc_by_nc_sa_conditional", "reasons": [], "conditions": []}
        self.assertEqual(ses.evaluate_eligibility(prof), ses.evaluate_eligibility({**prof, "expected": {"framing_supported": True}}))

    def test_l0250_adjudicated_exclusion_totals(self):
        self.assertEqual(ses.ADJUDICATED_NEAR_DUPLICATE_CLASS_ID, "L0250")
        self.assertEqual(set(ses.ADJUDICATED_NEAR_DUPLICATE_EXCLUDE),
                         {"cho-1/cho-1-136", "lee-chang-ho/lee-chang-ho-1--23"})
        original_candidates = sum(ses.SEEN_POOL_EXCLUDE_PER_PROBLEM.values())
        near_candidates = sum(ses.ADJUDICATED_NEAR_DUPLICATE_EXCLUDE.values())
        self.assertEqual((original_candidates, near_candidates), (35, 8))
        self.assertEqual(ses.ADJUDICATED_EXCLUSION_TOTALS,
                         {"classes": 5, "pool_problems": 10, "pool_candidates": 43, "outside_pool_items": 2})

    def test_verify_sha256sums_tamper_and_path_traversal(self):
        import hashlib
        with tempfile.TemporaryDirectory() as td:
            root = pathlib.Path(td)
            pkg = root / "pkg"
            pkg.mkdir()
            (pkg / "a.txt").write_bytes(b"alpha\n")
            (pkg / "b.txt").write_bytes(b"beta\n")
            ha = hashlib.sha256(b"alpha\n").hexdigest()
            hb = hashlib.sha256(b"beta\n").hexdigest()
            (pkg / "SHA256SUMS").write_bytes(f"{ha}  a.txt\n{hb}  b.txt\n".encode("utf-8"))
            ok = ses.verify_sha256sums(pkg)
            self.assertEqual((ok["verified_ok"], ok["mismatch_count"], ok["missing_count"]), (2, 0, 0))
            (pkg / "b.txt").write_bytes(b"tampered\n")
            bad = ses.verify_sha256sums(pkg)
            self.assertEqual(bad["mismatch_count"], 1)
            self.assertEqual(bad["mismatch_relpaths"], ["b.txt"])
            outside = root / "outside.txt"
            outside.write_bytes(b"x")
            hx = hashlib.sha256(b"x").hexdigest()
            (pkg / "SHA256SUMS").write_bytes(f"{hx}  ../outside.txt\n".encode("utf-8"))
            with self.assertRaises(bc.DataError):
                ses.verify_sha256sums(pkg)

    def test_static_serialization_and_renderers_clean(self):
        import csv
        profiles = ses.static_survey_profiles()
        sub = dict(list(profiles.items())[:3])
        metrics = {
            sid: {
                "file_box_location_counts": {"corner": 1, "edge": 2, "center": 0},
                "direction_counts": {"TOLIVE": 1, "TOKILL": 0, "UNSPECIFIED": 2, "stated_total": 1},
                "layout_key_classes": 3,
                "extra": {"candidates": 5},
            }
            for sid in sub
        }
        rows = ses.build_source_profile_table(metrics, sub)
        self.assertEqual(len(rows), 3)
        csv_text = ses.render_csv(rows)
        self.assertEqual(ses.find_forbidden_text(csv_text), [])
        parsed = list(csv.reader(csv_text.splitlines()))
        self.assertEqual(len(parsed), 4)
        self.assertEqual(len(parsed[0]), len(parsed[1]))


if __name__ == "__main__":
    unittest.main()
