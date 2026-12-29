"""Shared helpers for bench/scripts (Python 3.10+ standard library only).

Contents: frozen enum vocabularies mirroring include/tsumego/v1, SGF coordinate utilities, a minimal
SGF reader for flat problem positions, D4 + color-swap canonical keys for isomorphism checks, budget
merging, the canonical input text behind ``input_sha256``, canonical JSON hashing behind
``manifest_sha256``, JSONL reading and the semantic read-back assertions for TrajectoryRecord.
"""
from __future__ import annotations

import decimal
import functools
import hashlib
import json
import math
import os
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterator

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
SCHEMA_DIR = REPO_ROOT / "bench" / "schemas"

BOARD_SIZE = 19
SGF_LETTERS = "abcdefghijklmnopqrs"

# ---- frozen vocabularies (include/tsumego/v1/problem_report.hpp) ---------------------------------
LIFE_STATUSES = ("kUnconditionalAlive", "kDefenderFavorableKo", "kSeki", "kDefenderUnfavorableKo", "kDead", "kUnknown")
DEFINED_LIFE_STATUSES = LIFE_STATUSES[:-1]
EVIDENCE_LEVELS = ("kUnresolved", "kEngineEstimated", "kRuleProven")
STOP_REASONS = (
    "kRuleTerminated", "kSearchConverged", "kBudgetExhausted", "kTimeout", "kCancelled", "kFramingUnsupported",
    "kEngineError", "kIncompleteHistory", "kInvalidHistory", "kAmbiguousGoal", "kInvalidProblemConfig",
)
FRAMING_ERRORS = ("kRoiTooLarge", "kOpenLadderEscapeRisk", "kKoBankInfeasible", "kFrameInvariantFailed", "kHistoryFrameConflict")
HISTORY_ORIGINS = ("kSetupPosition", "kGameHistory", "kKoOnlyWithoutHistory")
HISTORY_ASSUMPTIONS = ("kFreshSetup", "kVerifiedHistory", "kIncompleteKoOnly")
POLARITIES = ("kAuto", "kLive", "kKill")
RESOLVED_POLARITIES = POLARITIES[1:]
OBJECTIVE_MODES = ("kFindBestStatus", "kFindSatisfyingMove")
SURVIVAL_SEMANTICS = ("kLiveInZone", "kKeepOriginalChain")
PREFERENCE_ORDERS = ("kFavorableKoOverSeki", "kSekiOverKo")
# Leads within this of a score run's first entry compare equal in the ranker (kScoreEps in
# src/solver/ranker.cpp); bench/scripts/tests pins the two values to each other.
SCORE_LEAD_EPS = 1e-9
# solver_config.roi_tiebreak_conflict_policy as a pre_blind engine manifest freezes it.
ROI_TIEBREAK_CONFLICT_POLICIES = ("kUseMean", "kSkipScoreKeyOnConflict")

# Mirrors QueryBudgetConfig defaults (include/tsumego/v1/problem_report.hpp); a frozen manifest's
# solver_config.default_budget replaces these for dataset validation and export.
DEFAULT_BUDGET: dict[str, int] = {
    "total_query_budget": 32,
    "max_focus_queries": 4,
    "max_tier2_queries": 20,
    "max_fallback_queries": 18,
    "min_candidate_visits": 30,
    "tier2_max_plies": 4,
    "timeout_ms": 5000,
}
BUDGET_KEYS = tuple(DEFAULT_BUDGET)
BUDGET_TOTAL_HARD_CAP = 64  # 高段档总额 64 为硬上限

FROZEN_ENGINE_VERSION = "1.18.2"
FROZEN_MODEL_NAME = "kata1-b18c384nbt-s9996604416-d4316597426"

COORD_RE = re.compile(r"^[a-s]{2}$")
MOVE_RE = re.compile(r"^([a-s]{2}|pass)$")
SHA256_RE = re.compile(r"^[0-9a-f]{64}$")


class DataError(Exception):
    """Malformed input: dataset, trajectory or manifest violates the exchange contract."""


# ---- coordinates -------------------------------------------------------------------------------
def coord_to_sgf(row: int, col: int) -> str:
    if not (0 <= row < BOARD_SIZE and 0 <= col < BOARD_SIZE):
        raise DataError(f"coordinate out of range: ({row},{col})")
    return SGF_LETTERS[col] + SGF_LETTERS[row]


_COORD_TO_POINT = {SGF_LETTERS[c] + SGF_LETTERS[r]: (r, c) for r in range(BOARD_SIZE) for c in range(BOARD_SIZE)}


def sgf_to_coord(text: str) -> tuple[int, int]:
    if isinstance(text, str):
        point = _COORD_TO_POINT.get(text)
        if point is not None:
            return point
    raise DataError(f"invalid SGF coordinate {text!r}")


def is_coord(text: Any) -> bool:
    return isinstance(text, str) and text in _COORD_TO_POINT


def is_move(text: Any) -> bool:
    return isinstance(text, str) and (text == "pass" or text in _COORD_TO_POINT)


def sorted_coords(points: Any) -> list[str]:
    """Sort by (row, col), not lexicographically (SGF letters are column-major)."""
    return [coord_to_sgf(r, c) for r, c in sorted(sgf_to_coord(p) for p in points)]


def d4_transforms() -> list:
    """The 8 symmetries of the square as (row, col) -> (row, col) functions."""
    n = BOARD_SIZE - 1
    return [
        lambda r, c: (r, c),
        lambda r, c: (c, n - r),
        lambda r, c: (n - r, n - c),
        lambda r, c: (n - c, r),
        lambda r, c: (r, n - c),
        lambda r, c: (n - r, c),
        lambda r, c: (c, r),
        lambda r, c: (n - c, n - r),
    ]


def opposite(color: str) -> str:
    return "W" if color == "B" else "B"


def _canonical_key(black: set, white: set, to_play: str, target: set) -> str:
    best: str | None = None
    for swap in (False, True):
        b, w = (white, black) if swap else (black, white)
        side = opposite(to_play) if swap else to_play
        for transform in d4_transforms():
            parts = [
                "B:" + ",".join(f"{r},{c}" for r, c in sorted(transform(*p) for p in b)),
                "W:" + ",".join(f"{r},{c}" for r, c in sorted(transform(*p) for p in w)),
                "X:" + side,
                "T:" + ",".join(f"{r},{c}" for r, c in sorted(transform(*p) for p in target)),
            ]
            key = ";".join(parts)
            if best is None or key < best:
                best = key
    assert best is not None
    return best


def isomorphism_key(black: set, white: set, to_play: str, target: set) -> str:
    """Canonical key over 8 D4 transforms x {identity, color swap (stones + side to move)}.

    Any two problems with equal keys are isomorphic variants. History is deliberately excluded
    (stricter): the same shape under any history counts as the same problem.
    """
    return _canonical_key(black, white, to_play, target)


def layout_key(black: set, white: set, to_play: str) -> str:
    """Shape only (no target): used to report same-board-different-target near duplicates."""
    return _canonical_key(black, white, to_play, set())


# ---- minimal SGF reader -----------------------------------------------------------------------
class SgfSyntaxError(DataError):
    pass


@dataclass
class SgfProp:
    ident: str
    values: list[str]


@dataclass
class SgfNodeLite:
    props: list[SgfProp]
    children: list["SgfNodeLite"] = field(default_factory=list)

    def get(self, ident: str) -> list[str]:
        for prop in self.props:
            if prop.ident == ident:
                return prop.values
        return []


def parse_sgf(text: str) -> tuple[SgfNodeLite, int]:
    """Parse one SGF game tree. Returns (root, total node count). Raises SgfSyntaxError."""
    pos = 0
    total = 0

    def skip_ws() -> None:
        nonlocal pos
        while pos < len(text) and text[pos].isspace():
            pos += 1

    def parse_tree() -> SgfNodeLite:
        nonlocal pos, total
        skip_ws()
        if pos >= len(text) or text[pos] != "(":
            raise SgfSyntaxError(f"expected '(' at offset {pos}")
        pos += 1
        root: SgfNodeLite | None = None
        current: SgfNodeLite | None = None
        while True:
            skip_ws()
            if pos >= len(text):
                raise SgfSyntaxError("unterminated game tree")
            ch = text[pos]
            if ch == ";":
                pos += 1
                node = SgfNodeLite(props=[])
                total += 1
                if root is None:
                    root = node
                else:
                    current.children.append(node)  # type: ignore[union-attr]
                current = node
                skip_ws()
                while pos < len(text) and (text[pos].isalpha() or text[pos].isupper()):
                    start = pos
                    while pos < len(text) and text[pos].isalpha():
                        pos += 1
                    ident = text[start:pos].upper()
                    if not ident:
                        raise SgfSyntaxError(f"empty property identifier at offset {start}")
                    skip_ws()
                    values: list[str] = []
                    while pos < len(text) and text[pos] == "[":
                        pos += 1
                        buf: list[str] = []
                        closed = False
                        while pos < len(text):
                            c = text[pos]
                            if c == "\\":
                                pos += 1
                                if pos < len(text):
                                    escaped = text[pos]
                                    buf.append("" if escaped == "\n" else escaped)
                                    pos += 1
                                continue
                            if c == "]":
                                pos += 1
                                closed = True
                                break
                            buf.append(c)
                            pos += 1
                        if not closed:
                            raise SgfSyntaxError("unterminated property value")
                        values.append("".join(buf))
                        skip_ws()
                    if not values:
                        raise SgfSyntaxError(f"property {ident} has no value")
                    current.props.append(SgfProp(ident=ident, values=values))
                    skip_ws()
            elif ch == "(":
                if root is None:
                    raise SgfSyntaxError("nested tree before any node")
                current.children.append(parse_tree())  # type: ignore[union-attr]
            elif ch == ")":
                pos += 1
                if root is None:
                    raise SgfSyntaxError("empty game tree")
                return root
            else:
                raise SgfSyntaxError(f"unexpected character {ch!r} at offset {pos}")

    root = parse_tree()
    skip_ws()
    if pos != len(text):
        raise SgfSyntaxError(f"trailing content at offset {pos}")
    return root, total


@dataclass
class Position:
    board_size: int
    to_play: str
    black: set[tuple[int, int]]
    white: set[tuple[int, int]]


def _position_from_node(node: SgfNodeLite, *, allow_moves: bool) -> Position:
    size = 19
    sz = node.get("SZ")
    if sz:
        if re.fullmatch(r"[0-9]+", sz[0]) is None:
            raise DataError(f"SZ must be an integer, got {sz[0]!r}")
        size = int(sz[0])
    pl = node.get("PL")
    if not pl or pl[0] not in ("B", "W"):
        raise DataError("PL[B] or PL[W] is required (side to move)")
    if size != BOARD_SIZE:
        raise DataError(f"board size {size} is unsupported, only 19 is accepted (kInvalidProblemConfig)")
    if not allow_moves and (node.get("B") or node.get("W")):
        raise DataError("flat problem SGF must not contain B/W move properties")
    occupied: dict[tuple[int, int], str] = {}
    for ident, color in (("AB", "B"), ("AW", "W")):
        for value in node.get(ident):
            if value == "" or not is_coord(value):
                raise DataError(f"{ident} contains an invalid coordinate {value!r} (SGF two-letter aa..ss expected)")
            r, c = sgf_to_coord(value)
            if occupied.setdefault((r, c), color) != color:
                raise DataError(f"{coord_to_sgf(r, c)} is listed as both a black and a white stone")
    for value in node.get("AE"):
        if value and is_coord(value):
            occupied.pop(sgf_to_coord(value), None)
    black = {p for p, color in occupied.items() if color == "B"}
    white = {p for p, color in occupied.items() if color == "W"}
    return Position(board_size=size, to_play=pl[0], black=black, white=white)


def position_from_flat_sgf(text: str) -> Position:
    """Parse a flat problem position: exactly one node, setup properties only, SZ 19, PL required."""
    root, total = parse_sgf(text)
    if total != 1 or root.children:
        raise DataError("flat problem SGF must contain exactly one node (no move nodes or variations)")
    return _position_from_node(root, allow_moves=False)


# ---- problems ----------------------------------------------------------------------------------
@dataclass
class ProblemView:
    problem_id: str
    position: Position
    history_origin: str
    pre_moves: list[list[str]]
    base_position: Position | None
    initial_ko_point: tuple[int, int] | None
    target_coord: tuple[int, int] | None
    target_zone: set[tuple[int, int]]


def _check_colored_moves(moves: Any, label: str) -> list[list[str]]:
    out: list[list[str]] = []
    for item in moves:
        color, move = item
        if not is_move(move):
            raise DataError(f"{label} contains invalid move {move!r}")
        out.append([color, move])
    return out


def _chain_at(position: Position, point: tuple[int, int]) -> set[tuple[int, int]]:
    same = position.black if point in position.black else position.white if point in position.white else set()
    chain = {point}
    stack = [point]
    while stack:
        r, c = stack.pop()
        for nr, nc in ((r - 1, c), (r + 1, c), (r, c - 1), (r, c + 1)):
            if (nr, nc) in same and (nr, nc) not in chain:
                chain.add((nr, nc))
                stack.append((nr, nc))
    return chain


def problem_view(record: dict[str, Any]) -> ProblemView:
    """Build a ProblemView from a schema-valid problem record; raises DataError on semantic faults."""
    position = position_from_flat_sgf(record["sgf"])
    origin = record["history_origin"]
    pre_moves: list[list[str]] = []
    base_position: Position | None = None
    initial_ko: tuple[int, int] | None = None
    if origin == "kGameHistory":
        pre_moves = _check_colored_moves(record["pre_moves"], "pre_moves")
        base_position = position_from_flat_sgf(record["history_base_board"]) if "history_base_board" in record \
            else Position(board_size=19, to_play="B", black=set(), white=set())
        if pre_moves[0][0] != base_position.to_play:
            raise DataError("pre_moves must start with the side to move of history_base_board")
        for prev, nxt in zip(pre_moves, pre_moves[1:]):
            if prev[0] == nxt[0]:
                raise DataError("pre_moves colors must alternate")
        if pre_moves[-1][0] == position.to_play:
            raise DataError("the last pre_move must be played by the opponent of the side to move")
    elif origin == "kKoOnlyWithoutHistory":
        initial_ko = sgf_to_coord(record["initial_ko_point"])
        if initial_ko in position.black or initial_ko in position.white:
            raise DataError("initial_ko_point must be an empty point")
    target_coord = sgf_to_coord(record["target_coord"]) if "target_coord" in record else None
    if target_coord is not None and target_coord not in position.black and target_coord not in position.white:
        raise DataError("target_coord must point to a stone (an empty target is kInvalidProblemConfig)")
    target_zone = {sgf_to_coord(p) for p in record.get("target_zone", [])}
    if target_coord is not None and target_zone:
        chain = _chain_at(position, target_coord)
        if not (chain & target_zone):
            raise DataError("target_coord chain and target_zone are disjoint (kInvalidProblemConfig)")
    return ProblemView(
        problem_id=record["problem_id"], position=position, history_origin=origin, pre_moves=pre_moves,
        base_position=base_position, initial_ko_point=initial_ko, target_coord=target_coord, target_zone=target_zone,
    )


