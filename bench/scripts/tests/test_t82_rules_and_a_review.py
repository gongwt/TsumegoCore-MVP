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
    verified_history = t["history_assumption"] == "kVerifiedHistory"
    root_paths = [q["history_path"] for q in t["query_diagnostics"] if q["stage"] == "root_probe"]
    history_prefix = min(root_paths, key=len) if verified_history and root_paths else []
    base_black, base_white = set(pos.black), set(pos.white)
    for color, move in history_prefix:
        if move != "pass":
            (base_black if color == "B" else base_white).discard(bc.sgf_to_coord(move))
    history_base_sgf = pos_to_sgf((frozenset(base_black), frozenset(base_white),
                                   history_prefix[0][0] if history_prefix else "B"))
    for tz, tc, pol, opt in itertools.product(tz_opts, tc_opts, pol_opts, (True, False)):
        rec = {
            "problem_id": t["problem_id"], "sgf": sgf,
            "history_origin": "kGameHistory" if verified_history else "kSetupPosition",
            "survival_semantics": t["survival_semantics"], "preference_order": t["preference_order"],
            "objective_mode": t["objective_mode"], "polarity": pol, "optimize_sente_and_score": opt,
            "budget": dict(t["effective_budget"]),
        }
        if verified_history:
            rec["pre_moves"] = [list(move) for move in history_prefix]
            rec["history_base_board"] = history_base_sgf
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

    def test_a_r2_traces_and_thirteen_semantic_mutations(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R2"
        trace_file = bundle / "traces_t8_1_r2_samples.jsonl"
        if not trace_file.is_file():
            self.skipTest("role A T8.1 R2 handoff bundle not present in this checkout")
        sums_file = bundle / "SHA256SUMS"
        listed = {}
        for line in sums_file.read_text(encoding="utf-8").splitlines():
            digest, _, relative = line.partition(" ")
            relative = relative.lstrip(" *")
            listed[relative] = digest
            self.assertEqual(bc.sha256_file(bundle / relative), digest, relative)
        self.assertEqual(len(listed), 17)
        traces = [json.loads(line) for line in trace_file.read_text(encoding="utf-8").splitlines() if line.strip()]
        self.assertEqual(len(traces), 14)
        schema = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")
        recovered = {}
        for trace in traces:
            with self.subTest(problem_id=trace["problem_id"], mutation="positive"):
                problem = recover_input_for_trace(trace)
                self.assertIsNotNone(problem)
                recovered[trace["problem_id"]] = problem
                self.assertEqual(schema.validate(trace), [])
                self.assertEqual(bc.verify_trajectory_record(
                    trace, problem, dict(trace["effective_budget"]), None,
                    require_complete_root_u=True, check_solution_sgf=True), [])

        sidecar_path = bundle / "query_perf_and_queue_r2.jsonl"
        sidecar = [json.loads(line) for line in sidecar_path.read_text(encoding="utf-8").splitlines() if line.strip()]
        trace_queries = [(t["problem_id"], q) for t in traces for q in t["query_diagnostics"]]
        self.assertEqual(len(trace_queries), 58)
        self.assertEqual(len(sidecar), 58)
        sidecar_by_key = {(s["problem_id"], s["query_id"]): s for s in sidecar}
        self.assertEqual(len(sidecar_by_key), 58)
        self.assertEqual({(pid, q["query_id"]) for pid, q in trace_queries}, set(sidecar_by_key))
        for pid, query in trace_queries:
            with self.subTest(problem_id=pid, query_id=query["query_id"], sidecar="projection"):
                other = sidecar_by_key[(pid, query["query_id"])]
                for trace_key, sidecar_key in (("stage", "budget_stage"), ("probe_id", "probe_id"),
                                               ("visits", "visits"), ("elapsed_ms", "elapsed_ms"),
                                               ("queue_ms", "queue_ms")):
                    self.assertEqual(query[trace_key], other[sidecar_key], (trace_key, sidecar_key))

        base = next(t for t in traces if t["problem_id"] == "r1-stab-clean-control")
        problem = recovered[base["problem_id"]]

        def root_mismatch(t):
            t["tier2_branches"][0]["root_candidate"] = t["unchecked_candidates"][0]["move"]

        def deep_branch(t):
            t["tier2_branches"][0]["reached_plies"] = 2

        def repeat_branch(t):
            branch = t["tier2_branches"][0]
            branch["line"].append(["B", "da"])
            branch["reached_plies"] = 2

        def repeat_query(t):
            t["query_diagnostics"][2]["history_path"] += [["W", "ab"], ["B", "da"]]

        def forged_strict_query_visits(t):
            for query in t["query_diagnostics"]:
                if query["probe_id"] == "strict" and query["history_path"] \
                        and query["history_path"][0][1] == "da":
                    query["visits"] = 71

        mutations = [
            ("candidate visits_strict", lambda t: t["best_moves"][0].update(visits_strict=71)),
            ("candidate visits_lenient", lambda t: t["best_moves"][0].update(visits_lenient=71)),
            ("target_coord", lambda t: t.update(target_coord="aa")),
            ("target_zone", lambda t: t["target_zone"].append("ss")),
            ("target_chains", lambda t: t["target_chains"].pop()),
            ("query history wrong player", lambda t: t["query_diagnostics"][2]["history_path"][0].__setitem__(0, "W")),
            ("query history repeated move", repeat_query),
            ("tier2 root candidate differs from first move", root_mismatch),
            ("tier2 depth exceeds budget", deep_branch),
            ("tier2 repeated occupied move", repeat_branch),
            ("candidate pv wrong first move", lambda t: t["best_moves"][0].update(pv=["aa"])),
            ("candidate pv repeated occupied move", lambda t: t["best_moves"][0].update(pv=["da", "ab", "da"])),
            ("tier2 strict query visits", forged_strict_query_visits),
        ]
        self.assertEqual(len(mutations), 13)
        for label, mutate in mutations:
            with self.subTest(problem_id=base["problem_id"], mutation=label):
                forged = copy.deepcopy(base)
                mutate(forged)
                errors = bc.verify_trajectory_record(
                    forged, problem, dict(base["effective_budget"]), None,
                    require_complete_root_u=True, check_solution_sgf=True)
                self.assertTrue(errors, f"mutation escaped strict read-back: {label}")

    def test_a_r4_raw_evidence_and_deepening_path_binding(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R4"
        required = ["inputs_t8_1_r4.jsonl", "handoff_evidence_r4.jsonl", "traces_t8_1_r4_samples.jsonl",
                    "traces_t8_1_r4_legacy_samples.jsonl", "traces_t8_1_r4_supplemental.jsonl"]
        if any(not (bundle / name).is_file() for name in required):
            self.skipTest("role A T8.1 R4 handoff bundle not present in this checkout")
        listed = {}
        for line in (bundle / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
            digest, _, relative = line.partition(" ")
            relative = relative.lstrip(" *")
            listed[relative] = digest
            self.assertEqual(bc.sha256_file(bundle / relative), digest, relative)
        self.assertEqual(len(listed), 17)
        inputs = {r["problem_id"]: r for r in (json.loads(line) for line in (bundle / "inputs_t8_1_r4.jsonl").read_text(
            encoding="utf-8").splitlines() if line.strip())}
        handoff = {r["problem_id"]: r for r in (json.loads(line) for line in (bundle / "handoff_evidence_r4.jsonl").read_text(
            encoding="utf-8").splitlines() if line.strip())}
        self.assertEqual(len(inputs), 20)
        self.assertEqual(len(handoff), 20)
        traces = {}
        for filename in required[2:]:
            for line in (bundle / filename).read_text(encoding="utf-8").splitlines():
                if line.strip():
                    trace = json.loads(line)
                    traces.setdefault(filename, []).append(trace)
        self.assertEqual(sum(len(records) for records in traces.values()), 26)
        schema = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")

        def read_back(trace, raw=None):
            problem = inputs.get(trace["problem_id"]) or recover_input_for_trace(trace)
            self.assertIsNotNone(problem, trace["problem_id"])
            return list(schema.validate(trace)) + bc.verify_trajectory_record(
                trace, problem, dict(trace["effective_budget"]), None,
                require_complete_root_u=True, check_solution_sgf=True, raw_evidence=raw)

        for filename, records in traces.items():
            for trace in records:
                with self.subTest(file=filename, problem_id=trace["problem_id"]):
                    problem = inputs.get(trace["problem_id"]) or recover_input_for_trace(trace)
                    self.assertIsNotNone(problem, trace["problem_id"])
                    expected_input = bc.input_sha256(problem, dict(trace["effective_budget"]))
                    self.assertEqual(trace["input_sha256"], expected_input)
                    self.assertEqual(read_back(trace, handoff.get(trace["problem_id"])), [])

        def check_sidecar(sidecar_name, trace_name, expected):
            sidecar_path = bundle / sidecar_name
            sidecar = [json.loads(line) for line in sidecar_path.read_text(encoding="utf-8").splitlines() if line.strip()]
            flat = [(t["problem_id"], q) for t in traces[trace_name] for q in t["query_diagnostics"]]
            self.assertEqual(len(flat), expected)
            self.assertEqual(len(sidecar), expected)
            by_key = {(s["problem_id"], s["query_id"]): s for s in sidecar}
            self.assertEqual(len(by_key), expected)
            self.assertEqual({(pid, q["query_id"]) for pid, q in flat}, set(by_key))
            for pid, query in flat:
                other = by_key[(pid, query["query_id"])]
                for trace_key, sidecar_key in (("stage", "budget_stage"), ("probe_id", "probe_id"),
                                               ("visits", "visits"), ("elapsed_ms", "elapsed_ms"),
                                               ("queue_ms", "queue_ms")):
                    self.assertEqual(query[trace_key], other[sidecar_key], (pid, query["query_id"], trace_key))

        check_sidecar("query_perf_and_queue_r4.jsonl", "traces_t8_1_r4_samples.jsonl", 58)
        check_sidecar("query_perf_and_queue_r4_supplemental.jsonl", "traces_t8_1_r4_supplemental.jsonl", 31)

        f5 = next(t for t in traces["traces_t8_1_r4_supplemental.jsonl"] if t["problem_id"] == "f5-ko-ok-007")
        for value in (400, None):
            forged = copy.deepcopy(f5)
            forged["best_moves"][0]["visits_equal"] = value
            with self.subTest(problem_id=f5["problem_id"], visits_equal=value):
                self.assertTrue(read_back(forged, handoff[f5["problem_id"]]))

        def synchronized_equal(value):
            trace = copy.deepcopy(f5)
            raw = copy.deepcopy(handoff[f5["problem_id"]])
            trace["best_moves"][0]["visits_equal"] = value
            for candidate in raw["candidates"]:
                if candidate["section"] == "best_moves":
                    candidate["visits_equal"] = value
                    candidate["adopted_probes"]["equal"]["visits"] = value
            for exchange in raw["raw_exchanges"]:
                if exchange["probe_id"] == "equal":
                    for info in exchange["move_infos"]:
                        info["visits"] = value
            return trace, raw

        for value, rejected in ((200, False), (30, False), (29, True), (0, True)):
            trace, raw = synchronized_equal(value)
            with self.subTest(problem_id=f5["problem_id"], synchronized_equal=value):
                errors = read_back(trace, raw)
                self.assertEqual(bool(errors), rejected, errors)

        clean = next(t for t in traces["traces_t8_1_r4_samples.jsonl"] if t["problem_id"] == "r1-stab-clean-control")
        for raw in (None, handoff[clean["problem_id"]]):
            forged = copy.deepcopy(clean)
            forged["tier2_branches"][0]["branch_stop_reason"] = "kInsufficientEvidence"
            with self.subTest(problem_id=clean["problem_id"], insufficient_estimated=raw is not None):
                self.assertTrue(read_back(forged, raw))

        other_problem = dict(handoff[f5["problem_id"]], problem_id="not-f5")
        self.assertTrue(read_back(f5, other_problem))
        no_equal = copy.deepcopy(handoff[f5["problem_id"]])
        no_equal["candidates"][0]["adopted_probes"].pop("equal")
        self.assertTrue(read_back(f5, no_equal))
        no_probes = copy.deepcopy(handoff[f5["problem_id"]])
        no_probes["candidates"][0]["adopted_probes"] = {}
        self.assertTrue(read_back(f5, no_probes))
        for field in ("input_sha256", "manifest_sha256"):
            missing = copy.deepcopy(handoff[f5["problem_id"]])
            del missing[field]
            with self.subTest(raw_missing=field):
                self.assertTrue(read_back(f5, missing))
        duplicate_candidate = copy.deepcopy(handoff[f5["problem_id"]])
        duplicate_candidate["candidates"].append(copy.deepcopy(duplicate_candidate["candidates"][0]))
        self.assertTrue(read_back(f5, duplicate_candidate))
        duplicate_query = copy.deepcopy(handoff[f5["problem_id"]])
        duplicate_query["raw_exchanges"].append(copy.deepcopy(duplicate_query["raw_exchanges"][0]))
        self.assertTrue(read_back(f5, duplicate_query))
        auxiliary_root = copy.deepcopy(handoff[f5["problem_id"]])
        auxiliary_root["candidates"][0]["adopted_probes"]["equal"]["query_id"] = "g2_ko_ans_equal_m2_r4_1_v800_hae224d8e"
        auxiliary_root["raw_exchanges"][3]["move_infos"] = [
            {"is_artificial_reply": False, "move": "ca", "pv": ["ca"], "raw_first_reply": None, "visits": 200}]
        self.assertTrue(read_back(f5, auxiliary_root))
        no_block = copy.deepcopy(handoff["r1-stab-strict-art"])
        del no_block["candidates"][0]["artificial_dependency_disposition"]
        art_for_compare = next(t for t in traces["traces_t8_1_r4_samples.jsonl"] if t["problem_id"] == "r1-stab-strict-art")
        self.assertTrue(read_back(art_for_compare, no_block))

        art = art_for_compare
        forged = copy.deepcopy(art)
        forged["query_diagnostics"][2]["history_path"] = [["B", "db"]]
        self.assertTrue(read_back(forged, handoff[art["problem_id"]]))

        raw_bad = copy.deepcopy(handoff["f5-ko-ok-007"])
        raw_bad["candidates"][1]["evaluated"] = True
        self.assertTrue(read_back(f5, raw_bad))
        for pid in ("i6-measured", "i6-null"):
            sample = next(t for t in traces["traces_t8_1_r4_legacy_samples.jsonl"] if t["problem_id"] == pid)
            self.assertEqual(read_back(sample, None), [])
            self.assertEqual(read_back(sample, handoff[pid]), [])

        for pid in ("i4-hist-1", "i4-hist-2", "i4-hist-3"):
            raw = handoff[pid]
            self.assertEqual(len(raw["raw_exchanges"]), 2)
            for exchange in raw["raw_exchanges"]:
                self.assertEqual(exchange["continuation_depth"], 0)
                for info in exchange["move_infos"]:
                    self.assertIsNone(info["raw_first_reply"])
        for pid, best_disposition in (("r4-multi-cand-partial-art", "none"),
                                      ("r4-multi-cand-partial-art-mixed", "secondary_ignored_legal_top")):
            candidates = handoff[pid]["candidates"]
            da = next(c for c in candidates if c["move"] == "da")
            db = next(c for c in candidates if c["move"] == "db")
            self.assertEqual(da["artificial_dependency_disposition"], "blocked_unresolved")
            self.assertEqual(db["artificial_dependency_disposition"], best_disposition)
            self.assertEqual(sum(c["section"] == "unchecked_candidates" for c in candidates), 353)
            for unchecked in candidates:
                if unchecked["section"] == "unchecked_candidates":
                    self.assertIs(unchecked["evaluated"], False)
                    self.assertEqual(unchecked["adopted_probes"], {})
                    self.assertEqual(unchecked["artificial_dependency_disposition"], "none")
        states = [q["queue_ms_state"] for record in handoff.values() for q in record["raw_exchanges"]]
        self.assertEqual(len(states), 89)
        self.assertEqual({state: states.count(state) for state in set(states)},
                         {"not_recorded": 15, "zero_queued": 73, "positive_queued": 1})
    def test_a_r5_inherited_pv_and_raw_first_reply_binding(self):
        bundle = SCRIPTS.parents[1] / "评审记录" / "v1.16-T8.1-角色A-R5"
        required = ["inputs_t8_1_r5.jsonl", "handoff_evidence_r5.jsonl", "traces_t8_1_r5_samples.jsonl",
                    "traces_t8_1_r5_legacy_samples.jsonl", "traces_t8_1_r5_supplemental.jsonl"]
        if any(not (bundle / name).is_file() for name in required):
            self.skipTest("role A T8.1 R5 handoff bundle not present in this checkout")
        for line in (bundle / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
            digest, _, relative = line.partition(" ")
            self.assertEqual(bc.sha256_file(bundle / relative.lstrip(" *")), digest, relative)
        inputs = {r["problem_id"]: r for r in (json.loads(line) for line in (bundle / "inputs_t8_1_r5.jsonl").read_text(
            encoding="utf-8").splitlines() if line.strip())}
        handoff = {r["problem_id"]: r for r in (json.loads(line) for line in (bundle / "handoff_evidence_r5.jsonl").read_text(
            encoding="utf-8").splitlines() if line.strip())}
        self.assertEqual(len(inputs), len(handoff), 31)
        traces = {}
        for filename in required[2:]:
            traces[filename] = [json.loads(line) for line in (bundle / filename).read_text(encoding="utf-8").splitlines() if line.strip()]
        self.assertEqual(sum(len(records) for records in traces.values()), 37)
        schema = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")

        def read_back(trace, raw=None):
            problem = inputs.get(trace["problem_id"]) or recover_input_for_trace(trace)
            self.assertIsNotNone(problem, trace["problem_id"])
            self.assertEqual(trace["input_sha256"], bc.input_sha256(problem, dict(trace["effective_budget"])))
            return list(schema.validate(trace)) + bc.verify_trajectory_record(
                trace, problem, dict(trace["effective_budget"]), None,
                require_complete_root_u=True, check_solution_sgf=True, raw_evidence=raw)

        for filename, records in traces.items():
            for trace in records:
                with self.subTest(file=filename, problem_id=trace["problem_id"]):
                    self.assertEqual(read_back(trace, handoff.get(trace["problem_id"])), [])

        for sidecar_name, trace_name, expected in (("query_perf_and_queue_r5.jsonl", "traces_t8_1_r5_samples.jsonl", 58),
                                                   ("query_perf_and_queue_r5_supplemental.jsonl", "traces_t8_1_r5_supplemental.jsonl", 81)):
            sidecar = [json.loads(line) for line in (bundle / sidecar_name).read_text(encoding="utf-8").splitlines() if line.strip()]
            flat = [(t["problem_id"], q) for t in traces[trace_name] for q in t["query_diagnostics"]]
            self.assertEqual(len(flat), expected)
            self.assertEqual(len(sidecar), expected)
            by_key = {(s["problem_id"], s["query_id"]): s for s in sidecar}
            self.assertEqual(len(by_key), expected)
            self.assertEqual({(pid, q["query_id"]) for pid, q in flat}, set(by_key))
            for pid, query in flat:
                other = by_key[(pid, query["query_id"])]
                for trace_key, sidecar_key in (("stage", "budget_stage"), ("probe_id", "probe_id"),
                                               ("visits", "visits"), ("elapsed_ms", "elapsed_ms"), ("queue_ms", "queue_ms")):
                    self.assertEqual(query[trace_key], other[sidecar_key], (pid, query["query_id"], trace_key))

        inherited = handoff["r5-stab-inherited-pv"]
        for adopted in inherited["candidates"][0]["adopted_probes"].values():
            self.assertIsNone(adopted["raw_first_reply"])
            self.assertEqual(adopted["effective_first_reply"], "ab")
            self.assertEqual(adopted["first_reply_source"], "inherited_from_prior_probe")
            self.assertTrue(adopted["pv_inherited"])
        inherited_art = handoff["r5-focus-refill-inherited-art-pv"]
        self.assertEqual(inherited_art["candidates"][0]["artificial_dependency_disposition"], "blocked_unresolved")
        for adopted in inherited_art["candidates"][0]["adopted_probes"].values():
            self.assertIsNone(adopted["raw_first_reply"])
            self.assertEqual(adopted["effective_first_reply"], "ea")
            self.assertTrue(adopted["effective_top_reply_is_artificial"])
        for pid, reply in (("r5-root-art-pv-blocked", "mb"), ("r5-root-pass-pv", "pass"),
                           ("r5-root-missing-head-pv", "pass"), ("r5-focus-refill-child-empty-pv", "ea"),
                           ("r5-hist-root-and-child-empty-pv", "ea")):
            adopted = next(iter(handoff[pid]["candidates"][0]["adopted_probes"].values()))
            self.assertEqual(adopted["raw_first_reply"], reply)
        unchecked = [candidate for record in handoff.values() for candidate in record["candidates"]
                     if candidate["section"] == "unchecked_candidates"]
        self.assertEqual(len(unchecked), 10922)
        for candidate in unchecked:
            self.assertIs(candidate["evaluated"], False)
            self.assertEqual(candidate["adopted_probes"], {})
            self.assertEqual(candidate["artificial_dependency_disposition"], "none")
        states = [q["queue_ms_state"] for record in handoff.values() for q in record["raw_exchanges"]]
        self.assertEqual({state: states.count(state) for state in set(states)},
                         {"not_recorded": 15, "zero_queued": 123, "positive_queued": 1})
        self.assertEqual(len(states), 139)

        for label, mutate in (
            ("unknown inherited source", lambda r: r["candidates"][0]["adopted_probes"]["strict"].update(
                inherited_from_query_id="missing-query")),
            ("inherited raw reply not null", lambda r: r["candidates"][0]["adopted_probes"]["strict"].update(
                raw_first_reply="ea")),
            ("effective artificial mismatch", lambda r: r["candidates"][0]["adopted_probes"]["strict"].update(
                effective_top_reply_is_artificial=False)),
        ):
            raw = copy.deepcopy(inherited_art)
            mutate(raw)
            trace = next(t for t in traces["traces_t8_1_r5_supplemental.jsonl"]
                         if t["problem_id"] == "r5-focus-refill-inherited-art-pv")
            with self.subTest(r5_mutation=label):
                self.assertTrue(read_back(trace, raw))
        root = next(t for t in traces["traces_t8_1_r5_supplemental.jsonl"] if t["problem_id"] == "r5-root-art-pv-blocked")
        raw = copy.deepcopy(handoff["r5-root-art-pv-blocked"])
        raw["candidates"][0]["adopted_probes"]["strict"]["raw_first_reply"] = "not-reply"
        self.assertTrue(read_back(root, raw))


if __name__ == "__main__":
    unittest.main()
