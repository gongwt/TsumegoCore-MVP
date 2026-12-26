"""Independent oracle cross-checks of read-back rules plus role B review of role A's T8.1 sample traces."""
import copy
import itertools
import json
import pathlib
import random
import sys
import unittest

SCRIPTS = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS))
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402


# Independent reference implementation (plain sets and explicit BFS; does not call bench_common helpers).
def ref_neighbors(p):
    r, c = p
    out = []
    for dr, dc in ((-1, 0), (1, 0), (0, -1), (0, 1)):
        rr, cc = r + dr, c + dc
        if 0 <= rr < 19 and 0 <= cc < 19:
            out.append((rr, cc))
    return out


def ref_group(board_b, board_w, start):
    own = board_b if start in board_b else board_w
    group = {start}
    frontier = [start]
    while frontier:
        cur = frontier.pop()
        for nb in ref_neighbors(cur):
            if nb in own and nb not in group:
                group.add(nb)
                frontier.append(nb)
    return group


def ref_has_liberty(group, b, w):
    for stone in group:
        for nb in ref_neighbors(stone):
            if nb not in b and nb not in w:
                return True
    return False


def ref_play(pos, seen, color, move):
    """pos = (frozenset black, frozenset white, to_play); raises ValueError on illegal move."""
    b, w, to_play = set(pos[0]), set(pos[1]), pos[2]
    if color != to_play:
        raise ValueError("wrong player")
    nxt_to_play = bc.opposite(color)
    if move == "pass":
        return (frozenset(b), frozenset(w), nxt_to_play), set(seen)
    if move not in bc._COORD_TO_POINT:
        raise ValueError("bad coordinate")
    pt = bc.sgf_to_coord(move)
    if pt in b or pt in w:
        raise ValueError("occupied")
    own, enemy = (b, w) if color == "B" else (w, b)
    own.add(pt)
    for nb in ref_neighbors(pt):
        if nb in enemy:
            grp = ref_group(b, w, nb)
            if not ref_has_liberty(grp, b, w):
                for s in grp:
                    enemy.discard(s)
    own_grp = ref_group(b, w, pt)
    if not ref_has_liberty(own_grp, b, w):
        raise ValueError("suicide")
    layout = (frozenset(b), frozenset(w))
    if layout in seen:
        raise ValueError("psk")
    new_seen = set(seen)
    new_seen.add(layout)
    return (layout[0], layout[1], nxt_to_play), new_seen


def ref_legal_moves(pos, seen, extra_ban=None):
    legal = {"pass"}
    for r in range(19):
        for c in range(19):
            if (r, c) == extra_ban or (r, c) in pos[0] or (r, c) in pos[1]:
                continue
            mv = bc.coord_to_sgf(r, c)
            try:
                ref_play(pos, seen, pos[2], mv)
                legal.add(mv)
            except ValueError:
                pass
    return legal


def pos_to_sgf(pos):
    b = sorted(pos[0])
    w = sorted(pos[1])
    ab = ("AB" + "".join("[" + bc.coord_to_sgf(r, c) + "]" for r, c in b)) if b else ""
    aw = ("AW" + "".join("[" + bc.coord_to_sgf(r, c) + "]" for r, c in w)) if w else ""
    return f"(;FF[4]GM[1]SZ[19]PL[{pos[2]}]{ab}{aw})"


def pick_random_legal_move(rng, pos, seen, prefer_capture: bool = False) -> str:
    occupied = pos[0] | pos[1]
    candidates: list[tuple[str, int]] = []
    for _ in range(24):
        if prefer_capture or rng.random() < 0.6:
            anchor = rng.choice(sorted(occupied)) if occupied and rng.random() < 0.8 else (9, 9)
            r = max(0, min(18, anchor[0] + rng.randint(-2, 2)))
            c = max(0, min(18, anchor[1] + rng.randint(-2, 2)))
        else:
            r, c = rng.randrange(19), rng.randrange(19)
        if (r, c) in occupied:
            continue
        mv = bc.coord_to_sgf(r, c)
        try:
            nxt, _ = ref_play(pos, seen, pos[2], mv)
            placed = 1
            cap = len(pos[0]) + len(pos[1]) + placed - (len(nxt[0]) + len(nxt[1]))
            candidates.append((mv, cap))
        except ValueError:
            continue
    if not candidates:
        return "pass"
    if prefer_capture:
        caps = [m for m, cap in candidates if cap >= 1]
        if caps:
            return caps[0]
    return candidates[0][0]