_NEIGHBORS: dict[tuple[int, int], tuple[tuple[int, int], ...]] = {
    (r, c): tuple(p for p in ((r - 1, c), (r + 1, c), (r, c - 1), (r, c + 1)) if 0 <= p[0] < BOARD_SIZE and 0 <= p[1] < BOARD_SIZE)
    for r in range(BOARD_SIZE) for c in range(BOARD_SIZE)
}


def _has_liberty(chain: set[tuple[int, int]], occupied: set[tuple[int, int]]) -> bool:
    return any(nb not in occupied for p in chain for nb in _NEIGHBORS[p])


def _chain_from(pos: Position, start: tuple[int, int]) -> set[tuple[int, int]]:
    same = pos.black if start in pos.black else pos.white
    chain = {start}
    stack = [start]
    while stack:
        for nb in _NEIGHBORS[stack.pop()]:
            if nb in same and nb not in chain:
                chain.add(nb)
                stack.append(nb)
    return chain


def replay_move(pos: Position, seen: set, color: str, move: str) -> Position:
    """Replay one original-board move with positional superko (chinese-ogs KO_POSITIONAL). Pass is exempt."""
    if color != pos.to_play:
        raise DataError(f"wrong player for {color}[{move}]")
    nxt = Position(BOARD_SIZE, opposite(color), pos.black.copy(), pos.white.copy())
    if move == "pass":
        return nxt
    point = sgf_to_coord(move)
    if point in pos.black or point in pos.white:
        raise DataError(f"occupied move {move}")

    own, enemy = (nxt.black, nxt.white) if color == "B" else (nxt.white, nxt.black)
    own.add(point)
    occupied = nxt.black | nxt.white
    for nb in _NEIGHBORS[point]:
        if nb in enemy:
            chain = _chain_from(nxt, nb)
            if not _has_liberty(chain, occupied):
                enemy.difference_update(chain)
                occupied.difference_update(chain)
    if not _has_liberty(_chain_from(nxt, point), occupied):
        raise DataError(f"suicide at {move}")
    key = (frozenset(nxt.black), frozenset(nxt.white))
    if key in seen:
        raise DataError(f"positional superko at {move}")
    seen.add(key)
    return nxt


def _move_sort_key(move: str) -> tuple[int, int]:
    if move == "pass":
        return (BOARD_SIZE, 0)
    return sgf_to_coord(move)


@functools.lru_cache(maxsize=2048)
def _legal_root_moves_cached(black, white, to_play: str, origin: str, pre_moves: tuple,
                            base_to_play: str | None, base_black, base_white,
                            initial_ko: tuple[int, int] | None) -> frozenset[str]:
    if origin == "kGameHistory":
        pos = Position(BOARD_SIZE, base_to_play or "B", set(base_black), set(base_white))
        seen = {(frozenset(pos.black), frozenset(pos.white))}
        for color, move in pre_moves:
            pos = replay_move(pos, seen, color, move)
        expected = Position(BOARD_SIZE, to_play, set(black), set(white))
        if pos != expected:
            raise DataError("pre_moves replay does not match the final board and PL")
    else:
        pos = Position(BOARD_SIZE, to_play, set(black), set(white))
        seen = {(frozenset(pos.black), frozenset(pos.white))}
    occupied = pos.black | pos.white
    legal = {"pass"}
    for r in range(BOARD_SIZE):
        for c in range(BOARD_SIZE):
            pt = (r, c)
            if pt in occupied or (initial_ko is not None and pt == initial_ko):
                continue
            move = coord_to_sgf(r, c)
            try:
                replay_move(pos, set(seen), pos.to_play, move)
            except DataError:
                continue
            legal.add(move)
    return frozenset(legal)


def legal_root_moves(view: ProblemView) -> set[str]:
    """All legal original-board root moves U (including pass) under chinese-ogs positional superko.

    Raises DataError when kGameHistory pre_moves do not replay to the stated board and side to move.
    """
    return set(_legal_root_moves_cached(
        frozenset(view.position.black), frozenset(view.position.white), view.position.to_play,
        view.history_origin, tuple((c, m) for c, m in view.pre_moves),
        view.base_position.to_play if view.base_position else None,
        frozenset(view.base_position.black) if view.base_position else frozenset(),
        frozenset(view.base_position.white) if view.base_position else frozenset(),
        view.initial_ko_point))


def check_catalog_labels(catalog: dict[str, Any], views: dict[str, ProblemView] | None = None) -> None:
    """Label rules for schema-validated catalogs. With views, also checks gold moves and key responses replay."""
    for entry in catalog["problems"]:
        pid = entry["problem_id"]
        moves = entry["accepted_first_moves"]
        if len({m["move"] for m in moves}) != len(moves):
            raise DataError(f"{pid}: duplicate accepted move")
        is_root = "root_status" in entry
        if is_root and moves:
            raise DataError(f"{pid}: root_status entry must have an empty accepted_first_moves list")
        if entry["group"] == "sente_score" and not is_root and (not moves or any(
                m.get("sente") is None or m.get("score_order") is None for m in moves)):
            raise DataError(f"{pid}: missing sente/score order labels")
        if views is not None and pid in views:
            view = views[pid]
            history = replay_history(view)
            if not is_root:
                u = legal_root_moves(view)
                for m in moves:
                    if m["move"] not in u:
                        raise DataError(f"{pid}: accepted first move {m['move']!r} is not a legal root move on the input")
            for m in moves:
                replies = m.get("key_responses") or []
                if not replies:
                    continue
                seen = set(history)
                pos = replay_move(view.position, seen, view.position.to_play, m["move"])
                expected_color = opposite(view.position.to_play)
                last_two = [m["move"]]
                for index, cm in enumerate(replies):
                    if not isinstance(cm, list) or len(cm) != 2 or cm[0] not in ("B", "W"):
                        raise DataError(f"{pid}: invalid key_responses entry at {index}")
                    c, mv = cm
                    if c != expected_color:
                        raise DataError(f"{pid}: key_responses colors must alternate starting with {expected_color}")
                    if last_two == ["pass", "pass"]:
                        raise DataError(f"{pid}: key_responses has a move after two passes")
                    pos = replay_move(pos, seen, c, mv)
                    expected_color = opposite(expected_color)
                    last_two = (last_two + [mv])[-2:]
    if catalog["dataset"] == "blind_500":
        counts = {}
        for entry in catalog["problems"]:
            group = entry["group"]
            counts[group] = counts.get(group, 0) + 1
        if counts != {"basic_life_kill": 200, "ko_seki": 100, "sente_score": 80, "advanced": 120}:
            raise DataError("blind_500 must have the frozen 200/100/80/120 group sizes")


def replay_history(view: ProblemView) -> set:
    pos = view.base_position or view.position
    seen = {(frozenset(pos.black), frozenset(pos.white))}
    for color, move in view.pre_moves:
        pos = replay_move(pos, seen, color, move)
    if pos != view.position:
        raise DataError("pre_moves replay does not match the final board and PL")
    return seen


def _check_solution_marks(node: SgfNodeLite) -> None:
    for prop in node.props:
        if prop.ident in ("SQ", "TR", "MA"):
            for value in prop.values:
                if not is_coord(value):
                    raise DataError(f"{prop.ident} contains invalid SGF coordinate {value!r}")
            if len(set(prop.values)) != len(prop.values):
                raise DataError(f"duplicate coordinate within {prop.ident}")
        elif prop.ident == "LB":
            seen: set[str] = set()
            for value in prop.values:
                coord, sep, _text = value.partition(":")
                if not sep or not is_coord(coord):
                    raise DataError(f"LB value {value!r} must have '<coord>:<text>' format")
                if coord in seen:
                    raise DataError(f"duplicate LB coordinate {coord}")
                seen.add(coord)


def solution_lines(view: ProblemView, sgf: str) -> list[list[list[str]]]:
    """Validate every variation against the original position and its full history.

    SGF pass follows src/common/sgf_codec.cpp on 19x19: empty ``B[]``/``W[]`` and legacy ``B[tt]``/``W[tt]``.
    """
    root, _ = parse_sgf(sgf)
    if _position_from_node(root, allow_moves=False) != view.position:
        raise DataError("solution SGF root differs from the problem")
    _check_solution_marks(root)
    seen = replay_history(view)
    pending = [(node, view.position, seen, [], []) for node in reversed(root.children)]
    lines = []
    while pending:
        node, pos, history, prefix, last_moves = pending.pop()
        if any(node.get(prop) for prop in ("AB", "AW", "AE", "PL", "SZ")):
            raise DataError("setup or PL inside a solution variation")
        _check_solution_marks(node)
        moves = [(p.ident, m) for p in node.props if p.ident in ("B", "W") for m in p.values]
        if len(moves) != 1:
            raise DataError("expected one move per solution node")
        color, raw_move = moves[0]
        if raw_move in ("", "tt"):
            move = "pass"
        elif is_coord(raw_move):
            move = raw_move
        else:
            raise DataError(f"invalid solution SGF move {raw_move!r}")
        if not prefix and view.initial_ko_point is not None and move == coord_to_sgf(*view.initial_ko_point):
            raise DataError("solution violates initial ko")
        if last_moves == ["pass", "pass"]:
            raise DataError("move after two passes")
        branch = history.copy()
        nxt = replay_move(pos, branch, color, move)
        line = prefix + [[color, move]]
        next_last = (last_moves + [move])[-2:]
        if not node.children:
            lines.append(line)
        pending.extend((child, nxt, branch, line, next_last) for child in reversed(node.children))
    return lines


def synthesized_local_target_zone(view: ProblemView) -> set[tuple[int, int]]:
    """Python equivalent of topology_analyzer.cpp SynthesizeLocalTargetZone for an explicit target_coord."""
    if view.target_coord is None:
        return set(view.target_zone)
    pos = view.position
    occupied = pos.black | pos.white
    target = _chain_at(pos, view.target_coord)
    defender = pos.black if view.target_coord in pos.black else pos.white
    attacker = pos.white if defender is pos.black else pos.black

    def liberties(chain: set[tuple[int, int]]) -> set[tuple[int, int]]:
        return {nb for point in chain for nb in _NEIGHBORS[point] if nb not in occupied}

    zone = target | liberties(target)
    empty_regions: list[set[tuple[int, int]]] = []
    unseen = set((r, c) for r in range(BOARD_SIZE) for c in range(BOARD_SIZE)) - occupied
    open_exterior: set[tuple[int, int]] = set()
    while unseen:
        seed = unseen.pop()
        region = {seed}
        stack = [seed]
        while stack:
            for nb in _NEIGHBORS[stack.pop()]:
                if nb in unseen:
                    unseen.remove(nb)
                    region.add(nb)
                    stack.append(nb)
        empty_regions.append(region)
        if len(region) >= 25:
            open_exterior.update(region)
    for region in empty_regions:
        if len(region) >= 25:
            continue
        border = {nb for point in region for nb in _NEIGHBORS[point] if nb in defender}
        if border & target:
            zone.update(region)
    seen_chains: set[tuple[int, int]] = set()
    for point in sorted(attacker):
        if point in seen_chains:
            continue
        chain = _chain_from(pos, point)
        seen_chains.update(chain)
        libs = liberties(chain)
        if not libs & open_exterior and len(chain) <= 8 and len(libs) <= 3 \
                and any(nb in zone for stone in chain for nb in _NEIGHBORS[stone]):
            zone.update(chain | libs)
    return zone


def target_chain_points(view: ProblemView) -> set[tuple[int, int]]:
    """Whole-chain target points used by D4 + color-swap isomorphism keys (D10 / K6)."""
    pos = view.position
    occupied = pos.black | pos.white
    target: set[tuple[int, int]] = set()
    if view.target_coord is not None:
        return _chain_at(pos, view.target_coord)
    for point in view.target_zone:
        if point in occupied:
            target.update(_chain_at(pos, point))
    if not target and view.target_zone:
        target.update(view.target_zone)
    return target


def problem_keys(view: ProblemView) -> tuple[str, str]:
    """(isomorphism key, layout-only key) for a problem, keyed on whole target chains."""
    pos = view.position
    return (isomorphism_key(pos.black, pos.white, pos.to_play, target_chain_points(view)),
            layout_key(pos.black, pos.white, pos.to_play))


def translation_key(view: ProblemView) -> str:
    """Pure-translation layout+whole-target key (no D4 rotation/reflection), a review lead only (D10).

    Two shapes related by a shift without rotation or reflection share this key. Translation can change
    edge/corner semantics, so callers must report groups for review rather than treat them as collisions.
    """
    pos = view.position
    stones = sorted(pos.black | pos.white)
    if not stones:
        return "empty"
    anchor_r = min(r for r, _ in stones)
    anchor_c = min(c for _, c in stones)
    target = target_chain_points(view)

    def rel(points: set[tuple[int, int]]) -> str:
        return ",".join(f"{r - anchor_r},{c - anchor_c}" for r, c in sorted(points))

    return f"B:{rel(pos.black)};W:{rel(pos.white)};X:{pos.to_play};T:{rel(target)}"


def effective_budget(record: dict[str, Any], defaults: dict[str, int] | None = None) -> dict[str, int]:
    """Frozen defaults, overridden field by field by the record's explicit ``budget`` object."""
    out = dict(defaults or DEFAULT_BUDGET)
    out.update(record.get("budget") or {})
    return out


def canonical_input_text(record: dict[str, Any], defaults: dict[str, int] | None = None) -> str:
    """Canonical text of the normalized effective input; sha256 of its UTF-8 bytes is ``input_sha256``.

    Lines are ``key=value`` joined by LF, every line LF-terminated, keys in the fixed order below.
    Optional keys appear only when applicable. The C++ importers (T5.1/T6.1) implement the identical
    function; bench/scripts/tests/test_trace_contract.py pins a vector for cross-language checks.
    """
    view = problem_view(record)
    pos = view.position

    def stones(points: set[tuple[int, int]]) -> str:
        return ",".join(coord_to_sgf(r, c) for r, c in sorted(points))

    lines = [
        f"board_size={pos.board_size}",
        f"to_play={pos.to_play}",
        f"black={stones(pos.black)}",
        f"white={stones(pos.white)}",
        f"history_origin={view.history_origin}",
    ]
    if view.history_origin == "kGameHistory":
        base = view.base_position
        assert base is not None
        lines += [
            f"base_to_play={base.to_play}",
            f"base_black={stones(base.black)}",
            f"base_white={stones(base.white)}",
            "pre_moves=" + ",".join(f"{c}:{m}" for c, m in view.pre_moves),
        ]
    elif view.history_origin == "kKoOnlyWithoutHistory":
        lines.append("initial_ko_point=" + coord_to_sgf(*view.initial_ko_point))  # type: ignore[arg-type]
    if view.target_coord is not None:
        lines.append("target_coord=" + coord_to_sgf(*view.target_coord))
    if view.target_zone:
        lines.append("target_zone=" + stones(view.target_zone))
    lines += [
        f"polarity={record.get('polarity', 'kAuto')}",
        f"survival_semantics={record.get('survival_semantics', 'kLiveInZone')}",
        f"objective_mode={record.get('objective_mode', 'kFindBestStatus')}",
    ]
    if record.get("objective_mode") == "kFindSatisfyingMove":
        lines.append("acceptable_statuses=" + "|".join(sorted(record["acceptable_statuses"])))
    lines += [
        f"preference_order={record.get('preference_order', 'kFavorableKoOverSeki')}",
        f"optimize_sente_and_score={'true' if record.get('optimize_sente_and_score', True) else 'false'}",
    ]
    budget = effective_budget(record, defaults)
    if set(budget) != set(BUDGET_KEYS) or any(type(v) is not int for v in budget.values()):
        raise DataError("effective budget fields must be the seven integer-literal budget values")
    lines += [f"budget.{key}={budget[key]}" for key in BUDGET_KEYS]
    return "\n".join(lines) + "\n"


def input_sha256(record: dict[str, Any], defaults: dict[str, int] | None = None) -> str:
    return sha256_bytes(canonical_input_text(record, defaults).encode("utf-8"))


# ---- hashing -----------------------------------------------------------------------------------
def os_path_key(path: str | Path) -> str:
    """Canonical path key for collision guards (case-folded on Windows)."""
    return os.path.normcase(str(Path(path).resolve()))


def same_file_identity(a: str | Path, b: str | Path) -> bool:
    """Compare normalized paths first, then device/inode identity for hard-link and alias paths."""
    if os_path_key(a) == os_path_key(b):
        return True
    try:
        return os.path.samefile(a, b)
    except (FileNotFoundError, OSError):
        return False


def check_output_file_collisions(outputs: list[str | Path], protected: list[str | Path]) -> None:
    """Fail before creating, unlinking or writing any output that aliases an input or another output."""
    out_paths = [Path(p) for p in outputs]
    protected_paths = [Path(p) for p in protected]
    for output in out_paths:
        for source in protected_paths:
            if same_file_identity(output, source):
                raise DataError(f"output path {output} aliases protected input {source} by path or file identity")
    for index, output in enumerate(out_paths):
        for other in out_paths[index + 1:]:
            if same_file_identity(output, other):
                raise DataError(f"output paths {output} and {other} alias one another by path or file identity")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str | Path) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def canonical_number_text(value: int | float) -> str:
    """Canonical JSON number text, shared with the C++ loader (src/engine/canonical_json.cpp).

    Integers print as-is. Floats print their shortest round-trip digits expanded to plain decimal
    notation, always with a fraction part: 2.0, 0.35, 0.00001, 10000000000000000.0. No exponent
    notation, because printf-style and repr-style formatters disagree on when to switch to it.
    """
    if isinstance(value, bool):
        raise DataError("booleans are not numbers")
    if isinstance(value, int):
        if not -(2 ** 63) <= value < 2 ** 63:
            raise DataError(f"integer {value} is outside the int64 range")
        return str(value)
    if not math.isfinite(value):
        raise DataError(f"non-finite number {value!r} is not allowed")
    text = format(decimal.Decimal(repr(value)), "f")
    return text if "." in text else text + ".0"


# Cross-language vectors: tests/engine/manifest_loader_test.cpp asserts the same texts in C++.
CANONICAL_NUMBER_VECTORS: tuple[tuple[int | float, str], ...] = (
    (0, "0"), (-5, "-5"), (1000000000, "1000000000"),
    (0.0, "0.0"), (-0.0, "-0.0"), (2.0, "2.0"), (100.0, "100.0"), (3.5, "3.5"),
    (0.1, "0.1"), (0.08, "0.08"), (0.35, "0.35"), (0.55, "0.55"), (0.65, "0.65"),
    (0.30000000000000004, "0.30000000000000004"),
    (1e-05, "0.00001"), (5e-324, "0." + "0" * 323 + "5"),
    (1e15, "1000000000000000.0"), (1e16, "10000000000000000.0"), (1e21, "1000000000000000000000.0"),
    (1234567890123456.0, "1234567890123456.0"),
)


def _canonical_json(value: Any, out: list[str]) -> None:
    if value is None:
        out.append("null")
    elif value is True:
        out.append("true")
    elif value is False:
        out.append("false")
    elif isinstance(value, (int, float)):
        out.append(canonical_number_text(value))
    elif isinstance(value, str):
        out.append(json.dumps(value, ensure_ascii=False))
    elif isinstance(value, dict):
        for key in value:
            if not isinstance(key, str):
                raise DataError(f"object keys must be strings, got {type(key).__name__}")
        out.append("{")
        for index, key in enumerate(sorted(value)):  # str comparison = code point order
            out.append(("," if index else "") + json.dumps(key, ensure_ascii=False) + ":")
            _canonical_json(value[key], out)
        out.append("}")
    elif isinstance(value, (list, tuple)):
        out.append("[")
        for index, item in enumerate(value):
            out.append(("," if index else ""))
            _canonical_json(item, out)
        out.append("]")
    else:
        raise DataError(f"{type(value).__name__} is not JSON-serializable")


def canonical_json_bytes(value: Any) -> bytes:
    """Canonical JSON: keys sorted by code point, no insignificant whitespace, non-ASCII kept raw,
    numbers per canonical_number_text."""
    out: list[str] = []
    _canonical_json(value, out)
    return "".join(out).encode("utf-8")


def manifest_self_hash(manifest: dict[str, Any]) -> str:
    return sha256_bytes(canonical_json_bytes({k: v for k, v in manifest.items() if k != "manifest_sha256"}))


# ---- engine manifest semantics (shared by validate_dataset / manifest_tool / score_benchmark) ------
# manifest key -> the config member it feeds (T0.3 "冻结配置映射").
CONFIG_MAPPING = {
    "max_roi_area": "framing.max_roi_area",
    "komi_alpha": "framing.komi_alpha",
    "closed_roi_margin": "SolverConfig::closed_roi_margin",
    "semi_open_roi_margin_min": "SolverConfig::semi_open_roi_margin_min",
    "semi_open_roi_margin_max": "SolverConfig::semi_open_roi_margin_max",
    "theta_unconditional_alive": "SolverConfig::theta_unconditional_alive",
    "theta_unconditional_dead": "SolverConfig::theta_unconditional_dead",
    "theta_ko_alive": "SolverConfig::theta_ko_alive",
    "theta_ko_dead": "SolverConfig::theta_ko_dead",
    "theta_dame_neutral": "SolverConfig::theta_dame_neutral",
    "probe_stability_max_diff": "SolverConfig::probe_stability_max_diff",
    "suboptimal_score_gap": "SolverConfig::suboptimal_score_gap",
    "ko_swing_alpha": "SolverConfig::ko_swing_alpha",
    "sente_dame_enabled": "SolverConfig::enable_neutral_sente_dame_test",
    "roi_tiebreak_conflict_policy": "SolverConfig::roi_tiebreak_conflict_policy",
    "max_visits": "SolverConfig::default_max_visits",
    "allow_until_depth": "SolverConfig::allow_until_depth",
    "override_settings": "KataGoOverrideSettings",
    "default_budget": "SolverConfig::default_budget",
}

# M0 header defaults (include/tsumego/v1/solver_config.hpp), used when a manifest has no solver_config.
DEFAULT_SOLVER_CONFIG: dict[str, Any] = {
    "theta_unconditional_alive": 0.65,
    "theta_unconditional_dead": -0.65,
    "theta_ko_alive": 0.60,
    "theta_ko_dead": -0.60,
    "theta_dame_neutral": 0.35,
    "probe_stability_max_diff": 0.10,
    "suboptimal_score_gap": 0.60,
    "ko_swing_alpha": 2.0,
    "closed_roi_margin": 2,
    "semi_open_roi_margin_min": 3,
    "semi_open_roi_margin_max": 4,
    "max_roi_area": 64,
    "komi_alpha": 0.55,
    "sente_dame_enabled": True,
    "roi_tiebreak_conflict_policy": "kUseMean",
    "max_visits": 800,
    "allow_until_depth": 1000000000,
    "override_settings": {
        "wideRootNoise": 0.08,
        "rootPolicyTemperature": None,
        "rootFpuReductionMax": None,
        "rootNumSymmetriesToSample": None,
    },
    "default_budget": dict(DEFAULT_BUDGET),
    "budget_presets": {"regular_total_query_budget": 32, "advanced_total_query_budget": 64},
}


def effective_config_from_manifest(manifest: dict[str, Any]) -> dict[str, Any]:
    """Effective framing + solver config: M0 defaults overridden by manifest.solver_config."""
    out = {k: (dict(v) if isinstance(v, dict) else v) for k, v in DEFAULT_SOLVER_CONFIG.items()}
    for key, value in (manifest.get("solver_config") or {}).items():
        if key in out:
            out[key] = dict(value) if isinstance(value, dict) else value
    return out


def check_manifest_semantics(manifest: dict[str, Any]) -> list[str]:
    """Cross-field rules that JSON Schema cannot express. Returns violations (empty = consistent)."""
    errors: list[str] = []
    engine = manifest.get("engine", {})
    model = manifest.get("model", {})
    platform = manifest.get("platform", {})
    analysis = manifest.get("analysis_config", {})
    solver = manifest.get("solver_config") or {}
    version = engine.get("version", "")

    source = engine.get("source", {})
    kind = source.get("kind")
    if kind == "release_asset":
        url = source.get("url", "")
        asset = url.rsplit("/", 1)[-1]
        if f"/download/v{version}/" not in url or f"-v{version}-" not in asset:
            errors.append(f"engine.source.url must point at the official v{version} release asset, got {url!r}")
        if not source.get("archive_sha256"):
            errors.append("release_asset source requires archive_sha256")
    elif kind == "source_build":
        commit = source.get("git_commit")
        if not (isinstance(commit, str) and re.fullmatch(r"[0-9a-f]{40}", commit)):
            errors.append("source_build source requires the full 40-hex git_commit")
        if source.get("git_tag") != f"v{version}":
            errors.append(f"source_build git_tag must be v{version}, got {source.get('git_tag')!r}")
        if not source.get("build_options"):
            errors.append("source_build source requires build_options")
    else:
        errors.append(f"engine.source.kind {kind!r} is not supported")
    backend = engine.get("backend")
    if backend == "tensorrt" and kind != "source_build":
        errors.append("TensorRT backend must be built from the v1.18.2 tag source (no official v1.18.2 TensorRT package exists)")
    if backend in ("metal", "eigen", "opencl-eigen") and kind != "source_build":
        errors.append(f"{backend} backend has no official v{version} release asset and must be a source_build")

    if model.get("name") != FROZEN_MODEL_NAME:
        errors.append(f"model.name must be the frozen phase-1 weight {FROZEN_MODEL_NAME}, got {model.get('name')!r}")
    if model.get("file") != f"{model.get('name')}.bin.gz":
        errors.append("model.file must be <model.name>.bin.gz")

    os_name = platform.get("os")
    expected_exe = "katago.exe" if os_name == "windows" else "katago"
    if engine.get("executable_file") != expected_exe:
        errors.append(f"engine.executable_file must be {expected_exe} on {os_name}")
    expected_triplet = {"windows": "x64-windows", "linux": "x64-linux", "macos": "arm64-osx"}.get(os_name)
    if platform.get("vcpkg_triplet") != expected_triplet:
        errors.append(f"platform.vcpkg_triplet must be {expected_triplet} on {os_name}")
    precision_of = {"true": "fp16", "false": "fp32", "auto": "auto"}
    if precision_of.get(analysis.get("precision_param")) != platform.get("precision"):
        errors.append("platform.precision must correspond to analysis_config.precision_param (true->fp16, false->fp32, auto->auto)")
    config_file = analysis.get("file", "")
    if re.match(r"^([A-Za-z]:|/|\\\\)", config_file) or ".." in config_file.split("/"):
        errors.append("analysis_config.file must be a relative path inside the tree (no absolute paths, no '..')")
    names = [dll["name"] for dll in platform.get("runtime_dlls", [])]
    if len(names) != len(set(names)):
        errors.append("platform.runtime_dlls has duplicate names")

    if solver:
        if solver["theta_ko_alive"] > solver["theta_unconditional_alive"]:
            errors.append("theta_ko_alive must not exceed theta_unconditional_alive")
        if solver["theta_ko_dead"] < solver["theta_unconditional_dead"]:
            errors.append("theta_ko_dead must not be below theta_unconditional_dead")
        if solver["semi_open_roi_margin_min"] > solver["semi_open_roi_margin_max"]:
            errors.append("semi_open_roi_margin_min must not exceed semi_open_roi_margin_max")
        if solver["default_budget"]["min_candidate_visits"] > solver["max_visits"]:
            errors.append("default_budget.min_candidate_visits must not exceed max_visits")
        presets = solver["budget_presets"]
        if not (solver["default_budget"]["total_query_budget"] <= presets["advanced_total_query_budget"]):
            errors.append("default_budget.total_query_budget must not exceed the advanced preset")
        if presets["regular_total_query_budget"] > presets["advanced_total_query_budget"]:
            errors.append("regular_total_query_budget must not exceed advanced_total_query_budget")

    if manifest.get("manifest_sha256") != manifest_self_hash(manifest):
        errors.append("manifest_sha256 does not match the recomputed self hash")
    return errors


# ---- JSONL -------------------------------------------------------------------------------------
def _reject_constant(name: str) -> Any:
    raise DataError(f"non-finite JSON constant {name} is not allowed")


def _finite_float(text: str) -> Any:
    """json.loads calls this for every number written with a fraction or an exponent. One that overflows the
    range of a double (1e999) is not a finite number either, and is refused where it stands."""
    value = float(text)
    if not math.isfinite(value):
        raise ValueError(f"number {text} is not finite")
    return value