def recover_input_for_trace(t: dict) -> dict | None:
    root, _ = bc.parse_sgf(t["solution_sgf"])
    pos = bc._position_from_node(root, allow_moves=False)
    sgf = pos_to_sgf((frozenset(pos.black), frozenset(pos.white), pos.to_play))
    tz_opts = [t["target_zone"] if t["target_zone"] else None, None]
    tc_opts = [t["target_coord"] if t["target_coord"] else None, None]
    pol_opts = list({t["resolved_polarity"], "kAuto"})
    for tz, tc, pol, opt in itertools.product(tz_opts, tc_opts, pol_opts, (True, False)):
        rec = {
            "problem_id": t["problem_id"], "sgf": sgf, "history_origin": "kSetupPosition",
            "survival_semantics": t["survival_semantics"], "preference_order": t["preference_order"],
            "objective_mode": t["objective_mode"], "polarity": pol, "optimize_sente_and_score": opt,
            "budget": dict(t["effective_budget"]),
        }
        if tz is not None:
            rec["target_zone"] = tz
        if tc is not None:
            rec["target_coord"] = tc
        if t["objective_mode"] == "kFindSatisfyingMove" and t["acceptable_statuses"]:
            rec["acceptable_statuses"] = list(t["acceptable_statuses"])
        try:
            if bc.input_sha256(rec, dict(t["effective_budget"])) == t["input_sha256"]:
                return rec
        except bc.DataError:
            continue
    return None