def load_json_file(path: Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8"), parse_constant=_reject_constant, parse_float=_finite_float)


def parse_jsonl_bytes(data: bytes, label: str) -> Iterator[tuple[int, str, dict[str, Any]]]:
    """Yield (line_no, raw_line_without_eol, object) from already-read bytes.

    Refuses BOM, blank lines, invalid UTF-8, non-finite constants and floats overflowing a double."""
    if data.startswith(b"\xef\xbb\xbf"):
        raise DataError(f"{label}: UTF-8 BOM is not allowed")
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise DataError(f"{label}: not valid UTF-8 ({exc})") from exc
    lines = text.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    for number, raw in enumerate(lines, 1):
        line = raw[:-1] if raw.endswith("\r") else raw
        if not line.strip():
            raise DataError(f"{label}:{number}: blank line")
        try:
            obj = json.loads(line, parse_constant=_reject_constant, parse_float=_finite_float)
        except json.JSONDecodeError as exc:
            raise DataError(f"{label}:{number}: invalid JSON: {exc.msg}") from exc
        except ValueError as exc:  # _finite_float: the constant is a DataError already
            raise DataError(f"{label}:{number}: {exc}") from exc
        if not isinstance(obj, dict):
            raise DataError(f"{label}:{number}: each line must be a JSON object")
        yield number, line, obj


def iter_jsonl(path: str | Path) -> Iterator[tuple[int, str, dict[str, Any]]]:
    """Yield (line_no, raw_line_without_eol, object). UTF-8 without BOM, LF or CRLF, no blank lines.

    Refuses the non-finite constants and any number that overflows to an infinity: nothing downstream may
    count such a value, and a percentile does not look at every sample."""
    return parse_jsonl_bytes(Path(path).read_bytes(), str(path))


def dump_json_line(obj: Any) -> bytes:
    return (json.dumps(obj, ensure_ascii=False, separators=(",", ":"), allow_nan=False) + "\n").encode("utf-8")


# ---- KataGo analysis config (flat key = value, v1.18.2 config_parser.cpp subset) --------------------
_KATAGO_LINE_RE = re.compile(r"^([A-Za-z0-9_-]+)[ \t\v\f]*=?[ \t\v\f]*(.*)$")


def parse_katago_config(text: str) -> dict[str, str]:
    """Parse the flat KataGo config subset: ``#`` comments, key [ = ] value, double-quoted values with
    backslash escapes, ``#`` after an unquoted value starts a comment, duplicate keys are an error."""
    out: dict[str, str] = {}
    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("@"):
            raise DataError(f"line {lineno}: @include directives are not allowed in frozen configs")
        match = _KATAGO_LINE_RE.match(line)
        if not match:
            raise DataError(f"line {lineno}: cannot parse key/value pair")
        key, rest = match.group(1), match.group(2)
        if not rest:
            raise DataError(f"line {lineno}: key {key!r} has no value")
        if rest.startswith('"'):
            buf: list[str] = []
            i = 1
            closed = False
            while i < len(rest):
                char = rest[i]
                if char == "\\":
                    if i + 1 >= len(rest):
                        raise DataError(f"line {lineno}: dangling backslash")
                    buf.append(rest[i + 1])
                    i += 2
                    continue
                if char == '"':
                    closed = True
                    i += 1
                    break
                buf.append(char)
                i += 1
            remainder = rest[i:].strip()
            if not closed or (remainder and not remainder.startswith("#")):
                raise DataError(f"line {lineno}: malformed quoted value")
            value = "".join(buf)
        else:
            value = rest.split("#", 1)[0].strip()
            if not value:
                raise DataError(f"line {lineno}: key {key!r} has no value")
        if key in out:
            raise DataError(f"line {lineno}: duplicate key {key!r}")
        out[key] = value
    return out


def parse_katago_override_settings(value: str) -> dict[str, float]:
    """``overrideSettings`` map syntax: ``k1 = v1, k2 = v2``."""
    out: dict[str, float] = {}
    for part in value.split(","):
        part = part.strip()
        if not part:
            continue
        key, sep, raw = part.partition("=")
        if not sep:
            raise DataError(f"overrideSettings entry {part!r} has no '='")
        try:
            value = float(raw.strip())
        except ValueError as exc:
            raise DataError(f"overrideSettings entry {part!r} is not numeric") from exc
        if not math.isfinite(value) or not key.strip():
            raise DataError(f"overrideSettings entry {part!r} must have a non-empty key and a finite value")
        out[key.strip()] = value
    return out


# ---- status ranking (F5 StatusRank) ------------------------------------------------------------
def status_rank(status: str, polarity: str, preference: str = "kFavorableKoOverSeki") -> int:
    """Solver-facing rank (higher is better) of a defined defender-view status."""
    if preference == "kSekiOverKo":
        order_live = ["kDead", "kDefenderUnfavorableKo", "kDefenderFavorableKo", "kSeki", "kUnconditionalAlive"]
        order_kill = ["kUnconditionalAlive", "kSeki", "kDefenderFavorableKo", "kDefenderUnfavorableKo", "kDead"]
    else:
        order_live = ["kDead", "kDefenderUnfavorableKo", "kSeki", "kDefenderFavorableKo", "kUnconditionalAlive"]
        order_kill = ["kUnconditionalAlive", "kDefenderFavorableKo", "kSeki", "kDefenderUnfavorableKo", "kDead"]
    order = order_live if polarity == "kLive" else order_kill
    return order.index(status) + 1


# ---- TrajectoryRecord read-back assertions ------------------------------------------------------
def _check_stage_counts(t: dict[str, Any], errors: list[str]) -> None:
    stats = t["budget_stats"]
    by_stage: dict[str, int] = {}
    for q in t["query_diagnostics"]:
        by_stage[q["stage"]] = by_stage.get(q["stage"], 0) + 1
    expected = {
        "root_probe": stats["root_probe_queries"],
        "focus_refill": stats["focus_and_refill_queries"],
        "tier2": stats["tier2_queries"],
        "fallback": stats["fallback_queries"],
    }
    for stage, count in expected.items():
        if by_stage.get(stage, 0) != count:
            errors.append(f"budget_stats: {stage}={count} but query_diagnostics has {by_stage.get(stage, 0)} records")
    budget = t["effective_budget"]
    for label, count, cap in (("focus_and_refill", stats["focus_and_refill_queries"], budget["max_focus_queries"]),
                              ("tier2", stats["tier2_queries"], budget["max_tier2_queries"]),
                              ("fallback", stats["fallback_queries"], budget["max_fallback_queries"])):
        if count > cap:
            errors.append(f"budget_stats: {label}={count} exceeds its stage cap {cap} in effective_budget")
    used = sum(expected.values())
    if used > budget["total_query_budget"]:
        errors.append(f"budget_stats: stages sum to {used}, exceeding total_query_budget {budget['total_query_budget']}")
    if len(t["query_diagnostics"]) != used:
        errors.append(f"query_diagnostics has {len(t['query_diagnostics'])} records but budget_stats sums to {used}")
    ids = [q["query_id"] for q in t["query_diagnostics"]]
    if len(ids) != len(set(ids)):
        errors.append("query_diagnostics: duplicate query_id")


def _finite_number(value: Any) -> bool:
    """A JSON number a double can hold: not a bool, not NaN or an infinity, not an integer beyond the range
    of a double."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:
        return False


def _digit_count(value: int) -> int:
    """The number of decimal digits of an integer, whatever its size. `str` refuses an integer with more
    digits than Python's limit; a decimal is built from the integer itself, and is not refused."""
    return len(decimal.Decimal(abs(value)).as_tuple().digits)


def _check_cancel_samples(t: dict[str, Any], errors: list[str]) -> None:
    """The two cancel latencies, where present, are finite numbers.

    The schema says number or null, and an infinity passes it as a number that is not below zero. Of twenty
    samples the 95th percentile is the nineteenth smallest, so one such sample among nineteen ordinary ones
    took no part in the gate and let the run through. This covers a record handed over without a file, and
    an integer too large for a double, which no loader can tell from its text.
    """
    for q in t["query_diagnostics"]:
        for name in ("cancel_dispatch_ms", "stop_confirm_ms"):
            value = q.get(name)
            if value is not None and not _finite_number(value):
                # Not the decimal string of the value: of an integer with more digits than Python's limit
                # there is none to be had without raising, and the error list would become an exception.
                an_integer = isinstance(value, int) and not isinstance(value, bool)
                shown = f"an integer of {_digit_count(value)} digits" if an_integer else repr(value)
                errors.append(f"query {q.get('query_id', '?')}: {name} must be a finite number or null, got {shown}")


def _check_history_contract(t: dict[str, Any], view: ProblemView, errors: list[str]) -> None:
    """`history_assumption` and the stop reason follow the problem's `history_origin` and how far the solve got.

    The three origins of the design document: kSetupPosition starts a new history (kFreshSetup);
    kGameHistory has replayed and verified the pre_moves (kVerifiedHistory); kKoOnlyWithoutHistory has no
    history to verify (kIncompleteKoOnly). A stop reason that needs what the problem does not state is
    refused: a failed replay (kInvalidHistory) needs pre_moves, an open conclusion (kIncompleteHistory)
    needs a ko point alone. Where the solve ended before the history was read, the report still carries
    the default kFreshSetup: the replay failed, or a configuration error ended the solve first
    (kInvalidProblemConfig). Such a report is an early failure, and only one may say kFreshSetup: it has
    not entered move selection, has no query record, and names its fault in `error_detail`. A
    configuration failure on a problem whose history needs reading names its check: one of the checks the
    solver runs before it reads the history leaves kVerifiedHistory and kIncompleteKoOnly no room, while a
    later one may come with either assumption, because a failed replay and a verified one can end on the
    same check. A problem that states a ko point alone never gets past it in the solver of this MVP: its
    report ends with the open conclusion or with what outranks it (kAmbiguousGoal,
    kInvalidProblemConfig), has not entered move selection, has queried nothing and recommends nothing. A
    record that says kVerifiedHistory has every query's path starting with the problem's pre_moves.
    """
    # The checks of katago_framed_solver.cpp that end the solve before EvaluateRootProblem reads the history.
    checks_before_history = ("budget", "framing_config", "acceptable_statuses")
    # Where the solver ends a solve that states a ko point alone: StopReasonPriority lets a configuration
    # error and an unresolved goal outrank the open conclusion.
    ko_point_exits = ("kInvalidProblemConfig", "kAmbiguousGoal", "kIncompleteHistory")
    origin, assumption, stop = view.history_origin, t["history_assumption"], t["stop_reason"]
    detail = t.get("error_detail")
    names_fault = isinstance(detail, dict) and bool(detail.get("field")) and bool(detail.get("reason"))
    field = detail.get("field") if isinstance(detail, dict) else None
    if origin == "kSetupPosition":
        allowed = ("kFreshSetup",)
    elif origin not in ("kGameHistory", "kKoOnlyWithoutHistory"):
        return
    elif stop == "kInvalidProblemConfig" and field in checks_before_history:
        allowed = ("kFreshSetup",)  # the check that failed runs before the solver reads the history
    elif origin == "kGameHistory":
        allowed = ("kVerifiedHistory",) + (("kFreshSetup",) if stop == "kInvalidProblemConfig" else ())
        if stop == "kInvalidHistory":
            allowed = ("kFreshSetup",)  # the replay failed, so nothing was verified
    else:
        allowed = ("kIncompleteKoOnly",) + (("kFreshSetup",) if stop == "kInvalidProblemConfig" else ())
    if assumption not in allowed:
        errors.append(f"{origin} problem with stop_reason={stop} must not be exported with "
                      f"history_assumption={assumption}")
    if stop == "kInvalidHistory" and origin == "kSetupPosition":
        errors.append("kSetupPosition problem must not be exported with stop_reason=kInvalidHistory")
    if stop == "kIncompleteHistory" and origin != "kKoOnlyWithoutHistory":
        errors.append(f"{origin} problem must not be exported with stop_reason=kIncompleteHistory")
    if origin == "kKoOnlyWithoutHistory":
        entered = t["entered_move_selection"]
        if stop not in ko_point_exits:
            errors.append(f"kKoOnlyWithoutHistory problem must not be exported with stop_reason={stop}")
        if entered is not False:
            errors.append("kKoOnlyWithoutHistory problem requires entered_move_selection=false")
        if t["query_diagnostics"]:
            errors.append("kKoOnlyWithoutHistory problem requires no query_diagnostics")
        # A report from before move selection already owes kUnknown and kUnresolved for every one of these
        # stops; the two are asked for again only where that table is silent.
        if entered is not False or stop == "kRuleTerminated":
            for name, wanted in (("best_status", "kUnknown"), ("evidence_level", "kUnresolved")):
                if t[name] != wanted:
                    errors.append(f"kKoOnlyWithoutHistory problem requires {name}={wanted}")
    # kFreshSetup is the default only where the problem's history still had to be read.
    placeholder = assumption == "kFreshSetup" and origin != "kSetupPosition"
    if placeholder:
        # The default of a history that was not read stands on an early failure and on nothing else: a report
        # that has queried or selected moves has read its history, and owes its pre_moves on every path.
        if t["entered_move_selection"] is not False:
            errors.append(f"history_assumption=kFreshSetup on a {origin} problem requires "
                          "entered_move_selection=false")
        if t["query_diagnostics"]:
            errors.append(f"history_assumption=kFreshSetup on a {origin} problem requires no query_diagnostics")
    # A configuration failure of a problem whose history needs reading names its check (see above).
    if (placeholder or (origin != "kSetupPosition" and stop == "kInvalidProblemConfig")) and not names_fault:
        errors.append(f"{origin} problem with stop_reason={stop} requires error_detail naming the fault "
                      "(a field and a reason)")
    if assumption == "kVerifiedHistory":
        prefix = [list(m) for m in view.pre_moves]
        for q in t["query_diagnostics"]:
            if [list(m) for m in q["history_path"][:len(prefix)]] != prefix:
                errors.append(f"query {q['query_id']}: history_path does not start with the problem's pre_moves")


def _candidate_rank(t: dict[str, Any], c: dict[str, Any]) -> int | None:
    """Solver-facing StatusRank of one candidate; None for an undetermined status."""
    if c["status"] == "kUnknown" or t["resolved_polarity"] not in RESOLVED_POLARITIES:
        return None
    return status_rank(c["status"], t["resolved_polarity"], t["preference_order"])


def _has_probe_order_conflict(candidates: list[dict[str, Any]]) -> bool:
    """ranker.cpp SubgroupHasProbeOrderConflict: some two candidates of the subgroup that carry both probe
    scores are ordered one way by the strict probe and the other way by the lenient probe."""
    scored = [c for c in candidates
              if c["roi_score_strict_solver"] is not None and c["roi_score_lenient_solver"] is not None]
    for i, a in enumerate(scored):
        for b in scored[i + 1:]:
            strict_a_first = a["roi_score_strict_solver"] > b["roi_score_strict_solver"] + SCORE_LEAD_EPS
            strict_b_first = b["roi_score_strict_solver"] > a["roi_score_strict_solver"] + SCORE_LEAD_EPS
            lenient_a_first = a["roi_score_lenient_solver"] > b["roi_score_lenient_solver"] + SCORE_LEAD_EPS
            lenient_b_first = b["roi_score_lenient_solver"] > a["roi_score_lenient_solver"] + SCORE_LEAD_EPS
            if (strict_a_first and lenient_b_first) or (strict_b_first and lenient_a_first):
                return True
    return False


def _score_runs(candidates: list[dict[str, Any]]) -> dict[float, int]:
    """The ranker's epsilon tie runs: the subgroup's score leads from the top, cut wherever the next lead lies
    more than SCORE_LEAD_EPS below the first lead of the current run. Returns lead -> index of its run."""
    leads = sorted((c["roi_score_lead_solver"] for c in candidates), reverse=True)
    runs: dict[float, int] = {}
    start = 0
    while start < len(leads):
        end = start + 1
        while end < len(leads) and abs(leads[end] - leads[start]) <= SCORE_LEAD_EPS:
            end += 1
        for lead in leads[start:end]:
            runs[lead] = start
        start = end
    return runs


def _leads_on_optimization_keys(
    ahead: dict[str, Any],
    prover: dict[str, Any],
    tier: list[dict[str, Any]],
    conflict_policy: str | None,
) -> bool:
    """Rule 2 of the F5 recommendation order as ranker.cpp applies it, for two candidates of one status tier.

    Inside a tier the sente key applies only when every candidate of the tier has a value, and the score
    lead only when every candidate of the sente subgroup has one and the frozen conflict policy does not
    skip it there. The ranker then sorts the subgroup by exact score lead and re-orders each run of leads
    within SCORE_LEAD_EPS of its first entry by evidence, so the proven move precedes every estimate of its
    own run: an estimate can rank ahead of it only by leading on sente, or with a strictly larger lead in
    another run. ``conflict_policy`` is None when the manifest at hand freezes none (engine stage, or no
    manifest): the score key is then never skipped.
    """
    sente_applies = all(c["is_sente_solver"] is not None for c in tier)
    if sente_applies and ahead["is_sente_solver"] != prover["is_sente_solver"]:
        return ahead["is_sente_solver"] is True
    subgroup = [c for c in tier if not sente_applies or c["is_sente_solver"] == ahead["is_sente_solver"]]
    if not all(c["roi_score_lead_solver"] is not None for c in subgroup):
        return False
    if conflict_policy == "kSkipScoreKeyOnConflict" and _has_probe_order_conflict(subgroup):
        return False
    ahead_lead, prover_lead = ahead["roi_score_lead_solver"], prover["roi_score_lead_solver"]
    if not ahead_lead > prover_lead:
        return False
    runs = _score_runs(subgroup)
    return runs[ahead_lead] != runs[prover_lead]


def _check_proving_move(
    t: dict[str, Any],
    best: list[dict[str, Any]],
    proving: str,
    optimize: bool | None,
    conflict_policy: str | None,
    errors: list[str],
) -> None:
    """Relate goal_proving_move to best_moves per query mode (F4 strict definition, F5 rules 1 / 2 / 3a).

    ``optimize`` is the problem's optimize_sente_and_score and ``conflict_policy`` the manifest's frozen
    roi_tiebreak_conflict_policy; either is None when that input is not at hand.
    kFindSatisfyingMove (rule 1): the proven achieving moves are forced to the front, so the proving move is
    best_moves[0]. kFindBestStatus with the same-level optimization off (rule 3a): the proving move heads
    best_moves as well. kFindBestStatus with it on (rule 2, S4): the proving move is the first candidate of
    the highest proven tier in F5 order, and only a candidate leading on status, sente or score lead may be
    recommended ahead of it. A record read back without its problem cannot tell rule 2 from rule 3a, so both
    shapes pass there as long as the split obeys the rule-2 keys.
    """
    index = next((i for i, c in enumerate(best) if c["move"] == proving), None)
    if index is None:
        errors.append("goal_proving_move must be one of best_moves")
        return
    prover = best[index]
    if prover["evidence_level"] != "kRuleProven":
        errors.append("goal_proving_move must be a kRuleProven candidate")
    # Before anything that returns early: a split recommendation never confirms root optimality, and a
    # proving move was ranked by a resolved polarity.
    if t["resolved_polarity"] not in RESOLVED_POLARITIES:
        errors.append("goal_proving_move requires resolved_polarity to be kLive or kKill")
    if index and t["root_optimality_confirmed"]:
        errors.append("root_optimality_confirmed=true requires best_moves[0] to be the kRuleProven goal_proving_move")
    if t["objective_mode"] == "kFindSatisfyingMove":
        if prover["status"] not in t["acceptable_statuses"]:
            errors.append("goal_proving_move must reach one of acceptable_statuses")
        if index:
            errors.append("goal_proving_move must equal best_moves[0].move")
        return
    if index and optimize is False:
        errors.append("goal_proving_move must equal best_moves[0].move")
        return
    prover_rank = _candidate_rank(t, prover)
    if prover_rank is None:
        return
    for c in best:
        rank = _candidate_rank(t, c)
        if c["evidence_level"] == "kRuleProven" and rank is not None and rank > prover_rank:
            errors.append(f"kRuleProven candidate {c['move']} holds a higher status than goal_proving_move {proving}")
    tier = [c for c in best if _candidate_rank(t, c) == prover_rank]
    for c in best[:index]:
        rank = _candidate_rank(t, c)
        if rank is None or rank > prover_rank:
            continue  # a higher status leads on the first key
        if rank < prover_rank:
            errors.append(f"candidate {c['move']} of a lower status ranks above goal_proving_move {proving}")
        elif c["evidence_level"] == "kRuleProven":
            errors.append(f"kRuleProven candidate {c['move']} of the proven tier ranks above goal_proving_move {proving}")
        elif not _leads_on_optimization_keys(c, prover, tier, conflict_policy):
            errors.append(f"kEngineEstimated candidate {c['move']} precedes goal_proving_move {proving} "
                          "without leading on sente or score lead")


def _check_candidates(
    t: dict[str, Any], errors: list[str], optimize: bool | None, conflict_policy: str | None
) -> None:
    best = t["best_moves"]
    unresolved = t["unresolved_moves"]
    unchecked = t["unchecked_candidates"]
    if not t["entered_move_selection"]:
        if best or unresolved or unchecked or t["legal_root_candidate_count"] or t["root_candidates_enumerated"]:
            errors.append("entered_move_selection=false but a candidate ledger is present")
        # Nothing was ranked, so nothing is proved: the rule-terminated root and every early failure report
        # leave the proving move empty and the ranking flags false (benson.cpp BuildVerifiedRootTerminalReport).
        if t["goal_proving_move"] is not None:
            errors.append("entered_move_selection=false requires goal_proving_move to be null")
        for flag in ("status_goal_achieved", "tiebreak_optimization_completed", "all_candidates_evaluated",
                     "root_optimality_confirmed"):
            if t[flag]:
                errors.append(f"entered_move_selection=false requires {flag} to be false")
        # Design doc line 141: a settled root reports the rule-proven status of the position itself, and every
        # other exit from before move selection recommends nothing (kUnknown / kUnresolved). The kRuleTerminated
        # of a proving candidate's short-circuit is not among these reports: it comes with a ranked ledger.
        if t["stop_reason"] == "kRuleTerminated":
            if t["best_status"] not in DEFINED_LIFE_STATUSES:
                errors.append("entered_move_selection=false with stop_reason=kRuleTerminated requires "
                              "best_status to be a defined status")
            if t["evidence_level"] != "kRuleProven":
                errors.append("entered_move_selection=false with stop_reason=kRuleTerminated requires "
                              "evidence_level=kRuleProven")
        elif t["best_status"] != "kUnknown" or t["evidence_level"] != "kUnresolved":
            errors.append(f"entered_move_selection=false with stop_reason={t['stop_reason']} requires "
                          "best_status=kUnknown and evidence_level=kUnresolved")
        return
    if not t["root_candidates_enumerated"]:
        errors.append("entered_move_selection=true requires root_candidates_enumerated=true")
    total = len(best) + len(unresolved) + len(unchecked)
    if total != t["legal_root_candidate_count"]:
        errors.append(f"legal_root_candidate_count={t['legal_root_candidate_count']} but ledger has {total} moves")
    moves = [c["move"] for c in best + unresolved] + [u["move"] for u in unchecked]
    if len(moves) != len(set(moves)):
        errors.append("best_moves / unresolved_moves / unchecked_candidates must be pairwise disjoint")
    if best:
        top = best[0]
        if t["best_status"] != top["status"]:
            errors.append(f"best_status={t['best_status']} does not mirror best_moves[0].status={top['status']}")
        if t["evidence_level"] != top["evidence_level"]:
            errors.append(f"evidence_level={t['evidence_level']} does not mirror best_moves[0].evidence_level={top['evidence_level']}")
        if t["is_sente_solver"] != top["is_sente_solver"]:
            errors.append("is_sente_solver does not mirror best_moves[0]")
        if t["roi_score_lead_solver"] != top["roi_score_lead_solver"]:
            errors.append("roi_score_lead_solver does not mirror best_moves[0]")
    else:
        if t["best_status"] != "kUnknown" or t["evidence_level"] != "kUnresolved":
            errors.append("no ranked candidate but best_status/evidence_level are not kUnknown/kUnresolved")
        if t["is_sente_solver"] is not None or t["roi_score_lead_solver"] is not None:
            errors.append("no ranked candidate but is_sente_solver/roi_score_lead_solver are not null")
    all_evaluated = bool(best) and not unresolved and not unchecked
    if t["all_candidates_evaluated"] != all_evaluated:
        errors.append(f"all_candidates_evaluated={t['all_candidates_evaluated']} inconsistent with the ledger")
    proving = t["goal_proving_move"]
    if (proving is not None) != t["status_goal_achieved"]:
        errors.append("goal_proving_move must be non-null exactly when status_goal_achieved is true")
    if proving is not None:
        _check_proving_move(t, best, proving, optimize, conflict_policy, errors)
    if t["root_optimality_confirmed"] and proving is None:
        errors.append("root_optimality_confirmed=true requires status_goal_achieved")
    for c in best + unresolved:
        metrics = (c["is_sente_solver"], c["roi_score_strict_solver"], c["roi_score_lenient_solver"], c["roi_score_lead_solver"])
        if any(m is None for m in metrics) and c["missing_metric_reason"] is None:
            errors.append(f"candidate {c['move']}: a metric is null but missing_metric_reason is null")
        if all(m is not None for m in metrics) and c["missing_metric_reason"] is not None:
            errors.append(f"candidate {c['move']}: all metrics present but missing_metric_reason is set")
    # A value and its "missing reason" are complementary: reason is non-null exactly when the value is null.
    for zone, reason in (("target_zone", "target_zone_reason"), ("target_chains", "target_chains_reason")):
        if (t[zone] is None) == (t[reason] is None):
            errors.append(f"{reason} must be non-null exactly when {zone} is null")
    if t["seki_check_result"] is None and not t["seki_check_reason"]:
        errors.append("seki_check_reason is required when seki_check_result is null")
    ko = t["ko_diagnostic"]
    if ko["involved"]:
        if ko["exchange_delta_solver"] is None and ko["reason"] is None:
            errors.append("ko_diagnostic: involved ko without exchange value requires a reason")
    elif not ko["reason"]:
        errors.append("ko_diagnostic: reason is required when no ko is involved")
    for q in t["query_diagnostics"]:
        if (q["reference_state"] is None) == (q["reference_state_reason"] is None):
            errors.append(f"query {q['query_id']}: reference_state and reference_state_reason must be complementary")
        if q["rules_overridden"] != (q["completion_reason"] == "rules_overridden"):
            errors.append(f"query {q['query_id']}: rules_overridden must match completion_reason")


def _check_original_line(view: ProblemView, line: list[list[str]], label: str, errors: list[str]) -> None:
    try:
        history = replay_history(view)
    except DataError as exc:
        errors.append(f"{label}: input history cannot be replayed: {exc}")
        return
    pos = view.position
    last_two = [move for _color, move in view.pre_moves[-2:]]
    for index, item in enumerate(line):
        if not isinstance(item, list) or len(item) != 2 or item[0] not in ("B", "W") or not is_move(item[1]):
            errors.append(f"{label}: invalid colored move at index {index}")
            return
        color, move = item
        if last_two == ["pass", "pass"]:
            errors.append(f"{label}: move after two passes")
            return
        if index == 0 and view.initial_ko_point is not None and move == coord_to_sgf(*view.initial_ko_point):
            errors.append(f"{label}: move violates initial ko")
            return
        try:
            pos = replay_move(pos, history, color, move)
        except DataError as exc:
            errors.append(f"{label}: original-board replay failed at ply {index + 1}: {exc}")
            return
        last_two = (last_two + [move])[-2:]


def _check_rule_proof_statuses(t: dict[str, Any], errors: list[str]) -> None:
    def supported(status: str) -> bool:
        return status == "kUnconditionalAlive" or (status == "kDead" and t["survival_semantics"] == "kKeepOriginalChain")

    for candidate in t["best_moves"] + t["unresolved_moves"]:
        if candidate["evidence_level"] == "kRuleProven" and not supported(candidate["status"]):
            errors.append(f"candidate {candidate['move']}: production rule proof cannot establish {candidate['status']} "
                          f"under {t['survival_semantics']}")
    if not t["entered_move_selection"] and t["stop_reason"] == "kRuleTerminated" \
            and t["evidence_level"] == "kRuleProven" and not supported(t["best_status"]):
        errors.append(f"root rule proof cannot establish {t['best_status']} under {t['survival_semantics']}")


def _candidate_requires_equal(candidate: dict[str, Any]) -> bool:
    return candidate["evidence_level"] == "kEngineEstimated" and candidate["status"] in (
        "kDefenderFavorableKo", "kDefenderUnfavorableKo")


def _check_candidate_query_evidence(t: dict[str, Any], view: ProblemView | None, errors: list[str],
                                    raw_evidence: dict[str, Any] | None = None) -> None:
    minimum = t["effective_budget"]["min_candidate_visits"]
    for candidate in t["best_moves"]:
        if _candidate_requires_equal(candidate) and candidate["visits_equal"] is None:
            errors.append(f"candidate {candidate['move']}: visits_equal is null for an estimated ko result")
        if candidate["evidence_level"] != "kEngineEstimated":
            continue
        for field in ("visits_strict", "visits_lenient"):
            if candidate[field] < minimum:
                errors.append(f"candidate {candidate['move']}: {field}={candidate[field]} is below "
                              f"min_candidate_visits={minimum} for an estimated result")
        if candidate["visits_equal"] is not None and candidate["visits_equal"] < minimum:
            errors.append(f"candidate {candidate['move']}: visits_equal={candidate['visits_equal']} is below "
                          f"min_candidate_visits={minimum} for an estimated result")
    if view is None or raw_evidence is not None:
        return
    prefix = [list(item) for item in view.pre_moves]
    queries = t["query_diagnostics"]
    for candidate in t["best_moves"]:
        for probe, field in (("strict", "visits_strict"), ("lenient", "visits_lenient"), ("equal", "visits_equal")):
            expected = candidate[field]
            if expected is None or (probe == "equal" and t["ko_diagnostic"]["involved"]):
                continue
            candidate_queries: list[dict[str, Any]] = []
            for query in queries:
                parsed = _parse_production_query_id(query["query_id"])
                if parsed is None or parsed["kind"] not in ("refill", "stab", "fb") or query["probe_id"] != probe \
                        or query["history_path"][:len(prefix)] != prefix:
                    continue
                continuation = query["history_path"][len(prefix):]
                if continuation and continuation[0][1] == candidate["move"]:
                    candidate_queries.append(query)
            if len(candidate_queries) == 1 and candidate_queries[0]["visits"] != expected:
                errors.append(f"candidate {candidate['move']}: {field}={expected} differs from the unique single-step "
                              f"{probe} query visits={candidate_queries[0]['visits']}")


_PRODUCTION_QUERY_RE = re.compile(
    r"^g(?P<generation>\d+)_(?P<kind>root|refill|stab|fb|t2|ko_ans|ko_ign|sente|sente_ref)_"
    r"(?P<probe>strict|lenient|equal)(?P<rest>.*)$")
_QUERY_STAGE_CONTRACT = {
    "root": ("root_probe", "tier1_probes"),
    "refill": ("focus_refill", "tier1_probes"),
    "stab": ("tier2", "stability_deepening"),
    "fb": ("fallback", "fallback_sweep"),
    "t2": ("tier2", "tier2_verification"),
    "ko_ans": ("tier2", "classification_and_ko_sente"),
    "ko_ign": ("tier2", "classification_and_ko_sente"),
    "sente": ("tier2", "classification_and_ko_sente"),
    "sente_ref": ("tier2", "classification_and_ko_sente"),
}


def _move_ordinal(move: str) -> int:
    if move == "pass":
        return BOARD_SIZE * BOARD_SIZE
    row, col = sgf_to_coord(move)
    return row * BOARD_SIZE + col


def _parse_production_query_id(qid: Any) -> dict[str, Any] | None:
    if not isinstance(qid, str):
        return None
    match = _PRODUCTION_QUERY_RE.fullmatch(qid)
    if match is None:
        return None
    kind = match.group("kind")
    candidate = None
    if kind != "root":
        marker = "_c" if kind == "t2" else "_m"
        ordinal_match = re.search(rf"{marker}(\d+)(?:_|$)", match.group("rest"))
        if ordinal_match is None:
            raise DataError(f"production query {qid}: missing {marker}<ordinal> candidate binding")
        candidate = int(ordinal_match.group(1))
        if candidate > BOARD_SIZE * BOARD_SIZE:
            raise DataError(f"production query {qid}: candidate ordinal {candidate} exceeds the board/pass range")
    return {"generation": int(match.group("generation")), "kind": kind, "probe": match.group("probe"),
            "candidate_ordinal": candidate}


def _parse_query_binding_suffix(qid: str) -> tuple[int, str] | None:
    v_pos = qid.rfind("_v")
    if v_pos < 0:
        return None
    tail = qid[v_pos + 2:]
    h_pos = tail.find("_h")
    if h_pos <= 0 or h_pos + 2 >= len(tail):
        return None
    digits = tail[:h_pos]
    hex_text = tail[h_pos + 2:]
    if not digits.isascii() or not digits.isdigit() or len(hex_text) != 8 \
            or any(ch not in "0123456789abcdef" for ch in hex_text):
        return None
    visits = int(digits)
    if visits > 1000000000:
        return None
    return visits, qid[v_pos:]


def _expected_query_binding_suffix(max_visits: int, history_path: list[list[str]]) -> str:
    effective_visits = max(1, max_visits)
    values = [effective_visits, len(history_path)]
    for color, move in history_path:
        values.extend(({"B": 1, "W": 2}[color], _move_ordinal(move)))
    fnv = 2166136261
    for value in values:
        for byte in struct.pack("<I", value):
            fnv = ((fnv ^ byte) * 16777619) & 0xFFFFFFFF
    return f"_v{effective_visits}_h{fnv:08x}"


def _validate_query_id(qid: Any, max_visits: int, history_path: list[list[str]],
                       budget_stage: str, exec_stage: str | None = None,
                       continuation_depth: int | None = None, check_continuation: bool = True,
                       probe_id: str | None = None) -> list[str]:
    errors: list[str] = []
    try:
        production = _parse_production_query_id(qid)
    except DataError as exc:
        return [str(exc)]
    if production is not None:
        kind = production["kind"]
        expected_stages = _QUERY_STAGE_CONTRACT[kind]
        if budget_stage != expected_stages[0] or (exec_stage is not None and exec_stage != expected_stages[1]):
            errors.append(f"query {qid}: production kind {kind} conflicts with budget/execution stage")
        if probe_id is not None and probe_id != production["probe"]:
            errors.append(f"query {qid}: encoded probe {production['probe']} differs from actual probe_id={probe_id}")
        if kind == "stab" and production["probe"] not in ("strict", "lenient"):
            errors.append(f"query {qid}: stability_deepening permits only strict/lenient probes")
        allowed_probes = {"sente": ("strict", "lenient"), "sente_ref": ("strict", "lenient"),
                          "ko_ans": ("equal",), "ko_ign": ("equal",)}
        if kind in allowed_probes and production["probe"] not in allowed_probes[kind]:
            errors.append(f"query {qid}: production kind {kind} permits only {allowed_probes[kind]}, "
                          f"not {production['probe']}")
        if check_continuation:
            depth = len(history_path) if continuation_depth is None else continuation_depth
            if depth > len(history_path):
                errors.append(f"query {qid}: continuation_depth exceeds the full history length")
                depth = len(history_path)
            continuation = history_path[len(history_path) - depth:]
            if kind == "root" and depth != 0:
                errors.append(f"query {qid}: root request must have no continuation")
            if kind in ("refill", "stab", "fb") and depth != 1:
                errors.append(f"query {qid}: {kind} request requires exactly one continuation move")
            if kind == "t2" and depth < 2:
                errors.append(f"query {qid}: tier2 request requires at least candidate and reply")
            minimum_aux_depth = {"ko_ans": 4, "ko_ign": 4, "sente": 2, "sente_ref": 3}.get(kind)
            if minimum_aux_depth is not None and depth < minimum_aux_depth:
                errors.append(f"query {qid}: {kind} requires continuation_depth >= {minimum_aux_depth}")
            if kind != "root":
                if not continuation:
                    errors.append(f"query {qid}: production request ID requires a candidate continuation")
                elif _move_ordinal(continuation[0][1]) != production["candidate_ordinal"]:
                    errors.append(f"query {qid}: encoded candidate ordinal {production['candidate_ordinal']} differs from "
                                  f"continuation move {continuation[0][1]} "
                                  f"(ordinal {_move_ordinal(continuation[0][1])})")
        suffix = _parse_query_binding_suffix(qid)
        if suffix is None:
            errors.append(f"query {qid}: production request has a missing or malformed FNV binding suffix")
        else:
            tagged_visits, tagged_suffix = suffix
            v_pos = qid.rfind("_v")
            base = f"g{production['generation']}_{kind}_{production['probe']}"
            prefix = qid[:v_pos]
            remainder = prefix[len(base):]
            ordinal = production["candidate_ordinal"]
            patterns = {
                "root": r"_r\d+", "refill": rf"_m{ordinal}_r\d+",
                "t2": rf"_c{ordinal}_p\d+_s\d+_r\d+",
            }
            pattern = patterns.get(kind, rf"_m{ordinal}_r\d+_\d+")
            if re.fullmatch(pattern, remainder) is None:
                errors.append(f"query {qid}: malformed production generation/kind/reservation fields")
    else:
        suffix = _parse_query_binding_suffix(qid) if isinstance(qid, str) else None
    if suffix is not None:
        tagged_visits, tagged_suffix = suffix
        expected_suffix = _expected_query_binding_suffix(max_visits, history_path)
        if max_visits != tagged_visits or tagged_suffix != expected_suffix:
            errors.append(f"query {qid}: max_visits/history_path differs from its FNV binding suffix; "
                          f"expected {expected_suffix}")
    return errors


def _check_query_wire_and_tier2(t: dict[str, Any], view: ProblemView | None, errors: list[str]) -> None:
    for q in t["query_diagnostics"]:
        qid = q.get("query_id")
        komi = q.get("calibrated_komi")
        if not _finite_number(komi):
            errors.append(f"query {qid}: calibrated_komi must be a finite number")
        elif abs(komi * 2 - round(komi * 2)) > 1e-9:
            errors.append(f"query {qid}: calibrated_komi must be an integer or half-integer (0.5 step)")
        hp = q.get("history_path")
        if not isinstance(hp, list):
            continue
        if view is None or view.history_origin == "kKoOnlyWithoutHistory":
            errors.extend(_validate_query_id(qid, q["max_visits_requested"], hp, q["stage"],
                                             check_continuation=False, probe_id=q["probe_id"]))
            continue
        initial_color = (view.base_position.to_play if view.base_position else "B") \
            if view.history_origin == "kGameHistory" else view.position.to_play
        color = initial_color
        for item in hp:
            if not isinstance(item, list) or len(item) != 2 or item[0] not in ("B", "W"):
                errors.append(f"query {qid}: history_path contains an invalid colored move")
                break
            if item[0] != color:
                errors.append(f"query {qid}: history_path colors must alternate starting with {initial_color}")
                break
            color = opposite(color)
        errors.extend(_validate_query_id(qid, q["max_visits_requested"], hp, q["stage"],
                                         continuation_depth=len(hp) - len(view.pre_moves), probe_id=q["probe_id"]))
    if view is not None and t.get("target_chains") is not None:
        occupied = view.position.black | view.position.white
        bad = [p for p in t["target_chains"] if isinstance(p, str) and is_coord(p) and sgf_to_coord(p) not in occupied]
        if bad:
            errors.append(f"target_chains contains points not occupied on the original board: {sorted(bad)[:5]}")
    branches = t.get("tier2_branches") or []
    if not t.get("entered_move_selection") and branches:
        errors.append("entered_move_selection=false requires no tier2_branches")
        return
    ledger_moves = {c.get("move") for c in (t.get("best_moves") or []) + (t.get("unresolved_moves") or [])
                    if isinstance(c, dict)} | {u.get("move") for u in (t.get("unchecked_candidates") or [])
                                                if isinstance(u, dict)}
    history_prefix = [list(item) for item in view.pre_moves] if view is not None else []
    for b in branches:
        if not isinstance(b, dict):
            continue
        root_candidate = b.get("root_candidate")
        if root_candidate not in ledger_moves:
            errors.append(f"tier2 branch root_candidate {root_candidate} is not in the root candidate ledger")
        line = b.get("line")
        if not isinstance(line, list):
            continue
        if not line:
            errors.append(f"tier2 branch {root_candidate} must contain its root candidate as the first move")
            continue
        prev: str | None = None
        for cm in line:
            if not isinstance(cm, list) or len(cm) != 2 or cm[0] not in ("B", "W"):
                errors.append(f"tier2 branch {root_candidate} has an invalid line colored move")
                break
            if prev is not None and cm[0] == prev:
                errors.append(f"tier2 branch {root_candidate} line colors do not alternate")
                break
            prev = cm[0]
        if line[0][1] != root_candidate:
            errors.append(f"tier2 branch root_candidate {root_candidate} differs from the line's first move "
                          f"{line[0][1]}")
        reached = b.get("reached_plies")
        if reached != len(line) - 1:
            errors.append(f"tier2 branch {root_candidate}: reached_plies={reached} does not equal line depth "
                          f"{len(line) - 1}")
        maximum = t["effective_budget"]["tier2_max_plies"]
        if isinstance(reached, int) and reached > maximum:
            errors.append(f"tier2 branch {root_candidate}: reached_plies={reached} exceeds tier2_max_plies={maximum}")
        if b.get("branch_stop_reason") == "kInsufficientEvidence":
            for candidate in t["best_moves"]:
                if candidate["move"] == root_candidate and candidate["evidence_level"] == "kEngineEstimated":
                    errors.append(f"kInsufficientEvidence branch {root_candidate} cannot support an estimated defined result")
            has_rule_proof = any(c["move"] == root_candidate and c["evidence_level"] == "kRuleProven"
                                 for c in t["best_moves"])
            if view is not None and not has_rule_proof:
                matching = [q for q in t["query_diagnostics"]
                            if q["stage"] in ("root_probe", "focus_refill", "tier2", "fallback")
                            and (q["history_path"][len(history_prefix):] == line
                                 or (q["stage"] == "root_probe" and not q["history_path"][len(history_prefix):]))]
                if not matching:
                    errors.append(f"kInsufficientEvidence branch {root_candidate}: no matching deepening query path")
        if view is not None:
            _check_original_line(view, line, f"tier2 branch {root_candidate}", errors)
    if view is not None:
        prefix = history_prefix
        for query in t["query_diagnostics"]:
            path = query["history_path"]
            if path[:len(prefix)] != prefix:
                continue
            _check_original_line(view, path[len(prefix):], f"query {query['query_id']} history_path", errors)
        for candidate in t["best_moves"] + t["unresolved_moves"]:
            pv = candidate["pv"]
            if pv and pv[0] != candidate["move"]:
                errors.append(f"candidate {candidate['move']}: pv first move is {pv[0]}")
            color = view.position.to_play
            line = []
            for move in pv:
                line.append([color, move])
                color = opposite(color)
            _check_original_line(view, line, f"candidate {candidate['move']} pv", errors)


def _expected_first_reply(info: dict[str, Any], continuation_depth: int) -> str | None:
    pv = info.get("pv") or []
    if continuation_depth == 0:
        if pv and pv[0] == info.get("move"):
            return pv[1] if len(pv) > 1 else None
        return pv[0] if pv else None
    return info.get("move") or (pv[0] if pv else None)


def _check_adopted_reply(adopted: dict[str, Any], raw_query: dict[str, Any], move: str,
                         continuation_depth: int, inherited: bool, location: str | None,
                         errors: list[str]) -> None:
    if adopted.get("raw_first_reply") is None and adopted.get("effective_first_reply") is None \
            and not adopted.get("effective_top_reply_is_artificial") and not adopted.get("top_reply_is_artificial") \
            and adopted.get("effective_pv") is None:
        return
    if location == "root_visits":
        reply = adopted.get("effective_first_reply") if inherited else adopted.get("raw_first_reply")
        info = next((m for m in raw_query.get("move_infos", []) if m.get("move") == reply), None)
    else:
        info = next((m for m in raw_query.get("move_infos", []) if m.get("move") == move), None)
    if info is None:
        no_reply = adopted.get("raw_first_reply") is None and adopted.get("effective_first_reply") is None \
            and not adopted.get("effective_top_reply_is_artificial") and not adopted.get("top_reply_is_artificial")
        if location == "root_visits" and no_reply:
            effective_pv = adopted.get("effective_pv")
            if effective_pv is not None and effective_pv != [move]:
                errors.append(f"raw candidate {move}: response has no reply but effective_pv extends beyond the candidate")
            return
        errors.append(f"raw candidate {move}: cannot verify first reply without the response move_info")
        return
    expected = _expected_first_reply(info, continuation_depth)
    first_source = adopted.get("first_reply_source", "raw_response")
    if first_source in ("raw_response", "inherited_from_prior_probe") \
            and info.get("raw_first_reply") != expected:
        errors.append(f"raw candidate {move}: wire raw_first_reply {info.get('raw_first_reply')!r} differs from "
                      f"the response continuation {expected!r}")
    if not inherited and adopted.get("raw_first_reply") != expected:
        errors.append(f"raw candidate {move}: raw_first_reply {adopted.get('raw_first_reply')!r} differs from "
                      f"the response continuation {expected!r}")
    if "effective_first_reply" in adopted and adopted["effective_first_reply"] != expected:
        errors.append(f"raw candidate {move}: effective_first_reply differs from the response continuation")
    if "effective_top_reply_is_artificial" in adopted \
            and adopted["effective_top_reply_is_artificial"] != info.get("is_artificial_reply"):
        errors.append(f"raw candidate {move}: effective_top_reply_is_artificial differs from the response")
    if first_source == "raw_response" and adopted.get("top_reply_is_artificial") != info.get("is_artificial_reply"):
        errors.append(f"raw candidate {move}: top_reply_is_artificial differs from the response")
    effective_pv = adopted.get("effective_pv")
    if effective_pv is not None:
        if not isinstance(effective_pv, list) or any(not isinstance(m, str) for m in effective_pv):
            errors.append(f"raw candidate {move}: effective_pv must be a string array")
            return
        wire_pv = info.get("pv") or []
        if location == "root_visits":
            suffix = [] if expected is None else [expected]
            suffix += list(wire_pv[1:] if wire_pv and wire_pv[0] == expected else wire_pv)
            expected_pv = [move] + suffix
        else:
            expected_pv = list(wire_pv)
        if effective_pv != expected_pv:
            errors.append(f"raw candidate {move}: effective_pv differs from the source response PV")
        if adopted.get("effective_first_reply") is not None \
                and adopted.get("effective_first_reply") not in effective_pv:
            errors.append(f"raw candidate {move}: effective_first_reply is absent from effective_pv")
        if not effective_pv and adopted.get("effective_first_reply") is not None:
            errors.append(f"raw candidate {move}: effective_first_reply must be null for an empty effective_pv")


_ADOPTION_SOURCE_CONTRACT = {
    "root_move_info": ("move_info", "root_probe", "tier1_probes"),
    "focus_refill_single_step": ("root_visits", "focus_refill", "tier1_probes"),
    "stability_deepening": ("root_visits", "tier2", "stability_deepening"),
    "fallback_single_step": ("root_visits", "fallback", "fallback_sweep"),
}


def _check_query_id_contract(raw_query: dict[str, Any], trace_query: dict[str, Any], errors: list[str]) -> None:
    history_path = [[part[0], part[2]] for move in raw_query["moves"]
                    if (part := move.partition(":"))[1] == ":"]
    errors.extend(_validate_query_id(raw_query["query_id"], trace_query["max_visits_requested"], history_path,
                                     raw_query["budget_stage"], raw_query["exec_stage"],
                                     raw_query["continuation_depth"], probe_id=raw_query["probe_id"]))


def _check_adoption_source(adopted: dict[str, Any], query: dict[str, Any], raw_query: dict[str, Any],
                           move: str, continuation: list[list[str]], errors: list[str]) -> None:
    source = adopted.get("visits_source")
    contract = _ADOPTION_SOURCE_CONTRACT.get(source)
    if contract is None:
        errors.append(f"raw candidate {move}: unknown or missing visits_source {source!r}")
        return
    kind, budget_stage, exec_stage = contract
    if source == "stability_deepening" and query["probe_id"] not in ("strict", "lenient"):
        errors.append(f"raw candidate {move}: stability_deepening cannot adopt probe {query['probe_id']}")
    location = adopted.get("response_location")
    if (raw_query.get("budget_stage"), raw_query.get("exec_stage")) != (budget_stage, exec_stage):
        errors.append(f"raw candidate {move}: visits_source {source} conflicts with the adopted query stages")
    if kind == "move_info":
        if location != f"move_infos[move={move}]":
            errors.append(f"raw candidate {move}: root_move_info requires the candidate move_info location")
        if continuation or raw_query.get("continuation_depth") != 0:
            errors.append(f"raw candidate {move}: root move_info cannot come from an auxiliary/deep query")
        info = next((m for m in raw_query.get("move_infos", []) if m.get("move") == move), None)
        if info is None or info.get("visits") != adopted.get("visits"):
            errors.append(f"raw candidate {move}: root move_info visits do not match the adopted visits")
    else:
        if location != "root_visits":
            errors.append(f"raw candidate {move}: visits_source {source} requires root_visits")
        if raw_query.get("root_visits") != adopted.get("visits"):
            errors.append(f"raw candidate {move}: root_visits does not match the adopted visits")
        if not continuation or continuation[0][1] != move:
            errors.append(f"raw candidate {move}: adopted root_visits query belongs to a different candidate/path")


def _check_inherited_source_location(adopted: dict[str, Any], source_query: dict[str, Any],
                                     current_query: dict[str, Any], move: str, history_prefix: list[list[str]],
                                     errors: list[str]) -> None:
    location = adopted.get("inherited_from_response_location")
    continuation = source_query["moves"][len(history_prefix):]
    if location == f"move_infos[move={move}]":
        if continuation or source_query.get("continuation_depth") != 0 \
                or (source_query.get("budget_stage"), source_query.get("exec_stage")) != ("root_probe", "tier1_probes"):
            errors.append(f"raw candidate {move}: inherited root move_info has an invalid source query/path")
        info = next((m for m in source_query.get("move_infos", []) if m.get("move") == move), None)
        if info is None:
            errors.append(f"raw candidate {move}: inherited source lacks the candidate move_info")
    elif location == "root_visits":
        if source_query.get("root_visits") is None:
            errors.append(f"raw candidate {move}: inherited source has no root_visits")
        path = source_query["moves"][len(history_prefix):]
        if (source_query.get("budget_stage"), source_query.get("exec_stage")) not in {
                ("focus_refill", "tier1_probes"), ("tier2", "stability_deepening"),
                ("fallback", "fallback_sweep")}:
            errors.append(f"raw candidate {move}: inherited root_visits source has invalid stages")
        if not path or path[0].partition(":")[2] != move:
            errors.append(f"raw candidate {move}: inherited root_visits source belongs to a different candidate/path")
    else:
        errors.append(f"raw candidate {move}: invalid inherited response location {location!r}")


def _check_raw_evidence(t: dict[str, Any], raw: dict[str, Any], view: ProblemView | None, errors: list[str]) -> None:
    if not isinstance(raw, dict):
        errors.append("raw evidence must be an object")
        return
    pid = t["problem_id"]
    history_prefix = [list(item) for item in view.pre_moves] if view is not None else []
    if raw.get("problem_id") != pid or not isinstance(raw.get("run_id"), str) or not raw.get("run_id"):
        errors.append(f"raw evidence problem_id/run_id does not match {pid}")
        return
    for field in ("input_sha256", "manifest_sha256", "best_status", "evidence_level", "stop_reason"):
        if field not in raw:
            errors.append(f"raw evidence is missing required identity field {field}")
        elif raw[field] != t[field]:
            errors.append(f"raw evidence {field} differs from the trajectory")
    trace_queries = t["query_diagnostics"]
    trace_query_ids = [q["query_id"] for q in trace_queries]
    if len(trace_query_ids) != len(set(trace_query_ids)):
        errors.append("trajectory contains duplicate query_id records")
    query_by_id = {q["query_id"]: q for q in trace_queries}
    raw_exchanges = raw.get("raw_exchanges")
    if not isinstance(raw_exchanges, list):
        errors.append("raw evidence raw_exchanges must be an array")
        return
    valid_exchanges = []
    for index, query in enumerate(raw_exchanges):
        if not isinstance(query, dict):
            errors.append(f"raw evidence raw_exchanges[{index}] must be an object")
            continue
        qid = query.get("query_id")
        structure_ok = True
        if not isinstance(qid, str) or not qid:
            errors.append(f"raw evidence raw_exchanges[{index}].query_id must be a non-empty string")
            continue
        expected_types = {
            "probe_id": ("strict", "lenient", "equal"),
            "budget_stage": ("root_probe", "focus_refill", "tier2", "fallback"),
            "exec_stage": ("tier1_probes", "stability_deepening", "tier2_verification",
                           "classification_and_ko_sente", "fallback_sweep"),
        }
        for field, choices in expected_types.items():
            if query.get(field) not in choices:
                errors.append(f"raw query {qid}: invalid or missing {field} {query.get(field)!r}")
                structure_ok = False
        for field in ("continuation_depth", "root_pre_moves_len", "root_visits"):
            value = query.get(field)
            if not isinstance(value, int) or isinstance(value, bool) or value < 0:
                errors.append(f"raw query {qid}: {field} must be a non-negative integer")
                structure_ok = False
        if not isinstance(query.get("moves"), list) or any(not isinstance(m, str) for m in query.get("moves", [])):
            errors.append(f"raw query {qid}: moves must be a string array")
            structure_ok = False
        infos = query.get("move_infos")
        if not isinstance(infos, list):
            errors.append(f"raw query {qid}: move_infos must be an array")
            structure_ok = False
            infos = []
        for info_index, info in enumerate(infos):
            if not isinstance(info, dict):
                errors.append(f"raw query {qid}: move_infos[{info_index}] must be an object")
                structure_ok = False
                continue
            if not isinstance(info.get("move"), str) or not info.get("move"):
                errors.append(f"raw query {qid}: move_infos[{info_index}].move must be a non-empty string")
                structure_ok = False
            if not isinstance(info.get("visits"), int) or isinstance(info.get("visits"), bool) or info.get("visits") < 0:
                errors.append(f"raw query {qid}: move_infos[{info_index}].visits must be a non-negative integer")
                structure_ok = False
            if not isinstance(info.get("pv"), list) or any(not isinstance(m, str) for m in info.get("pv", [])):
                errors.append(f"raw query {qid}: move_infos[{info_index}].pv must be a string array")
                structure_ok = False
            if "raw_first_reply" in info and info["raw_first_reply"] is not None \
                    and not isinstance(info["raw_first_reply"], str):
                errors.append(f"raw query {qid}: move_infos[{info_index}].raw_first_reply must be a string or null")
                structure_ok = False
        if structure_ok:
            valid_exchanges.append(query)
    raw_query_ids = [q["query_id"] for q in valid_exchanges]
    if len(raw_query_ids) != len(set(raw_query_ids)):
        errors.append("raw evidence contains duplicate query_id records")
    if set(raw_query_ids) != set(trace_query_ids):
        missing = sorted(set(trace_query_ids) - set(raw_query_ids))
        unexpected = sorted(set(raw_query_ids) - set(trace_query_ids))
        errors.append(f"raw evidence query set differs from the trajectory (missing={missing}, unexpected={unexpected})")
    raw_query_by_id = {q["query_id"]: q for q in valid_exchanges}
    raw_query_order = {q["query_id"]: index for index, q in enumerate(raw_exchanges)
                       if isinstance(q, dict) and isinstance(q.get("query_id"), str)}
    for raw_query in valid_exchanges:
        qid = raw_query["query_id"]
        query = query_by_id.get(qid)
        if query is None:
            continue
        if raw_query["probe_id"] != query["probe_id"] or raw_query["budget_stage"] != query["stage"]:
            errors.append(f"raw query {qid}: probe_id/budget_stage differs from the trajectory")
        expected_moves = [f"{color}:{path_move}" for color, path_move in query["history_path"]]
        if raw_query["moves"] != expected_moves:
            errors.append(f"raw query {qid}: moves differ from the trajectory history_path")
        continuation = query["history_path"][len(history_prefix):]
        if raw_query["root_pre_moves_len"] != len(history_prefix) \
                or raw_query["continuation_depth"] != len(continuation) \
                or len(raw_query["moves"]) != len(history_prefix) + len(continuation):
            errors.append(f"raw query {qid}: root/continuation path lengths are inconsistent")
        if raw_query["root_visits"] != query["visits"]:
            errors.append(f"raw query {qid}: root_visits differs from the trajectory query visits")
        _check_query_id_contract(raw_query, query, errors)
    raw_candidates = raw.get("candidates")
    if not isinstance(raw_candidates, list):
        errors.append("raw evidence candidates must be an array")
        return
    valid_candidates = []
    for index, candidate in enumerate(raw_candidates):
        if not isinstance(candidate, dict):
            errors.append(f"raw evidence candidates[{index}] must be an object")
            continue
        if candidate.get("section") not in ("best_moves", "unresolved_moves", "unchecked_candidates") \
                or not isinstance(candidate.get("move"), str) or not candidate.get("move"):
            errors.append(f"raw evidence candidates[{index}] has an invalid section or move")
            continue
        valid_candidates.append(candidate)
    for section in ("best_moves", "unresolved_moves", "unchecked_candidates"):
        expected = {c["move"] for c in t[section]}
        actual = {c["move"] for c in valid_candidates if c.get("section") == section}
        if actual != expected:
            errors.append(f"raw evidence {section} differs from the trajectory")
    trace_candidates = {(section, c["move"]): c for section in ("best_moves", "unresolved_moves")
                        for c in t[section]}
    seen_candidate_keys: set[tuple[Any, Any]] = set()
    for candidate in valid_candidates:
        section = candidate.get("section")
        move = candidate.get("move")
        candidate_key = (section, move)
        if candidate_key in seen_candidate_keys:
            errors.append(f"raw evidence contains duplicate candidate {section}/{move}")
        seen_candidate_keys.add(candidate_key)
        probes = candidate.get("adopted_probes", {})
        disposition = candidate.get("artificial_dependency_disposition")
        if section == "unchecked_candidates":
            fabricated_values = any(candidate.get(field) is not None for field in (
                "status", "evidence_level", "visits_strict", "visits_lenient", "visits_equal"))
            if candidate.get("evaluated") is not False or probes != {} or disposition != "none" or fabricated_values:
                errors.append(f"raw unchecked candidate {move} has fabricated evaluation evidence")
            continue
        trace_candidate = trace_candidates.get((section, move))
        if trace_candidate is None:
            continue
        if candidate.get("evaluated") is not True:
            errors.append(f"raw evaluated candidate {move} is not marked evaluated=true")
        if not isinstance(disposition, str) or not disposition:
            errors.append(f"raw candidate {move}: artificial_dependency_disposition is required")
        if trace_candidate["evidence_level"] != "kRuleProven":
            if not probes:
                errors.append(f"raw candidate {move}: adopted_probes must not be empty for an estimated or unresolved result")
            for required_probe in ("strict", "lenient"):
                if trace_candidate[f"visits_{required_probe}"] > 0 and required_probe not in probes:
                    errors.append(f"raw candidate {move}: adopted {required_probe} probe is missing")
            if (trace_candidate["visits_equal"] is not None or _candidate_requires_equal(trace_candidate)) \
                    and "equal" not in probes:
                errors.append(f"raw candidate {move}: adopted equal probe is missing")
        for field in ("status", "evidence_level", "visits_strict", "visits_lenient", "visits_equal"):
            if candidate.get(field) != trace_candidate[field]:
                errors.append(f"raw candidate {move}: {field} differs from the trajectory")
        if not isinstance(probes, dict):
            errors.append(f"raw candidate {move}: adopted_probes must be an object")
            continue
        adopted_raw_queries = []
        for probe, adopted in probes.items():
            if probe not in ("strict", "lenient", "equal") or not isinstance(adopted, dict):
                errors.append(f"raw candidate {move}: invalid adopted probe {probe}")
                continue
            field = f"visits_{probe}"
            if trace_candidate[field] != adopted.get("visits"):
                errors.append(f"raw candidate {move}: {field} differs from adopted {probe} visits")
            query = query_by_id.get(adopted.get("query_id"))
            raw_query = raw_query_by_id.get(adopted.get("query_id"))
            if query is None or raw_query is None:
                errors.append(f"raw candidate {move}: adopted query {adopted.get('query_id')} is missing")
                continue
            adopted_raw_queries.append(raw_query)
            if query["probe_id"] != probe or raw_query.get("probe_id") != probe:
                errors.append(f"raw candidate {move}: adopted query probe mismatch for {probe}")
            continuation = query["history_path"][len(history_prefix):]
            expected_moves = [f"{color}:{path_move}" for color, path_move in query["history_path"]]
            if raw_query.get("moves") != expected_moves:
                errors.append(f"raw candidate {move}: adopted query history_path differs from the raw exchange")
            if "continuation_depth" in raw_query and raw_query["continuation_depth"] != len(continuation):
                errors.append(f"raw candidate {move}: raw continuation_depth differs from history_path")
            _check_adoption_source(adopted, query, raw_query, move, continuation, errors)
            first_source = adopted.get("first_reply_source", "raw_response")
            if adopted.get("pv_inherited"):
                if first_source != "inherited_from_prior_probe" or adopted.get("raw_first_reply") is not None:
                    errors.append(f"raw candidate {move}: inherited PV requires inherited source and raw_first_reply=null")
                source_id = adopted.get("inherited_from_query_id")
                source_query = raw_query_by_id.get(source_id)
                if source_query is None:
                    errors.append(f"raw candidate {move}: inherited source query {source_id} is missing")
                    continue
                source_trace = query_by_id.get(source_id)
                if source_trace is None:
                    errors.append(f"raw candidate {move}: inherited source query {source_id} is absent from the trajectory")
                    continue
                if source_id == query["query_id"] or raw_query_order[source_id] >= raw_query_order[query["query_id"]]:
                    errors.append(f"raw candidate {move}: inherited source query is not a prior response")
                if source_query.get("probe_id") != probe or source_trace["probe_id"] != probe:
                    errors.append(f"raw candidate {move}: inherited source query probe mismatch")
                if raw_query["moves"][:len(source_query["moves"])] != source_query["moves"]:
                    errors.append(f"raw candidate {move}: inherited source history is not a prefix of the adopted history")
                inherited_location = adopted.get("inherited_from_response_location")
                _check_inherited_source_location(adopted, source_query, query, move, history_prefix, errors)
                adopted_raw_queries.append(source_query)
                _check_adopted_reply(adopted, source_query, move,
                                     source_query.get("continuation_depth", 0), True, inherited_location, errors)
            else:
                if first_source == "none":
                    if adopted.get("raw_first_reply") is not None or adopted.get("effective_first_reply") is not None:
                        errors.append(f"raw candidate {move}: first_reply_source=none requires null raw/effective replies")
                    _check_adopted_reply(adopted, raw_query, move, len(continuation), False,
                                         adopted.get("response_location"), errors)
                elif first_source == "raw_response":
                    _check_adopted_reply(adopted, raw_query, move, len(continuation), False,
                                         adopted.get("response_location"), errors)
                elif first_source == "inherited_from_prior_probe":
                    errors.append(f"raw candidate {move}: inherited_from_prior_probe requires pv_inherited=true")
                else:
                    errors.append(f"raw candidate {move}: unknown first_reply_source {first_source!r}")
            if adopted.get("top_reply_is_artificial"):
                if disposition != "blocked_unresolved":
                    errors.append(f"raw candidate {move}: artificial top reply requires blocked_unresolved disposition")
            if adopted.get("secondary_artificial_ignored"):
                if disposition != "secondary_ignored_legal_top" or not any(
                        m.get("is_artificial_reply") is True for m in raw_query.get("move_infos", [])):
                    errors.append(f"raw candidate {move}: secondary artificial evidence/disposition mismatch")
        if disposition == "blocked_unresolved":
            if section != "unresolved_moves":
                errors.append(f"raw candidate {move}: blocked_unresolved candidate is ranked")
            if not any(m.get("is_artificial_reply") is True
                       for raw_query in adopted_raw_queries for m in raw_query.get("move_infos", [])):
                errors.append(f"raw candidate {move}: blocked_unresolved lacks artificial reply evidence")


def raw_evidence_required(t: dict[str, Any]) -> bool:
    if t["ko_diagnostic"]["involved"] or any(b.get("branch_stop_reason") == "kInsufficientEvidence"
                                            for b in t.get("tier2_branches", [])):
        return True
    return any("artificial" in c["proof_or_probe_source"] or "deepened_pv" in c["proof_or_probe_source"]
               for c in t["best_moves"] + t["unresolved_moves"])


def verify_trajectory_record(
    t: dict[str, Any],
    problem: dict[str, Any] | None = None,
    defaults: dict[str, int] | None = None,
    manifest: dict[str, Any] | None = None,
    *,
    require_complete_root_u: bool = False,
    check_solution_sgf: bool = False,
    raw_evidence: dict[str, Any] | None = None,
    allow_synthetic_rule_proof: bool = False,
) -> list[str]:
    """Semantic read-back assertions for one TrajectoryRecord (schema validation is separate).

    Returns a list of human-readable violations (empty when consistent). With ``problem`` the record's
    identity hash, problem_id, effective budget, history prefixes and goal-proving move (per query mode) are
    checked against the input; with ``manifest`` the manifest_sha256 is checked against the manifest's self
    hash and a frozen solver_config supplies default budget (unless ``defaults`` given) and score-lead policy.
    ``require_complete_root_u`` additionally requires the ledger to equal the legal root set U on a board
    whose input history replays. ``check_solution_sgf`` replays solution_sgf on the original board and
    history and checks its main line starts with the recommendation. ``raw_evidence`` optionally binds the
    candidate visits, adopted query ids, root move_info/root_visits source and artificial-reply disposition
    to the exporter's original handoff record rather than trusting the final trajectory alone.
    ``allow_synthetic_rule_proof`` is a test-harness-only switch for pure sorting/judge fixtures; production
    read-back and scoring leave it false, and record contents cannot enable it.
    """
    errors: list[str] = []
    budget_defaults = defaults
    if budget_defaults is None and manifest is not None:
        budget_defaults = (manifest.get("solver_config") or {}).get("default_budget")
    optimize = problem.get("optimize_sente_and_score", True) if problem is not None else None
    policy = ((manifest or {}).get("solver_config") or {}).get("roi_tiebreak_conflict_policy")
    conflict_policy = policy if policy in ROI_TIEBREAK_CONFLICT_POLICIES else None
    _check_stage_counts(t, errors)
    _check_cancel_samples(t, errors)
    _check_candidates(t, errors, optimize, conflict_policy)
    if not allow_synthetic_rule_proof:
        _check_rule_proof_statuses(t, errors)
    view: ProblemView | None = None
    if problem is not None:
        view = problem_view(problem)
    _check_query_wire_and_tier2(t, view, errors)
    _check_candidate_query_evidence(t, view, errors, raw_evidence)
    if t["framing_error"] == "kHistoryFrameConflict" and t["history_assumption"] != "kVerifiedHistory":
        errors.append("kHistoryFrameConflict requires history_assumption=kVerifiedHistory")
    if problem is not None:
        if t.get("problem_id") != problem.get("problem_id"):
            errors.append(f"trace problem_id {t.get('problem_id')!r} differs from problem problem_id {problem.get('problem_id')!r}")
        expected_input = input_sha256(problem, budget_defaults)
        if t["input_sha256"] != expected_input:
            errors.append(f"input_sha256 {t['input_sha256']} does not match the problem ({expected_input})")
        budget = effective_budget(problem, budget_defaults)
        if t["effective_budget"] != budget:
            errors.append(f"effective_budget {t['effective_budget']} does not match the problem's merged budget {budget}")
        if t["resolved_polarity"] is not None and problem.get("polarity", "kAuto") != "kAuto" \
                and t["resolved_polarity"] != problem["polarity"]:
            errors.append("resolved_polarity contradicts the explicit problem polarity")
        if t["objective_mode"] != problem.get("objective_mode", "kFindBestStatus"):
            errors.append("objective_mode differs from the problem")
        if t["survival_semantics"] != problem.get("survival_semantics", "kLiveInZone"):
            errors.append("survival_semantics differs from the problem")
        if t["preference_order"] != problem.get("preference_order", "kFavorableKoOverSeki"):
            errors.append("preference_order differs from the problem")
        if problem.get("objective_mode") == "kFindSatisfyingMove" \
                and sorted(t["acceptable_statuses"]) != sorted(problem["acceptable_statuses"]):
            errors.append("acceptable_statuses differ from the problem")
        if view.target_coord is not None and t["target_coord"] != coord_to_sgf(*view.target_coord):
            errors.append("target_coord differs from the problem")
        if t["entered_move_selection"] and (view.target_coord is not None or "target_zone" in problem):
            actual_zone = {sgf_to_coord(p) for p in (t["target_zone"] or []) if is_coord(p)}
            expected_zone = view.target_zone if "target_zone" in problem else synthesized_local_target_zone(view)
            if actual_zone != expected_zone:
                errors.append("target_zone differs from the input target's resolved target_zone")
        if t["target_chains"] is not None:
            actual_chains = set(t["target_chains"])
            expected_chains: set[tuple[int, int]] | None = None
            if view.target_coord is not None:
                expected_chains = _chain_at(view.position, view.target_coord)
            elif t["entered_move_selection"] and "target_zone" in problem:
                expected_chains = target_chain_points(view)
            if expected_chains is not None:
                actual_points = {sgf_to_coord(p) for p in actual_chains if is_coord(p)}
                if actual_points != expected_chains:
                    errors.append("target_chains differs from the input target's whole original chain")
            else:
                for point_text in actual_chains:
                    if is_coord(point_text):
                        point = sgf_to_coord(point_text)
                        if point in view.position.black | view.position.white and not _chain_at(view.position, point) <= {
                                sgf_to_coord(p) for p in actual_chains if is_coord(p)}:
                            errors.append("target_chains must contain complete original chains")
                            break
        _check_history_contract(t, view, errors)
        try:
            replay_history(view)
            history_replayable = True
        except DataError:
            history_replayable = False
        if require_complete_root_u and t["entered_move_selection"] and view.history_origin != "kKoOnlyWithoutHistory" \
                and history_replayable:
            u = legal_root_moves(view)
            ledger_list = [c["move"] for c in t["best_moves"] + t["unresolved_moves"]] + [
                u_item["move"] for u_item in t["unchecked_candidates"]]
            ledger_set = set(ledger_list)
            if t["legal_root_candidate_count"] != len(u):
                errors.append(f"legal_root_candidate_count={t['legal_root_candidate_count']} does not equal legal root U size {len(u)}")
            if ledger_set != u:
                missing = sorted(u - ledger_set, key=_move_sort_key)
                extra = sorted(ledger_set - u, key=_move_sort_key)
                errors.append(f"root ledger differs from legal root U (missing {len(missing)} e.g. {missing[:5]}, "
                              f"extra {len(extra)} e.g. {extra[:5]})")
        if check_solution_sgf and history_replayable:
            try:
                lines = solution_lines(view, t["solution_sgf"])
            except (DataError, RecursionError) as exc:
                errors.append(f"solution_sgf is not legally replayable on the original board and history: {exc}")
            else:
                if t["best_moves"]:
                    top = t["best_moves"][0]["move"]
                    if not lines or lines[0][0][1] != top:
                        errors.append("solution main line must start with the recommendation")
                elif t["stop_reason"] == "kRuleTerminated" and lines:
                    errors.append("terminal root cannot have a move")
    if manifest is not None:
        expected_manifest = manifest.get("manifest_sha256")
        if expected_manifest is None or t["manifest_sha256"] != expected_manifest:
            errors.append("manifest_sha256 differs from the loaded manifest")
    if raw_evidence is not None:
        try:
            _check_raw_evidence(t, raw_evidence, view, errors)
        except (AttributeError, KeyError, TypeError, ValueError) as exc:
            errors.append(f"raw evidence structure could not be checked ({exc!r})")
    return errors