class IndependentRuleOracleTest(unittest.TestCase):
    def test_replay_and_legal_u_match_independent_oracle_on_random_games(self):
        rng = random.Random(20261226)
        full_u_checks = 0
        per_move_checks = 0
        for _ in range(25):
            pos = (frozenset(), frozenset(), "B")
            seen = {(frozenset(), frozenset())}
            pre_moves = []
            for _ply in range(rng.randint(0, 60)):
                mv = pick_random_legal_move(rng, pos, seen, prefer_capture=(rng.random() < 0.5))
                if rng.random() < 0.03:
                    mv = "pass"
                color = pos[2]
                nxt_pos, nxt_seen = ref_play(pos, seen, color, mv)
                bc_pos = bc.Position(19, pos[2], set(pos[0]), set(pos[1]))
                out_bc = bc.replay_move(bc_pos, set(seen), color, mv)
                self.assertEqual((frozenset(out_bc.black), frozenset(out_bc.white), out_bc.to_play), nxt_pos)
                pos, seen = nxt_pos, nxt_seen
                pre_moves.append([color, mv])
                per_move_checks += 1
                if per_move_checks % 25 == 0:
                    view_u = bc.problem_view({
                        "problem_id": "u", "sgf": pos_to_sgf(pos), "history_origin": "kSetupPosition"})
                    self.assertEqual(bc.legal_root_moves(view_u), ref_legal_moves(pos, {(pos[0], pos[1])}))
                    full_u_checks += 1
            rec = {
                "problem_id": "rand", "sgf": pos_to_sgf(pos),
                "history_origin": "kGameHistory" if pre_moves else "kSetupPosition",
            }
            if pre_moves:
                rec["pre_moves"] = pre_moves
            view = bc.problem_view(rec)
            self.assertEqual(bc.replay_history(view), seen)
            bc_pos = bc.Position(19, pos[2], set(pos[0]), set(pos[1]))
            self.assertEqual((frozenset(bc_pos.black), frozenset(bc_pos.white), bc_pos.to_play), pos)
            self.assertEqual(bc.legal_root_moves(view), ref_legal_moves(pos, seen))
            full_u_checks += 1
        self.assertGreaterEqual(full_u_checks, 25)

    def test_ko_psk_snapback_subcase_a_and_non_psk_snapback_a2(self):
        b = {(0, 1), (2, 1), (1, 0)}
        w = {(1, 1), (0, 2), (2, 2), (1, 3)}
        base = (frozenset(b), frozenset(w), "B")
        seen0 = {(base[0], base[1])}
        p1, seen1 = ref_play(base, seen0, "B", bc.coord_to_sgf(1, 2))
        with self.assertRaises(bc.DataError):
            bc.replay_move(bc.Position(19, p1[2], set(p1[0]), set(p1[1])), set(seen1), "W", bc.coord_to_sgf(1, 1))

        rng = random.Random(777)
        snapback_found = 0
        for _trial in range(80):
            pos = (frozenset(), frozenset(), "B")
            seen = {(frozenset(), frozenset())}
            prev_capture = False
            for _ply in range(60):
                mv = pick_random_legal_move(rng, pos, seen, prefer_capture=True)
                color = pos[2]
                nxt_pos, nxt_seen = ref_play(pos, seen, color, mv)
                placed = 0 if mv == "pass" else 1
                captured_enemy = len(pos[0]) + len(pos[1]) + placed - (len(nxt_pos[0]) + len(nxt_pos[1]))
                bc_pos = bc.Position(19, pos[2], set(pos[0]), set(pos[1]))
                out_bc = bc.replay_move(bc_pos, set(seen), color, mv)
                self.assertEqual((frozenset(out_bc.black), frozenset(out_bc.white), out_bc.to_play), nxt_pos)
                if prev_capture and captured_enemy >= 1 and mv != "pass":
                    snapback_found += 1
                pos, seen = nxt_pos, nxt_seen
                prev_capture = (captured_enemy >= 1)
        self.assertGreater(snapback_found, 0, "must find non-PSK snapback examples (A2 class) distinct from Subcase A PSK ban")

        pos_empty = (frozenset(), frozenset(), "B")
        target_mv = "dd"
        after_pos, _ = ref_play(pos_empty, {(frozenset(), frozenset())}, "B", target_mv)
        forged_seen = {(frozenset(), frozenset()), (after_pos[0], after_pos[1])}
        with self.assertRaises(bc.DataError):
            bc.replay_move(bc.Position(19, "B", set(), set()), set(forged_seen), "B", target_mv)

    def test_sgf_pass_encoding_and_marks_match_cpp_rules(self):
        view = bc.problem_view({"problem_id": "p", "sgf": "(;SZ[19]PL[B]AB[dd])", "history_origin": "kSetupPosition"})
        self.assertEqual(bc.solution_lines(view, "(;SZ[19]PL[B]AB[dd](;B[])(;B[tt]))"),
                         [[["B", "pass"]], [["B", "pass"]]])
        for bad in ("(;SZ[19]PL[B]AB[dd](;B[pass]))", "(;SZ[19]PL[B]AB[dd](;B[aa]LB[zz:1]))",
                    "(;SZ[19]PL[B]AB[dd](;B[aa]LB[aa:1][aa:2]))", "(;SZ[19]PL[B]AB[dd](;B[aa]MA[zz]))"):
            with self.assertRaises(bc.DataError, msg=bad):
                bc.solution_lines(view, bad)


class RoleAIndependentTraceReviewTest(unittest.TestCase):
    def test_a_t8_1_six_samples_strict_readback_and_checklist_crosscheck(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A"
        trace_file = bundle / "traces_t8_1_samples.jsonl"
        sums_file = bundle / "SHA256SUMS"
        if not trace_file.is_file() or not sums_file.is_file():
            self.skipTest("role A T8.1 handoff bundle not present in this checkout (expected on shared review drive)")

        listed = {}
        for ln in sums_file.read_text(encoding="utf-8").splitlines():
            digest, _, rel = ln.partition(" ")
            listed[rel.lstrip(" *")] = digest
        self.assertEqual(bc.sha256_file(trace_file), listed.get("traces_t8_1_samples.jsonl"),
                         "role A traces_t8_1_samples.jsonl does not match its SHA256SUMS entry")

        schema = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")
        lines = [ln for ln in trace_file.read_bytes().splitlines() if ln.strip()]
        self.assertEqual(len(lines), 6)
        traces = {json.loads(ln)["problem_id"]: json.loads(ln) for ln in lines}

        for raw in lines:
            t = json.loads(raw)
            with self.subTest(problem_id=t["problem_id"]):
                self.assertEqual([str(e) for e in schema.validate(t)], [])
                self.assertEqual(bc.verify_trajectory_record(t, None, None, None), [])
                rec = recover_input_for_trace(t)
                self.assertIsNotNone(rec, "must recover input matching trace input_sha256")
                self.assertEqual(
                    bc.verify_trajectory_record(
                        t, problem=rec, defaults=dict(t["effective_budget"]), manifest=None,
                        require_complete_root_u=True, check_solution_sgf=True),
                    [])
                root = bc.parse_sgf(t["solution_sgf"])[0]
                ma = set(root.get("MA"))
                self.assertNotIn(t["best_moves"][0]["move"] if t["best_moves"] else "pass", ma)
                if t["goal_proving_move"] is not None and t["goal_proving_move"] != "pass":
                    self.assertIn(t["goal_proving_move"], set(root.get("TR")))
                if t["objective_mode"] == "kFindSatisfyingMove":
                    for c in t["best_moves"]:
                        if c["satisfies_target"] and c["move"] != "pass":
                            self.assertNotIn(c["move"], ma)

        i4 = traces["i4-setup-2"]
        self.assertTrue(i4["entered_move_selection"])
        self.assertEqual(i4["stop_reason"], "kInvalidProblemConfig")
        self.assertEqual(i4["budget_stats"]["root_probe_queries"], 2)
        self.assertEqual(len(i4["query_diagnostics"]), 2)
        self.assertEqual(i4["best_moves"], [])
        self.assertEqual(i4["error_detail"]["field"], "ranker")

        measured, null_q = traces["i6-measured"], traces["i6-null"]
        self.assertEqual([q["queue_ms"] for q in measured["query_diagnostics"]], [0, 42])
        self.assertEqual([q["queue_ms"] for q in null_q["query_diagnostics"]], [None, None])
        self.assertEqual(measured["input_sha256"], null_q["input_sha256"])

        quota = traces["k7-stage-quota"]
        reasons = [u["reason"] for u in quota["unchecked_candidates"]]
        self.assertIn("stage_quota_exhausted", reasons)
        self.assertEqual(quota["budget_stats"]["focus_and_refill_queries"], 0)
        self.assertEqual(quota["effective_budget"]["max_focus_queries"], 0)
        used_total = sum(quota["budget_stats"][k] for k in
                         ("root_probe_queries", "focus_and_refill_queries", "tier2_queries", "fallback_queries"))
        self.assertLess(used_total, quota["effective_budget"]["total_query_budget"])

        pre_cancel = traces["g4-pre-cancel"]
        self.assertFalse(pre_cancel["entered_move_selection"])
        self.assertEqual(pre_cancel["query_diagnostics"], [])
        self.assertEqual(pre_cancel["best_status"], "kUnknown")
        self.assertEqual(pre_cancel["evidence_level"], "kUnresolved")

        sc = traces["k7-short-circuit"]
        self.assertEqual(sc["stop_reason"], "kRuleTerminated")
        self.assertEqual(sc["goal_proving_move"], sc["best_moves"][0]["move"])
        self.assertEqual(sc["best_moves"][0]["evidence_level"], "kRuleProven")
        self.assertIsNone(sc["best_moves"][0]["is_sente_solver"])
        self.assertFalse(any("sente" in q["query_id"].lower() for q in sc["query_diagnostics"]))


if __name__ == "__main__":
    unittest.main()
