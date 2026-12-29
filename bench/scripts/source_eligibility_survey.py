#!/usr/bin/env python3
"""T8.2 题源资格调查（D10/D11、SEEN、D4/换色整串同构、平移近重复、来源可行性）。

纪律与边界：
- 只读证据包；绝不执行包内脚本，绝不把证据包放入 sys.path，绝不向证据包目录写任何文件。
- 绝不读取候选记录的 `expected`/`purpose` 或构框/求解结果列做筛题；这些列不进入资格判定。
- 输出只含聚合计数、来源元数据事实、题号/条目号标识与 `layout_key` 的 SHA-256 摘要；
  禁止序列化受限 SGF、棋面坐标、答案着法或含坐标的原始 `layout_key`/`translation_key`。
- 本脚本不跑求解器、不构框、不正式抽样、不建集、不开盲测；资格结论用于 T0.4/T0.5 前的裁决依据。

退出码：
- 0：调查完成，证据包自锁哈希、固定版本哈希与内部结构交叉核验全部通过（注意：资格结论本身可以是
  CONDITIONAL_ONLY / QUARANTINED，正式抽样仍为 BLOCKED；退出 0 不代表批准抽样）。
- 1：调查完成并写出报告，但至少一项证据完整性或结构交叉核验失败（详见 JSON `integrity`）。
- 2：用法错误、输入格式错误或输出路径覆盖/落入受保护证据目录（不写任何输出文件）。
"""
from __future__ import annotations

import argparse
import collections
import csv
import hashlib
import io
import json
import os
import pathlib
import re
import sys
from typing import Any, Iterable, Mapping

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import bench_common as bc  # noqa: E402
import check_isomorphism_disjoint as iso_tool  # noqa: E402

TARGET_RULESET = "chinese-ogs"
GGG_COMMIT_CORRECT = "eee12b2e39d59dbe81a8b9eaa7d4f103978d9224"
GGG_COMMIT_TYPO = "eee12b2e39d59dbe81a8b9eaa7d4f103978d9244"
TASUKI2SGF_COMMIT = "b5e717edce8b29cded200929a785a7d29a309bf4"
TASUKI_UPSTREAM_COMMIT = "3e6931959f13d33fc390ad8adbaabc301e4dd404"
AUDIT_V2_SUMS_SHA256_RECORDED = "31bc41cbd8989f45d56050d95cd232cab103b556741cd66eed618c86e7eec332"
AUDIT_V2_SOURCES_SHA256_RECORDED = "48f5d0177ce81ce8162a371d85159402e1024774423108242c0d73d20ecdc4b1"
A24_REV2_LOCK_SHA256_RECORDED = "dcef26e75e5ad155cc37c5e0abb6d6e018cf197fa1ce6160367e37eb05f6a2fc"
B54_LOCK_SHA256_RECORDED = "f65dc04a8763b87fc87a7223639c7ca8d7199682bb6dcb4586f2a6e522e48f43"

POOL_SOURCE_SPECS: dict[str, dict[str, int]] = {
    "cho": {"problems": 117, "candidates": 324},
    "cho-1": {"problems": 900, "candidates": 5762},
    "cho-2": {"problems": 861, "candidates": 6451},
    "cho-3": {"problems": 792, "candidates": 6352},
    "lee-chang-ho": {"problems": 738, "candidates": 6088},
    "ggg": {"problems": 420, "candidates": 4283},
    "gokyoshumyo": {"problems": 520, "candidates": 4768},
    "xxqj": {"problems": 347, "candidates": 3931},
    "hatsuyoron": {"problems": 183, "candidates": 3250},
}

TASUKI_FILE_BY_SOURCE = {
    "gokyoshumyo": "gokyoshumyo.sgf",
    "xxqj": "xxqj.sgf",
    "hatsuyoron": "hatsuyoron.sgf",
    "cho-1": "cho-1.sgf",
    "cho-2": "cho-2.sgf",
    "cho-3": "cho-3.sgf",
    "lee-chang-ho": "lee-chang-ho.sgf",
}

PUBLIC_CANDIDATE_JSONLS = {
    "gokyoshumyo": "candidates/public-domain/gokyoshumyo.jsonl",
    "hatsuyoron": "candidates/public-domain/hatsuyoron.jsonl",
    "xxqj": "candidates/public-domain/xxqj.jsonl",
    "ggg": "candidates/cc-by-nc-sa-gogameguru/ggg.jsonl",
}

SEEN_POOL_EXCLUDE_PER_PROBLEM = {
    "cho-vol1-p057": 2,
    "cho-vol2-p120": 3,
    "cho-vol2-p252": 3,
    "cho-vol2-p345": 3,
    "cho-2-444": 8,
    "cho-2-100": 8,
    "cho-2-71": 5,
    "gokyoshumyo-1-47": 3,
}

ADJUDICATED_NEAR_DUPLICATE_EXCLUDE = {
    "cho-1/cho-1-136": 4,
    "lee-chang-ho/lee-chang-ho-1--23": 4,
}
ADJUDICATED_NEAR_DUPLICATE_CLASS_ID = "L0250"
ADJUDICATED_EXCLUSION_TOTALS = {"classes": 5, "pool_problems": 10, "pool_candidates": 43, "outside_pool_items": 2}

LAYOUT_VARIANT_LABELS = {
    "layout_key（8 种旋转翻转 × 换色，含行棋方）": (True, True, True),
    "盘面、颜色、行棋方都相同（不做任何变换）": (False, False, True),
    "8 种旋转翻转，不换色": (True, False, True),
    "只换色，不旋转翻转": (False, True, True),
    "layout_key 但不看行棋方": (True, True, False),
}

FORBIDDEN_KEYS = {
    "sgf", "rawsgf", "mask_sgf", "masked_sgf_str", "solution_sgf", "solution_lines",
    "answer", "answer_firstmove", "target_coord", "target_zone", "pre_moves", "pv", "line",
    "moves", "ab", "aw", "ae", "ko_recapture_line", "history_path",
}
SGF_VALUE_RE = re.compile(r"(?:^|[^A-Za-z])(?:AB|AW|AE|B|W)\[[a-z]{2}\]")
RAW_COORD_KEY_RE = re.compile(r"(?:B|W|T):-?\d+,-?\d+")


# ---------------------------------------------------------------------------
# Pure helpers (unit-tested without external evidence packages)
# ---------------------------------------------------------------------------

def normalize_location(raw: str) -> str:
    if raw == "centre":
        return "center"
    if raw in ("corner", "edge", "center"):
        return raw
    raise bc.DataError(f"unknown location label {raw!r}")


def classify_direction(raw: str | None) -> str:
    if raw in ("live", "kLive", "TOLIVE"):
        return "TOLIVE"
    if raw in ("kill", "kKill", "TOKILL"):
        return "TOKILL"
    if raw in ("no", "", None):
        return "UNSPECIFIED"
    raise bc.DataError(f"unknown direction label {raw!r}")


def direction_counts(labels: Iterable[str]) -> dict[str, int]:
    out = {"TOLIVE": 0, "TOKILL": 0, "UNSPECIFIED": 0}
    for label in labels:
        if label not in out:
            raise bc.DataError(f"direction label must be canonical, got {label!r}")
        out[label] += 1
    out["stated_total"] = out["TOLIVE"] + out["TOKILL"]
    return out


def stones_box_location(black: set[tuple[int, int]], white: set[tuple[int, int]]) -> str:
    """Audit b31_v2_placement.location rule on the bounding box of all stones (0-based rows/cols).

    corner: box touches lines 1-2 or 18-19 on both axes; edge: on one axis; center: neither.
    Distinct from validate_dataset.position_class (target point in outer 6 lines).
    """
    stones = black | white
    if not stones:
        raise bc.DataError("cannot compute bounding-box location of an empty position")
    rows = [r for r, _ in stones]
    cols = [c for _, c in stones]
    top_bottom = min(rows) <= 1 or max(rows) >= 17
    left_right = min(cols) <= 1 or max(cols) >= 17
    if top_bottom and left_right:
        return "corner"
    if top_bottom or left_right:
        return "edge"
    return "center"


def parse_locator_child_index(locator: str) -> int:
    if "#" not in locator:
        raise bc.DataError(f"locator lacks #child index: {locator!r}")
    _, frag = locator.rsplit("#", 1)
    if re.fullmatch(r"[0-9]+", frag) is None:
        raise bc.DataError(f"locator child index must be ASCII digits: {locator!r}")
    idx = int(frag)
    if idx < 1:
        raise bc.DataError(f"locator child index is 1-based: {locator!r}")
    return idx


def _canonical_points_key(
    black: set[tuple[int, int]],
    white: set[tuple[int, int]],
    to_play: str,
    target: set[tuple[int, int]],
    use_d4: bool,
    allow_swap: bool,
    include_side: bool,
) -> str:
    transforms = bc.d4_transforms() if use_d4 else [bc.d4_transforms()[0]]
    swaps = (False, True) if allow_swap else (False,)
    best: str | None = None
    for swap in swaps:
        b, w = (white, black) if swap else (black, white)
        side = (bc.opposite(to_play) if swap else to_play) if include_side else "-"
        for t in transforms:
            key = ";".join([
                "B:" + ",".join(f"{r},{c}" for r, c in sorted(t(*p) for p in b)),
                "W:" + ",".join(f"{r},{c}" for r, c in sorted(t(*p) for p in w)),
                f"X:{side}",
                "T:" + ",".join(f"{r},{c}" for r, c in sorted(t(*p) for p in target)),
            ])
            if best is None or key < best:
                best = key
    assert best is not None
    return best


def layout_key_without_side(black: set, white: set) -> str:
    return _canonical_points_key(black, white, "B", set(), True, True, False)


def translation_layout_key(black: set, white: set, to_play: str) -> str:
    """Pure-translation review key on whole-board layout (no rotation/reflection/color swap).

    Review lead only: translation across edge/corner boundaries changes life-and-death semantics.
    """
    stones = black | white
    if not stones:
        return f"X:{to_play};empty"
    r0 = min(r for r, _ in stones)
    c0 = min(c for _, c in stones)
    b = ",".join(f"{r - r0},{c - c0}" for r, c in sorted(black))
    w = ",".join(f"{r - r0},{c - c0}" for r, c in sorted(white))
    return f"B:{b};W:{w};X:{to_play}"


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def candidate_review_keys(record: Mapping[str, Any]) -> tuple[tuple[str, str, str], bc.ProblemView]:
    """Build whole-target/layout/translation keys from whitelisted geometry/history fields only.

    Never reads `expected`, `purpose`, framing labels or solver outcomes.
    """
    allowed_fields = (
        "problem_id", "sgf", "history_origin", "target_coord", "target_zone",
        "pre_moves", "initial_ko_point", "history_base_board",
    )
    clean = {k: record[k] for k in allowed_fields if k in record}
    view = bc.problem_view(clean)
    bc.replay_history(view)
    iso_k, layout_k = bc.problem_keys(view)
    return (iso_k, layout_k, bc.translation_key(view)), view


def summarize_key_classes(
    items: Mapping[str, str],
    sources: Mapping[str, str] | None = None,
) -> dict[str, Any]:
    counts: collections.Counter[str] = collections.Counter(items.values())
    src_sets: dict[str, set[str]] = collections.defaultdict(set)
    if sources is not None:
        for item_id, key in items.items():
            src_sets[key].add(sources[item_id])
    size_hist = {
        str(size): sum(1 for v in counts.values() if v == size)
        for size in sorted(set(counts.values())) if size >= 2
    }
    multi_items = sum(v for v in counts.values() if v >= 2)
    cross = (
        sum(1 for k, v in counts.items() if v >= 2 and len(src_sets[k]) > 1)
        if sources is not None else None
    )
    return {
        "items": len(items),
        "distinct_classes": len(counts),
        "multi_member_classes": sum(1 for v in counts.values() if v >= 2),
        "items_in_multi_member_classes": multi_items,
        "class_size_histogram": size_hist,
        "cross_source_classes": cross,
        "single_source_multi_member_classes": (
            sum(1 for v in counts.values() if v >= 2) - cross if cross is not None else None
        ),
    }


def summarize_collision_report(raw: Mapping[str, Any]) -> dict[str, Any]:
    def stats(groups: list) -> dict[str, int]:
        return {
            "groups": len(groups),
            "member_items": sum(len(g) for g in groups),
            "max_group_size": max((len(g) for g in groups), default=0),
        }

    cross = raw["cross_set_collisions"]
    file_names = sorted(raw["files"].keys())
    pair_counts = {f"{a}__{b}": 0 for i, a in enumerate(file_names) for b in file_names[i + 1:]}
    for group in cross:
        present = sorted({m[0] for m in group})
        for i, a in enumerate(present):
            for b in present[i + 1:]:
                pair_counts[f"{a}__{b}"] += 1
    return {
        "files_item_counts": dict(sorted(raw["files"].items())),
        "distinct_isomorphism_classes": raw["distinct_isomorphism_classes"],
        "intra_set_isomorphism_collisions": stats(raw["intra_set_collisions"]),
        "cross_set_isomorphism_collisions": stats(cross),
        "cross_source_pair_collision_groups": pair_counts,
        "layout_only_near_duplicates": stats(raw["layout_only_near_duplicates"]),
        "translation_near_duplicates": stats(raw["translation_near_duplicates"]),
        "note": (
            "近重复组只作人工审查线索不作碰撞剔除：layout_only 为同 layout_key 异 isomorphism_key（同盘异整串目标），"
            "translation 为同 translation_key 异 isomorphism_key（纯平移+同相对目标异 isomorphism_key）。"
            "注意本候选池按‘每棋串生成 live/kill 候选’机械展开，同一源题多个棋串天然共享 layout_key 而目标链不同，"
            "因此 layout_only 组数/member_items 很大属于候选生成设计，不是题源标注了不同目标；源题级歧义应看 4,878 源题的 244 个多题 layout_key 类。"
            "translation_key 锚定最小行列并含目标链相对坐标，比 layout_key 严格得多（同盘异目标因 T 段不同而分开），"
            "跨盘面纯平移且目标相对位置也相同的候选在 16,232 条中为 0 组属正常结果，三种键互补不可互相替代。"
        ),
    }


def guard_output_paths(
    outputs: Iterable[pathlib.Path],
    protected_roots: Iterable[pathlib.Path],
    read_only_files: Iterable[pathlib.Path] = (),
) -> None:
    resolved_out: list[pathlib.Path] = []
    seen_keys: set[str] = set()
    read_only = list(read_only_files)
    input_keys = {bc.os_path_key(p.resolve()) for p in read_only}
    for out in outputs:
        ro = out.resolve()
        key = bc.os_path_key(ro)
        if key in seen_keys:
            raise bc.DataError(f"duplicate output path: {out}")
        seen_keys.add(key)
        if key in input_keys:
            raise bc.DataError(f"output path overwrites a read-only input: {out}")
        resolved_out.append(ro)
    for ro in resolved_out:
        for root in protected_roots:
            rr = root.resolve()
            nr = os.path.normcase(str(ro))
            nroot = os.path.normcase(str(rr))
            try:
                common = os.path.commonpath([nr, nroot])
            except ValueError:
                continue
            if os.path.normcase(common) == nroot:
                raise bc.DataError(f"output path {ro} lies inside protected evidence directory {rr}")
    bc.check_output_file_collisions(resolved_out, read_only)


def find_forbidden_serialization(payload: Any) -> list[str]:
    violations: set[str] = set()

    def walk(obj: Any, path: str) -> None:
        if isinstance(obj, dict):
            for k, v in obj.items():
                ks = str(k)
                if ks.lower() in FORBIDDEN_KEYS:
                    violations.add(f"forbidden key at {path}/{ks}")
                walk(v, f"{path}/{ks}")
        elif isinstance(obj, (list, tuple)):
            for i, v in enumerate(obj):
                walk(v, f"{path}[{i}]")
        elif isinstance(obj, str):
            if SGF_VALUE_RE.search(obj):
                violations.add(f"SGF property value text at {path}")
            if RAW_COORD_KEY_RE.search(obj):
                violations.add(f"raw coordinate key text at {path}")

    walk(payload, "$")
    text = json.dumps(payload, ensure_ascii=False)
    if SGF_VALUE_RE.search(text):
        violations.add("SGF property pattern in serialized JSON")
    if RAW_COORD_KEY_RE.search(text):
        violations.add("raw coordinate key pattern in serialized JSON")
    return sorted(violations)


def find_forbidden_text(text: str) -> list[str]:
    out = []
    if SGF_VALUE_RE.search(text):
        out.append("SGF property pattern")
    if RAW_COORD_KEY_RE.search(text):
        out.append("raw coordinate key pattern")
    return out


# ---------------------------------------------------------------------------
# Eligibility policy (pure, deterministic; never looks at solver/framing outcomes)
# ---------------------------------------------------------------------------

def evaluate_eligibility(profile: Mapping[str, Any]) -> dict[str, Any]:
    tier = profile["licence_tier"]
    conditions = list(profile.get("conditions", []))
    reasons = list(profile.get("reasons", []))

    if tier == "A_cc_by_nc_sa_conditional":
        base = "CONDITIONAL_ONLY"
    elif tier == "B_sl_ocl_conditional":
        base = "CONDITIONAL_ONLY"
    elif tier == "C_classical_pd_conversion_unlicensed":
        base = "CONDITIONAL_ONLY"
    elif tier in (
        "D_modern_restricted",
        "E_uligo_unlicensed_solutions",
        "F_ogs_user_terms_restricted",
        "G_tasuki_derivative_unlicensed",
    ):
        base = "QUARANTINED"
    else:
        raise bc.DataError(f"unknown licence_tier {tier!r}")

    per_use = {
        "t04_t05_freeze": base,
        "regression_200": base,
        "tune_200": base,
        "blind_500": base,
    }
    if base == "CONDITIONAL_ONLY":
        reasons.append(
            "无无条件入集资格：须先完成本行列明的授权、规则（chinese-ogs）、目标/方向标签与原位核实条件，"
            "并经负责人裁定；不得用构框或求解结果筛选。"
        )
    else:
        reasons.append(
            "处于隔离状态：在权利/许可或规则隔离问题解除并经裁决前，不得进入正式建集、发布包或对外盲测题面。"
        )
    return {
        "licence_tier": tier,
        "verdicts": per_use,
        "unconditional_freeze_ready": False,
        "reasons": reasons,
        "required_conditions": conditions,
    }


# ---------------------------------------------------------------------------
# Read-only hashing and input helpers
# ---------------------------------------------------------------------------

def sha256_file_stream(path: pathlib.Path, chunk_size: int = 1 << 20) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(chunk_size)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def verify_sha256sums(package_dir: pathlib.Path) -> dict[str, Any]:
    sums_path = package_dir / "SHA256SUMS"
    result: dict[str, Any] = {
        "package": package_dir.name,
        "sha256sums_present": sums_path.is_file(),
        "sha256sums_sha256": None,
        "entries": 0,
        "verified_ok": 0,
        "missing_count": 0,
        "mismatch_count": 0,
        "missing_relpaths": [],
        "mismatch_relpaths": [],
    }
    if not sums_path.is_file():
        return result
    raw = sums_path.read_bytes()
    result["sha256sums_sha256"] = hashlib.sha256(raw).hexdigest()
    root_resolved = package_dir.resolve()
    for line in raw.decode("utf-8").splitlines():
        if not line.strip():
            continue
        digest, rel = line.split(None, 1)
        rel = rel.strip()
        if rel.startswith("*"):
            rel = rel[1:]
        fpath = (package_dir / rel).resolve()
        if os.path.normcase(os.path.commonpath([os.path.normcase(str(fpath)), os.path.normcase(str(root_resolved))])) != os.path.normcase(str(root_resolved)):
            raise bc.DataError(f"SHA256SUMS path escapes package root: {rel}")
        result["entries"] += 1
        if not fpath.is_file():
            result["missing_count"] += 1
            result["missing_relpaths"].append(rel)
        elif sha256_file_stream(fpath) == digest:
            result["verified_ok"] += 1
        else:
            result["mismatch_count"] += 1
            result["mismatch_relpaths"].append(rel)
    return result


def audit_frozen_package(package_dir: pathlib.Path) -> dict[str, Any]:
    sums_path = package_dir / "SHA256SUMS"
    lock_path = package_dir / "preflight-lock.json"
    sums_bytes = sums_path.read_bytes()
    sums_lines = [ln for ln in sums_bytes.decode("utf-8").splitlines() if ln.strip()]
    out: dict[str, Any] = {
        "package": package_dir.name,
        "sha256sums_entries": len(sums_lines),
        "sha256sums_sha256": hashlib.sha256(sums_bytes).hexdigest(),
        "full_rehash_performed": False,
        "rehash_scope": "preflight-lock.json plus all root-level .json/.md/.txt entries listed in SHA256SUMS (bounded sample)",
        "spot_checked_entries": 0,
        "spot_check_mismatches": [],
    }
    lock_bytes = lock_path.read_bytes()
    out["lock_sha256"] = hashlib.sha256(lock_bytes).hexdigest()
    lock = json.loads(lock_bytes.decode("utf-8"))
    keys_of_interest = [
        "schema_version", "schema", "experiment_id", "stop_stage", "b0_status",
        "a1_approved", "full_safe_disabled_in_rev2", "official_3_keys_executed",
        "official_3_keys_searched", "b_results_read", "budget_increased",
        "formal_main_keys_status", "a_b54_results_status_at_lock", "production_repo_modified",
        "parent_preflight_lock_sha256", "parent_SHA256SUMS_sha256", "parent_sha256sums_sha256",
    ]
    out["lock_fields"] = {k: lock[k] for k in keys_of_interest if k in lock}
    listed = {}
    for ln in sums_lines:
        digest, rel = ln.split(None, 1)
        rel = rel.strip().lstrip("*")
        listed[rel] = digest
    rel_norm_lock = "preflight-lock.json"
    candidates = [rel_norm_lock] if rel_norm_lock in listed else []
    candidates += sorted(
        rel for rel in listed
        if "/" not in rel.strip("./") and rel.endswith((".json", ".md", ".txt")) and (package_dir / rel).is_file()
    )
    for rel in candidates:
        if sha256_file_stream(package_dir / rel) != listed[rel]:
            out["spot_check_mismatches"].append(rel)
    out["spot_checked_entries"] = len(candidates)
    return out


def read_csv_tsv(path: pathlib.Path) -> list[dict[str, str]]:
    with path.open("r", encoding="utf-8", newline="") as f:
        return list(csv.DictReader(f, delimiter="\t"))


def build_source_profile_table(
    pool_metrics: dict[str, dict[str, Any]],
    survey_profiles: dict[str, dict[str, Any]],
) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for sid, prof in survey_profiles.items():
        ev = evaluate_eligibility(prof)
        metrics = pool_metrics.get(sid, {})
        row = {
            "source_id": sid,
            "group": prof["group"],
            "problems_or_entries": prof["problems_or_entries"],
            "entry_count_note": prof.get("entry_count_note", "题目数（非条目混合口径）"),
            "licence_and_rights": prof["licence_text"],
            "fixed_version_or_source": prof["version_text"],
            "original_rules_and_sgf_facts": prof["rules_text"],
            "chinese_ogs_rule_migration": prof["rule_migration_text"],
            "rule_owner_review": (
                "规则不明、PL 缺省/矛盾或含单方面劫许可者：交角色 A 独立复核；未裁决者保持隔离，不进入冻结集。"
                if prof.get("needs_a_rule_review", True)
                else "规则与 PL 仍需按 chinese-ogs 做迁移核验，未裁决前不交正式冻结。"
            ),
            "position_evidence": prof["position_text"],
            "direction_evidence": prof["direction_text"],
            "seen_exposure": prof["seen_text"],
            "d4_color_swap_target_isomorphism": prof["iso_text"],
            "translation_near_duplicates": prof["translation_text"],
            "file_box_location_counts": prof.get("file_box_location_counts", {}),
            "direction_counts": prof.get("direction_counts", {}),
            "layout_key_classes": metrics.get("layout_key_classes", prof.get("layout_key_classes")),
            "metrics_extra": metrics.get("extra", {}),
            "eligibility": ev,
        }
        rows.append(row)
    return rows


# ---------------------------------------------------------------------------
# Static policy profiles (all grounded in verified package texts cited in strings)
# ---------------------------------------------------------------------------

def static_survey_profiles() -> dict[str, dict[str, Any]]:
    p: dict[str, dict[str, Any]] = {}

    tasuki_common_conditions = [
        "古典原作题面与 tasuki 现代录入/转换文本权利分开处理：优先从公有领域原作独立重录，或取得录入文件使用权证明；转换脚本仓库无 LICENSE。",
        "核对 PL/行棋方与目标串标签，交角色 A 复核目标与方向语义（候选 polarity 是按每棋串机械枚举，不是题源标签）。",
        "D11 规则迁移至 chinese-ogs（中国规则数子 + 位置超级劫 PSK），重点核验回提劫与历史相关着法，未裁决题隔离。",
        "文件位置为整理后左上角局部位置；须恢复/核实作者原位或明确降级为非原位研究样本并重新标位置，不得当作原位中腹/边部题。",
        "按 SEEN layout_key 哈希硬排除已见题及其同构，并用 check_isomorphism_disjoint 做 D4+换色+整串目标隔离。",
    ]
    for sid, title, extra_cond in [
        ("gokyoshumyo", "棋经众妙（1812）", "520 题中 346 题（做劫 90、对杀 96、大头鬼 40、连接 74、手筋 46）无题源做活/杀棋方向，须人工标注并区分劫/对杀与纯死活目标。"),
        ("xxqj", "玄玄棋经", "tasuki 转换版无解答与目标标签（PL 仅表示行棋方）；若改用 UliGo 解答树，解答者 Jean-Pierre Vesinet 权利未确认且 UliGo 版有 5 题重放错与 5 题回提劫隔离。"),
        ("hatsuyoron", "发阳论", "183 题均无题源方向标签与解答；仅 18/183 在文件左上两线内，作者原位未经第二副本核实（整盘大图与局部题并存）。"),
    ]:
        p[sid] = {
            "group": "4,878 题池（tasuki 公有领域原作转换）",
            "problems_or_entries": POOL_SOURCE_SPECS[sid]["problems"],
            "licence_tier": "C_classical_pd_conversion_unlicensed",
            "licence_text": "古典原作题面公有领域；Seon82/tasuki2sgf 与上游 tasuki/tsumego 仓库均无许可声明，现代录入文件权利需区分（SOURCES.md v2 第 10 行、第 34 行）。",
            "version_text": f"Seon82/tasuki2sgf 提交 {TASUKI2SGF_COMMIT}；上游 tasuki/tsumego 提交 {TASUKI_UPSTREAM_COMMIT}。",
            "rules_text": "生成 SGF 子题节点带 AB/AW/PL（PL=B/W 仅作行棋方），无 RU、无 KM（原规则与贴目未在 SGF 写明）；无 B/W 解答树、无目标标签。",
            "rule_migration_text": "未迁移核验 -> 隔离待裁决。原规则未写明且存在回提劫可能，不能直接假定与 chinese-ogs（数子+PSK）等价。",
            "position_text": "文件位置非作者原位：整理者把局部题放在左上区域（B3.1 v2 SOURCES.md 行 26、B3.2 v2 CHANGES 第 9 条）。",
            "direction_text": "仅部分节有题源方向；候选 polarity（kLive/kKill）为逐棋串枚举参数，禁止当题源标签。",
            "seen_text": "整个 4,878 池均跑过构框测量（构框测量已见）；其中 291 道方向题曾被用于方向统计，gokyoshumyo 有题命中求解器已见同构。",
            "iso_text": "layout_key/isomorphism_key 覆盖 8 种 D4 × {原色,换色并翻转行棋方}；isomorphism_key 另绑定整串目标链。",
            "translation_text": "文件级挪位使坐标非原位；纯平移近重复以 translation_key/平移审查键报组供人工核对，不作自动碰撞剔除。",
            "needs_a_rule_review": True,
            "reasons": [
                f"《{title}》题面无解答/无完整方向标签，原规则与目标语义未裁决。",
                extra_cond,
            ],
            "conditions": tasuki_common_conditions,
        }

    for sid, title in [
        ("cho-1", "赵治勋《死活辞典》初卷"),
        ("cho-2", "赵治勋《死活辞典》中卷"),
        ("cho-3", "赵治勋《死活辞典》高卷"),
        ("lee-chang-ho", "李昌镐死活题"),
    ]:
        p[sid] = {
            "group": "4,878 题池（现代作品受限）",
            "problems_or_entries": POOL_SOURCE_SPECS[sid]["problems"],
            "licence_tier": "D_modern_restricted",
            "licence_text": "现代作品，受限：不进入公开仓库与发布包；确认使用权后方可用于内部研究评测（SOURCES.md v2 第 13–16 行）。",
            "version_text": f"Seon82/tasuki2sgf 提交 {TASUKI2SGF_COMMIT} 转换文本（tasuki/tsumego {TASUKI_UPSTREAM_COMMIT}）。",
            "rules_text": "SGF 全部 PL[B]（转换默认黑先，不是题源行棋方证据）；无 RU/KM；转换版无解答。",
            "rule_migration_text": "PL[B] 默认黑先须与原著行棋方逐题核对；chinese-ogs（数子+PSK）迁移未核验 -> 隔离。",
            "position_text": "文件位置由整理者放在左上局部（非作者原位已证）；不得用作原位边/中腹配额依据。",
            "direction_text": "题源方向标签 0（polarity_known_from_source=no）；候选极性为机械枚举。",
            "seen_text": "全池已跑构框测量；部分题与求解器已见题共享 layout_key（见已见排除统计）。",
            "iso_text": "同盘跨源别名多（与 gokyoshumyo/cho/lee 等大量 layout_key 重叠）；建集须按 layout_key/目标人工并案。",
            "translation_text": "坐标经整理变换（是否仅平移无第二副本核实），平移审查键仅作线索。",
            "needs_a_rule_review": True,
            "reasons": [f"《{title}》为现代版权受限作品且 SGF PL 全部为转换默认 B。", "使用权未确认，不得进入公开/发布数据集。"],
            "conditions": [
                "确认内部研究评测使用权范围，且与发布包/主仓库隔离（受限源默认不解除 QUARANTINED 供正式 T0.4/T0.5 使用，除非负责人取得明确授权并裁决）。",
                "逐题核对原书行棋方、目标与劫规则，迁移到 chinese-ogs 后由 A 复核。",
                "按 layout_key 已见硬排除与 D4+换色+整串目标去重。",
            ],
        }

    p["cho"] = {
        "group": "4,878 题池（现代作品受限，本地子集）",
        "problems_or_entries": POOL_SOURCE_SPECS["cho"]["problems"],
        "licence_tier": "D_modern_restricted",
        "licence_text": "赵治勋卷一/卷二现代作品子集，带书中正解（受限），不进公开仓库与发布包（SOURCES.md v2 第 17 行）。",
        "version_text": "本地 study-LD-RZ-main/tsumego JSON（数据版本 tsumego-study-LD-RZ-2020-08-18）。",
        "rules_text": "rawsgf 多数根节点缺 PL（109/117 缺、以 turn_color 补齐，8/117 自带 PL；117/117 与 to_move 核对一致）；带 black_ko_rule/white_ko_rule 单方面劫许可（74/43 两种组合），7/117 根节点带 KM[7.5]（其余未写 KM），另有 category/search_goal。",
        "rule_migration_text": "单方面 allow_ko/disallow_ko 约定不等于 chinese-ogs 盘规（PSK+数子）；劫争与贴目场景须 A 独立复核，未裁决隔离。",
        "position_text": "本地子集局部挪位（SOURCES/CHANGES 列入左上局部放置题源），非作者原位已证。",
        "direction_text": "117 题均有题源方向（TOLIVE 103、TOKILL 14）；其中 black_search_goal/white_search_goal 双方视角需统一到行棋方目标。",
        "seen_text": "4 道已见源题中 4 道均为本集合题（cho-vol1-p057、vol2-p120、vol2-p252、vol2-p345），池内另有同构别名；且 117 题已跑构框测量。",
        "iso_text": "与其他 7 个 tasuki 源存在大量 layout_key 重叠（58 道与外部源同 layout_key）；候选极性/目标不同须按整串目标复核。",
        "translation_text": "局部坐标经整理，平移审查仅作人工线索。",
        "needs_a_rule_review": True,
        "reasons": ["现代作品受限且带书中正解（答案树权利与保密隔离要求）。", "black_ko_rule/white_ko_rule 单方面劫许可与 KM 字段不能直接映射为 chinese-ogs 规则。"],
        "conditions": [
            "确认使用权与非公开隔离范围，并取得负责人对受限源是否可用于内部非公开评测的明确裁定。",
            "A 独立复核劫规则字段与 chinese-ogs PSK 的差异及全部解答变化重放；未裁决题隔离。",
            "已见题及 layout_key 同构硬排除（SEEN.md §3）；若 future 求解器再跑真题须按 layout_key 追加登记。",
        ],
    }

    p["ggg"] = {
        "group": "4,878 题池（CC BY-NC-SA 4.0 非商业条件池）",
        "problems_or_entries": POOL_SOURCE_SPECS["ggg"]["problems"],
        "licence_tier": "A_cc_by_nc_sa_conditional",
        "licence_text": "CC BY-NC-SA 4.0（包内副本 sources/gogameguru-LICENSE）：独立管理的非商业研究候选；不合入主仓库与发布包；须署名、非商用、注明修改、相同方式共享。",
        "version_text": f"gogameguru/go-problems 提交 {GGG_COMMIT_CORRECT}（勘误 3 更正 SOURCES.md 行 9 第 39 位笔误 {GGG_COMMIT_TYPO}；NOTICE.md 与 downloads.sh 本即为正确提交）。另 2 道 other 题未纳入本 420。",
        "rules_text": "作者原始 SGF 文件（带完整解答树与评语，易/中/难各 140）；题面无 RU 统一声明 -> 原规则/劫规则须按 chinese-ogs 迁移复核；解答目标需从解答树+注释审定，而非看求解器是否通过。",
        "rule_migration_text": "原题注释为英文目标描述、无统一规则属性；须按 chinese-ogs 数子+PSK 对解答变化逐题重放与规则核验，回提劫/长生/劫材依赖者交 A 复核，未裁决隔离。",
        "position_text": "唯一确认在作者给定位置上的题源（作者原始 SGF；B3.1 v2 SOURCES.md 行 26、B3.2 v2 CHANGES 第 9 条）。",
        "direction_text": "polarity_known_from_source 记为 no（420/420 无机器可读 TOLIVE/TOKILL 字段），但文件含完整解答树与评语；目标极性/目数/先手标签应依据解答与注释人工审定后冻结，绝不按求解通过与否标注。",
        "seen_text": "4,878 池构框测量已覆盖 GGG 全部 420 题（构框测量已见）；B 本次 T8.2 未用任何真题跑求解器。",
        "iso_text": "与古典池存在跨源同布局别名（如与 cho/cho-* 的同 layout_key 组）；入集须按 layout_key 并案 + isomorphism_key（D4+换色+整串目标）跨集合不相交。",
        "translation_text": "作者原位坐标可靠；纯平移近重复仍用 translation_key 报组人工审查（跨边/角平移可能改变死活性质）。",
        "needs_a_rule_review": True,
        "reasons": ["许可为非商业+相同方式共享，须独立管理且能否进内部盲测评分取决于非商业研究范围裁定。", "CC BY-NC-SA 数据不得混入主仓库、发布包或商业用途模型/数据资产。"],
        "conditions": [
            "负责人书面确认使用场景属于非商业研究、独立管理（与主仓库/发布包隔离），并落实署名、修改声明、SA 衍生文件隔离与许可证文本附带。",
            "确认内部盲测评分（非公开基准）是否属于许可允许的非商业研究范围；若否，仅可作内部非商业研究对照集并显著标注。",
            "从作者解答树与注释审定整串目标与 polarity（不以 expected/构框结果/求解结果筛题），完成 chinese-ogs 解答全变化重放与 A 规则复核。",
            "按 SEEN layout_key 排除已见及同构，并用 D4+换色+整串目标与调参集严格不相交。",
        ],
    }

    uli_common_rules = (
        "UliGo 页面与文件无许可声明；解答权利（棋经众妙 Ulrich Goertz、玄玄棋经 Jean-Pierre Vesinet、官子谱贡献者）未确认；"
        "五个文件 goal_stated_by_file 均为 0（文件不写做活/杀棋目标），官子谱多数以目数为目标是官子题而非死活题。"
    )
    uli_cond_base = [
        "取得 UliGo 题面与对应解答作者的书面使用授权（或确认可依法使用的权利基础），未确认前保持 QUARANTINED。",
        "人工审定每题目标串与行棋方（文件多不写 PL/目标；不能盲信首手推 PL 或 TR 三角标记含义）。",
        "在 chinese-ogs（数子+PSK）下重放全部变化，9 道立即回提劫隔离清单所列题先隔离并交 A 人工复核（及 5+4 等重放异常题一并复核）。",
        "核实文件位置与作者原位的关系（B3.2 v2 已撤回‘UliGo 保留原位’表述，只确认文件内坐标）。",
    ]
    uli_specs = [
        ("uligo:qjzm-a", "UliGo 棋经众妙 qjzm-a", 85, ["qjzm-a 85 题中仅 43 题文件写明行棋方（其余由首手推），41 题带 TR 三角标记首手但 TR 含义未经页面确认。"]),
        ("uligo:xxqj", "UliGo 玄玄棋经 xxqj", 347, ["346/347 题文件写明行棋方；存在重放异常（superko/occupied）及 5 道立即回提劫隔离题（17、45、118、156、158）；347 个棋面均已在 tasuki xxqj 池中出现。"]),
        ("uligo:gzp1", "UliGo 官子谱一 gzp1", 539, ["0/539 文件写明 PL（538 由首手推、1 题行棋方未知、1 题无解答变化），文件含官子题而非纯死活题；池内题已计入跨源同构。"]),
        ("uligo:gzp2", "UliGo 官子谱二 gzp2", 557, ["0/557 文件写明 PL；官子谱按目数定输赢居多，非纯做活/杀棋；含 4 道立即回提劫隔离题（290、291、556、557）。"]),
        ("uligo:gzp3", "UliGo 官子谱三 gzp3", 381, ["文件行棋方非显式给定（以 summary.collections 复核值为准）；官子性质为主，目标未由文件声明。"]),
    ]
    for sid, title, n, extra_reasons in uli_specs:
        p[sid] = {
            "group": "B3.2 UliGo 五文件调查池",
            "problems_or_entries": n,
            "licence_tier": "E_uligo_unlicensed_solutions",
            "licence_text": "UliGo 页面（https://www.u-go.net/classic/）与下载文件无许可声明（Flygo 许可仅覆盖该网站自身文字，不覆盖他人题面解答）；解答贡献者权利未确认。",
            "version_text": "UliGo 五个 SGF 文件（下载地址 https://dl.u-go.net/problems/，统计见 B3.2 v2 data/uligo_analysis_reduced.json）。",
            "rules_text": uli_common_rules,
            "rule_migration_text": "chinese-ogs PSK 下已实测检出立即回提劫非法与重放错误 -> 9 道回提劫题硬性隔离；其余亦须逐题规则复核，未裁决隔离。",
            "position_text": "仅有文件内坐标（位置分布按文件外接框统计）；作者原位未确认（B3.2 v2 CHANGES 第 5、9 条撤回‘保留原位’说法）。",
            "direction_text": "goal_stated_by_file=0（五文件全部不写做活/杀棋目标）；target_hint 是脚本按首手触碰弱串的几何启发式，不是题源标签。",
            "seen_text": "未在 4,878 主探测池内逐题跑默认构框（独立扩充调查池）；但其中 488 个棋面与 4,878 池同构（共享构框测量已见暴露与同构别名），另有已见题同构命中（SEEN.md 载 UliGo 官子谱一第 173 棵树）。",
            "iso_text": "五个文件合计 1,909 题、1,518 个不同 layout_key 棋面；主表 layout_key_classes 列取 UliGo summary 的 distinct_layouts（官子谱各文件为 423/472/212，不含无 PL 的 424 号等口径细节见 CHANGES-v2 第 6 条）；官子谱三文件合 1,106 个不同棋面，与玄玄棋经共享 20 个。",
            "translation_text": "B3.2 未对 UliGo 做独立平移不变聚类测量；平移近重复须用 translation_key 补充审查，不作碰撞剔除。",
            "needs_a_rule_review": True,
            "reasons": extra_reasons + ["题面/解答许可未确认、目标与行棋方标签缺失或不完整，按任务卡‘规则不明或与 chinese-ogs 不同者隔离’执行。"],
            "conditions": uli_cond_base,
        }

    new_common_cond = [
        "按 2026-12-17 裁定分类独立管理；取得或核实上游权利链文件，满足 OCL 1.0（1998）署名、版权与许可文本保留、修改内容/日期声明及衍生整体同许可且内容本身不得收费要求。",
        "与 GGG 的 CC BY-NC-SA 4.0 数据分开管理；目前不批准公开入库或再分发（须负责人另行批准发布方式与数字化/解答/标签权利核验）。",
        "人工核实并标定行棋方、整串目标与方向，按 chinese-ogs 重放核验；剔除参考图与非题条目；按 SEEN layout_key 与既有集合做 D4+换色+整串目标隔离。",
    ]
    p["tasuki-new:guanzi-pu"] = {
        "group": "tasuki 上游新增四套（无仓库许可）",
        "problems_or_entries": 1107,
        "entry_count_note": "1,107 个条目（去重文本版口径 1,107 个不同棋面）",
        "licence_tier": "G_tasuki_derivative_unlicensed",
        "licence_text": "tasuki/wangyou 类仓库无许可声明；本套源自 UliGo 官子谱去重整理，UliGo 及解答权利亦未确认，双重权利未清。",
        "version_text": f"tasuki/tsumego 提交 {TASUKI_UPSTREAM_COMMIT} 体系；B3.2 v2 data/tasuki_books.json 与 data/uligo_layouts.json。",
        "rules_text": "官子性质为主、仅题面无解答；tasuki 文本转换版位置/行棋方口径见 B3.2（官子谱副本含 UliGo gzp1 第 424 题无行棋方条目对应的额外棋面，详见 CHANGES-v2 第 6 条）。",
        "rule_migration_text": "官子题规则/目数计算与 chinese-ogs 死活目标不一致，须先筛出题类属性（人工题类审查，非求解结果）并迁移核验 -> 未裁决隔离。",
        "position_text": "UliGo 来源坐标，作者原位未确认。",
        "direction_text": "官子谱多数以目数为输赢目标，不作为做活/杀棋方向标签。",
        "seen_text": "与已探测 4,878 池及 UliGo 官子谱大量重叠（1,107 棋面中仅 1 个不在 UliGo 官子谱 1,106 棋面内；含已见同构别名风险）。",
        "iso_text": "tasuki 官子谱 1,107 棋面 ≈ UliGo 官子谱 1,106 棋面 + 1（UliGo gzp1 第 424 题无 PL 未计入 UliGo layout_key 的条目对应棋面，见 CHANGES-v2 第 6 条）。",
        "translation_text": "未做独立平移不变测量；去重整理已消除部分同布局别名，但目标/官子归属仍需人工审。",
        "needs_a_rule_review": True,
        "reasons": ["tasuki 仓库无许可且上游 UliGo 解答权利未确认；官子谱不是纯死活方向题集，与已探测池高度重叠。"],
        "conditions": new_common_cond,
    }

    p["tasuki-new:gokyo-seimyo"] = {
        "group": "tasuki 上游新增四套（SL 上游 OCL 条件候选）",
        "problems_or_entries": 145,
        "entry_count_note": "145 幅不同图 = 142 道题 + 3 幅参考图（源系列 146 条目，#145/#146 同图；参考图为 SL 第 66、68、69 条）",
        "licence_tier": "B_sl_ocl_conditional",
        "licence_text": "有明确上游许可的条件候选：SL 全站 Open Content License 1.0（1998-07-14，非 1999 OPL）；可复制/分发/修改，须署名来源、保留版权与许可文本、修改写明改动与日期、衍生整体同许可、内容本身不得收费（无‘非商业’条款）。目前不批准公开入库或再分发。",
        "version_text": "原作《碁經精妙》林元美（1778–1861）1835 年第 3 卷；SL 用户 tchan001 2009-04 录入；tasuki 2026-10-13 取每页首图（题名经勘误 1 由误译‘棋经妙解’更正为‘棋经精妙’）。",
        "rules_text": "仅题面图（tasuki 145 图口径），未取用 SL 贡献者解答子页；PL 与注释一方先走存在 1 处不一致（#55），其余 136 一致、9 未注明；源文件未给统一 RU。",
        "rule_migration_text": "PL 矛盾题（#55）先隔离，全部题按 chinese-ogs 数子+PSK 做迁移与行棋方复核，未裁决隔离。",
        "position_text": "古籍题图坐标；是否为原书棋盘原位未经版本核对（录入版本未确认）。",
        "direction_text": "导入题面无逐题做活/杀棋方向标签，SL 解答子页未取用；目标与方向须独立审标（TR 三角标记含义未经页面确认）。",
        "seen_text": "tasuki_books.json 记录与已探测题源同构（棋经众妙 14、赵高卷 8、李昌镐 2、本地赵 1 等别名关系）；正式抽取前仍须做 layout_key 已见与同构排除。",
        "iso_text": "与 4,878 池存在跨源同构别名；146/145/142/3 四级计数不可混用。",
        "translation_text": "未做平移不变聚类；原书图版放置差异可能表现为平移/对称，建集审查时用 translation_key 报组人工核对。",
        "needs_a_rule_review": True,
        "reasons": ["tchan001 录入所据具体古籍版本未确认；3 幅参考图不是题，且 #146=#145 重复链接。", "SL 解答未纳入且 OCL 衍生条款要求整体同许可，与闭源评测资产分发方式存在兼容性审查需求。"],
        "conditions": new_common_cond + [
            "核实 tchan001 2009-04 录入所据的具体版本（版本核验）。",
            "排除参考图 #66/#68/#69 并对 #145/#146 同图去重，按 142 道候选题（而非 145/146）登记分母。",
            "复核 #55 的 PL 与注释矛盾；必要时从 SL 原页直接取题面而非依赖无许可 tasuki 转换文本。",
        ],
    }

    p["tasuki-new:shikatsu-myoki"] = {
        "group": "tasuki 上游新增四套（SL 上游 OCL 条件候选，版本风险高）",
        "problems_or_entries": 120,
        "entry_count_note": "tasuki 取不带 v 的 120 条（四节 48/30/32/10）；SL 系列按 168 题后期版编排（含 48 个 v 变化题）",
        "licence_tier": "B_sl_ocl_conditional",
        "licence_text": "有明确上游许可的条件候选（SL Open Content License 1.0，1998），但版本风险较高；不能笼统称‘公有领域古籍’（1910 年初版，本因坊秀哉 1874–1940）。目前不批准公开入库或再分发。",
        "version_text": "原作《新案詰碁死活妙機》1910 年初版 120 题；SL 按 later edition 168 题分四节编排；tasuki 2026-10-12 取 120 个非 v 条目（文件 DT 2012-10-31 至 2024-10-07）；勘误 1 更正题名误译。",
        "rules_text": "录入者不明（历史页 HTTP 403）；源 SGF #74/#80/#123 把一子记为着法节点、被 tasuki 文本并入局面（对应文本 2-1、2-7、3-6）；PL 与注释一方先走 3 个文件不一致（其余 114 一致、3 未写）。",
        "rule_migration_text": "3 个 PL 不一致文件与 3 个着法节点并入题面的转换差异必须先隔离复核；chinese-ogs PSK 迁移未核验。",
        "position_text": "古籍题图坐标；录入所据版本与后期版编排来源未确认，原位属性未核。",
        "direction_text": "题源给四节目标依次为杀（48）、活（30）、劫（32）、对杀（10）（addendum 1 更正文本）——劫与对杀不等于纯死活 TOLIVE/TOKILL，粒度为节级而非每题审定的整串目标。",
        "seen_text": "与 4,878 池同构记录：cho-3 1、cho-2 1（tasuki_books.json）；仍需全量 layout_key 与跨集 D4 同构审查。",
        "iso_text": "120 个 tasuki 条目对应 120 个文本棋面；但后期版 48 个 v 变化题被省略意味着部分题的完整变化族未纳入，审目标时须核对原题完整变化。",
        "translation_text": "未做平移不变测量；文本转换与版本编排差异需人工复核。",
        "needs_a_rule_review": True,
        "reasons": ["录入者不明（HTTP 403）、录入所据版本与 168 题后期版整理权利链未确认；1910 原作/后期编排/SL 录入三层权利不可混同。", "源 SGF 着法节点并入局面（3 处）与 PL 不一致（3 处）直接影响原盘重放与规则合法性。"],
        "conditions": new_common_cond + [
            "核实录入者身份及录入所据版本；确认 168 题后期版编排（并入变化题、四节结构）是否为仍受保护的现代成果。",
            "隔离并人工核对源 SGF #74/#80/#123（文本 2-1、2-7、3-6）的着法节点并入差异及 3 个 PL 不一致文件。",
            "将节级目标（杀/活/劫/对杀）细化为逐题经审定的目标串、行棋方与 polarity，劫/对杀题单独分类不得混入纯死活配额。",
        ],
    }

    p["tasuki-new:wangyou-qingle-ji"] = {
        "group": "tasuki 上游新增四套（OGS 用户内容受限）",
        "problems_or_entries": 37,
        "entry_count_note": "37 个条目（对应 OGS 题号 188–955）；原书 SL 页称 34 道，二者关系未核对",
        "licence_tier": "F_ogs_user_terms_restricted",
        "licence_text": "继续受限（2026-12-17 裁定）：实际数字化来源为 OGS 用户 xhu98 的第 47 号题集（2014-09-24 建）；OGS 服务条款（Effective Oct 30, 2012）的用户内容许可只授予 Online-Go.com，不授予第三方；tasuki 两个仓库无许可声明。",
        "version_text": "tasuki/wangyou-qingle-ji 提交 659833d（2026-10-05 建，dload.py 调 https://online-go.com/api/v1/puzzles/188 及 collection_summary 下载；AP[puzzle2sgf:0.1] 是脚本写入名）。",
        "rules_text": "37 个 SGF 含英文题名、题面说明、解答树和评注（均属 OGS 用户内容）；5 道有三角标记（含义未确认）；与 SL 所载原书 34 道关系未核对（可能有改编/增补）。",
        "rule_migration_text": "未做 chinese-ogs 全变化规则重放核验；且题源权利受限不得直接建集 -> 隔离。",
        "position_text": "OGS 用户题面坐标，原书原位未核对。",
        "direction_text": "用户题面说明与英文题名非标准 TOLIVE/TOKILL 字段，5 道 TR 标记含义未确认。",
        "seen_text": "与已探测题源有部分同构（tasuki_books.json）；权利受限优先于抽样。",
        "iso_text": "37 个条目对应 37 个不同文本棋面；与原书 34 题及 OGS 改编题的同构/改编关系未逐题审。",
        "translation_text": "未做平移测量。",
        "needs_a_rule_review": True,
        "reasons": ["OGS 用户内容许可仅给 Online-Go.com，tasuki 转载仓库无许可；题集含用户改编/英文评注，37 与原书 34 关系不明。"],
        "conditions": [
            "维持受限隔离；仅做可合法使用影印本来源调查，遵守边界：不联系 xhu98、不注册 OGS 账号。",
            "除非另获权利人与合法影印本授权并核对 37 vs 34 改编关系及 chinese-ogs 规则，否则不得进入任何正式集合。",
        ] + new_common_cond[:1],
    }
    return p


# ---------------------------------------------------------------------------
# Evidence-package scans (read-only)
# ---------------------------------------------------------------------------

def layout_variant_metrics(keys: list[str], sources: list[str]) -> dict[str, Any]:
    cnt = collections.Counter(keys)
    src_sets: dict[str, set[str]] = collections.defaultdict(set)
    for k, s in zip(keys, sources):
        src_sets[k].add(s)
    return {
        "classes": len(cnt),
        "problems_in_classes_of_two_or_more": sum(v for v in cnt.values() if v >= 2),
        "classes_of_size": {str(s): sum(1 for v in cnt.values() if v == s) for s in sorted(set(cnt.values())) if s >= 2},
        "classes_spanning_several_sources": sum(1 for k, v in cnt.items() if v >= 2 and len(src_sets[k]) > 1),
    }


def load_tasuki_roots(tasuki_sgf_dir: pathlib.Path, audit_sums_text: str) -> tuple[dict[str, Any], dict[str, Any]]:
    roots: dict[str, Any] = {}
    expected_hashes: dict[str, str] = {}
    for line in audit_sums_text.splitlines():
        line = line.strip()
        if not line:
            continue
        m = re.match(r"^([0-9a-f]{64})\s+\*?(.+)$", line)
        if m:
            expected_hashes[pathlib.Path(m.group(2)).name] = m.group(1)
    hash_checks = []
    for src, fname in sorted(TASUKI_FILE_BY_SOURCE.items()):
        p = tasuki_sgf_dir / fname
        actual = sha256_file_stream(p) if p.is_file() else None
        expected = expected_hashes.get(fname)
        hash_checks.append({"source": src, "file": fname, "expected_sha256": expected, "actual_sha256": actual, "match": actual is not None and actual == expected})
        root, _ = bc.parse_sgf(p.read_text(encoding="utf-8"))
        roots[fname] = root
    summary = {
        "reference_manifest": "b3-r1-source-audit-v2/sources/tasuki2sgf-generated.sha256",
        "checked_files": len(hash_checks),
        "matched_files": sum(1 for h in hash_checks if h["match"]),
        "files": hash_checks,
    }
    return roots, summary


def collect_pool(
    audit_v2: pathlib.Path,
    tasuki_sgf_dir: pathlib.Path,
    cho_json_dir: pathlib.Path,
) -> tuple[dict[str, Any], dict[str, dict[str, Any]], list[str], dict[str, dict[str, Any]]]:
    problems = []
    discrepancies: list[str] = []

    def check(cond: bool, label: str) -> None:
        if not cond:
            discrepancies.append(label)

    meta_by_src: dict[str, dict[str, Any]] = {}
    for mp in sorted(audit_v2.rglob("*.meta.json")):
        if "v1" in mp.relative_to(audit_v2).parts:
            continue
        src = mp.name[:-len(".meta.json")]
        if src in POOL_SOURCE_SPECS:
            meta_by_src[src] = json.loads(mp.read_text(encoding="utf-8"))
    check(set(meta_by_src) == set(POOL_SOURCE_SPECS), f"meta sources mismatch: {sorted(meta_by_src)}")
    for src, spec in POOL_SOURCE_SPECS.items():
        check(len(meta_by_src.get(src, {})) == spec["problems"], f"{src} meta count != {spec['problems']}")

    p_rows = read_csv_tsv(audit_v2 / "results/problems.tsv")
    check(len(p_rows) == 4878, f"problems.tsv rows {len(p_rows)} != 4878")
    p_by_src_pid: dict[tuple[str, str], dict[str, str]] = {}
    for r in p_rows:
        key = (r["source"], r["problem_id"])
        check(key not in p_by_src_pid, f"duplicate problems.tsv key {key}")
        p_by_src_pid[key] = r

    m_rows = read_csv_tsv(audit_v2 / "candidates/mapping.tsv")
    check(len(m_rows) == 41209, f"mapping.tsv rows {len(m_rows)} != 41209")
    cand_to_srcprob: dict[str, tuple[str, str]] = {}
    cand_count_by_srcprob: collections.Counter[tuple[str, str]] = collections.Counter()
    cand_per_source = collections.Counter()
    for r in m_rows:
        key = (r["source"], r["problem_id"])
        cid = r["candidate_id"]
        check(cid not in cand_to_srcprob, f"duplicate candidate_id {cid}")
        cand_to_srcprob[cid] = key
        cand_count_by_srcprob[key] += 1
        cand_per_source[r["source"]] += 1
    for src, spec in POOL_SOURCE_SPECS.items():
        check(cand_per_source[src] == spec["candidates"], f"{src} mapping candidates {cand_per_source[src]} != {spec['candidates']}")

    roots, tasuki_hash_summary = load_tasuki_roots(
        tasuki_sgf_dir,
        (audit_v2 / "sources/tasuki2sgf-generated.sha256").read_text(encoding="utf-8"),
    )
    check(tasuki_hash_summary["matched_files"] == 7 and tasuki_hash_summary["checked_files"] == 7, "tasuki generated SGF hashes not 7/7")

    # Public candidate records: ONLY read problem_id/sgf/target_coord/history_origin for isomorphism and view checks.
    # `expected` and `purpose` are intentionally never accessed.
    ggg_source_pos: dict[str, tuple[set, set, str]] = {}
    public_candidate_views: dict[str, dict[str, Any]] = {}
    public_view_errors = 0
    public_meta_stone_mismatch = 0
    public_meta_to_move_mismatch = 0
    public_layout_variants_per_srcprob = 0
    srcprob_layouts_seen: dict[tuple[str, str], set[str]] = collections.defaultdict(set)
    for src, rel in sorted(PUBLIC_CANDIDATE_JSONLS.items()):
        for line in (audit_v2 / rel).read_text(encoding="utf-8").splitlines():
            if not line.strip():
                continue
            c = json.loads(line)
            cid = c["problem_id"]
            key = cand_to_srcprob.get(cid)
            if key is None or key[0] != src:
                discrepancies.append(f"{src} candidate {cid} missing from mapping.tsv or wrong source")
                continue
            spid = key[1]
            m = meta_by_src[src][spid]
            try:
                _, view = candidate_review_keys({
                    "problem_id": cid,
                    "sgf": c["sgf"],
                    "history_origin": c.get("history_origin", "kSetupPosition"),
                    "target_coord": c["target_coord"],
                })
            except Exception:
                public_view_errors += 1
                continue
            pos = view.position
            if len(pos.black) + len(pos.white) != m["stones"]:
                public_meta_stone_mismatch += 1
            if pos.to_play != m["to_move"]:
                public_meta_to_move_mismatch += 1
            lk = bc.layout_key(pos.black, pos.white, pos.to_play)
            srcprob_layouts_seen[key].add(lk)
            if src == "ggg" and spid not in ggg_source_pos:
                ggg_source_pos[spid] = (pos.black, pos.white, pos.to_play)
            public_candidate_views[cid] = {
                "source": src,
                "source_problem_id": spid,
                "view": view,
            }
    for k, s in srcprob_layouts_seen.items():
        if len(s) != 1:
            public_layout_variants_per_srcprob += 1
    check(public_view_errors == 0, f"public candidate problem_view errors: {public_view_errors}")
    check(public_meta_stone_mismatch == 0, f"public candidate stone vs meta mismatches: {public_meta_stone_mismatch}")
    check(public_meta_to_move_mismatch == 0, f"public candidate to_move vs meta mismatches: {public_meta_to_move_mismatch}")
    check(public_layout_variants_per_srcprob == 0, f"candidates of same source problem have >1 layout_key: {public_layout_variants_per_srcprob}")

    # Reconstruct all 4,878 source positions in memory only; never serialize stones/coords.
    per_source: dict[str, dict[str, Any]] = {}
    all_lk: dict[str, str] = {}
    all_lk_hash: dict[str, str] = {}
    all_sources_map: dict[str, str] = {}
    all_box_loc: dict[str, str] = {}
    variant_keys: dict[str, list[str]] = {lbl: [] for lbl in LAYOUT_VARIANT_LABELS}
    variant_sources: list[str] = []
    box_counts_pool = collections.Counter()
    direction_pool = []
    seen_aliases = json.loads((audit_v2 / "results/seen_aliases.json").read_text(encoding="utf-8"))
    seen_layout_hashes = {s["layout_key_sha256"] for s in seen_aliases["seen"]}
    seen_hash_verify = []
    seen_hits_by_hash: dict[str, list[str]] = {h: [] for h in sorted(seen_layout_hashes)}

    lk_to_pids: dict[str, list[str]] = collections.defaultdict(list)
    cho_pids: set[str] = set()

    for src in POOL_SOURCE_SPECS:
        items = sorted((pid, p_by_src_pid[(src, pid)]) for (s, pid) in p_by_src_pid if s == src)
        check(len(items) == POOL_SOURCE_SPECS[src]["problems"], f"{src} problems.tsv count mismatch")
        src_dirs = collections.Counter()
        src_dir_labels: list[str] = []
        src_box = collections.Counter()
        src_pl = collections.Counter()
        src_to_move = collections.Counter()
        src_ru_nonempty = 0
        src_km_nonempty = 0
        src_km_values = collections.Counter()
        cho_ko_rules = collections.Counter()
        cho_pl_source = collections.Counter()
        src_meta_loc_match = 0
        src_seen_hit_pids: list[str] = []
        src_seen_hit_cands = 0
        src_trans_keys: dict[str, str] = {}
        src_lk_for_class: dict[str, str] = {}
        src_sources_for_class: dict[str, str] = {}

        for pid, r in items:
            loc = r["source_locator"]
            to_move = r["to_move"]
            km_vals: list[str] = []
            if src in TASUKI_FILE_BY_SOURCE:
                idx = parse_locator_child_index(loc)
                root_node = roots[TASUKI_FILE_BY_SOURCE[src]].children[idx - 1]
                pos = bc._position_from_node(root_node, allow_moves=False)
                if root_node.get("PL"):
                    src_pl[f"has_PL_{root_node.get('PL')[0]}"] += 1
                else:
                    src_pl["missing_PL"] += 1
                if root_node.get("RU"):
                    src_ru_nonempty += 1
                if root_node.get("KM"):
                    km_vals = list(root_node.get("KM"))
                    src_km_nonempty += 1
            elif src == "cho":
                d = json.loads((cho_json_dir / loc).read_text(encoding="utf-8"))
                root_node, _ = bc.parse_sgf(d["rawsgf"])
                if root_node.get("PL"):
                    src_pl[f"has_PL_{root_node.get('PL')[0]}"] += 1
                    cho_pl_source["from_sgf_PL"] += 1
                else:
                    root_node.props.append(bc.SgfProp("PL", [to_move]))
                    src_pl["missing_PL_filled_from_to_move"] += 1
                    cho_pl_source["from_turn_color_to_move"] += 1
                turn_upper = str(d.get("turn_color", "")).upper()
                check(turn_upper == to_move, f"{pid} turn_color != problems.tsv to_move")
                cho_ko_rules[f"B:{d.get('black_ko_rule')}|W:{d.get('white_ko_rule')}"] += 1
                pos = bc._position_from_node(root_node, allow_moves=False)
                if root_node.get("RU"):
                    src_ru_nonempty += 1
                if root_node.get("KM"):
                    km_vals = list(root_node.get("KM"))
                    src_km_nonempty += 1
            elif src == "ggg":
                b, w, x = ggg_source_pos[pid]
                pos = bc.Position(board_size=19, to_play=x, black=set(b), white=set(w))
                src_pl["author_sgf_PL_or_to_move"] += 1
            else:
                raise bc.DataError(f"unhandled pool source {src}")

            src_to_move[pos.to_play] += 1
            for kmv in km_vals:
                src_km_values[kmv] += 1
            meta = meta_by_src[src][pid]
            if meta["to_move"] != pos.to_play or meta["stones"] != len(pos.black) + len(pos.white):
                discrepancies.append(f"{pid} reconstructed position disagrees with meta to_move/stones")
            box_loc = stones_box_location(pos.black, pos.white)
            meta_loc_norm = normalize_location(meta["location"])
            if box_loc != meta_loc_norm or normalize_location(r["stones_location"]) != box_loc:
                discrepancies.append(f"{pid} box location mismatch: computed={box_loc} meta={meta['location']} tsv={r['stones_location']}")
            else:
                src_meta_loc_match += 1

            uid = f"{src}/{pid}"
            lk = bc.layout_key(pos.black, pos.white, pos.to_play)
            lk_h = sha256_text(lk)
            all_lk[uid] = lk
            all_lk_hash[uid] = lk_h
            all_sources_map[uid] = src
            all_box_loc[uid] = box_loc
            lk_to_pids[lk].append(uid)
            if src == "cho":
                cho_pids.add(uid)
            src_lk_for_class[uid] = lk_h
            src_sources_for_class[uid] = src

            variant_keys["layout_key（8 种旋转翻转 × 换色，含行棋方）"].append(lk)
            variant_keys["盘面、颜色、行棋方都相同（不做任何变换）"].append(_canonical_points_key(pos.black, pos.white, pos.to_play, set(), False, False, True))
            variant_keys["8 种旋转翻转，不换色"].append(_canonical_points_key(pos.black, pos.white, pos.to_play, set(), True, False, True))
            variant_keys["只换色，不旋转翻转"].append(_canonical_points_key(pos.black, pos.white, pos.to_play, set(), False, True, True))
            variant_keys["layout_key 但不看行棋方"].append(layout_key_without_side(pos.black, pos.white))
            variant_sources.append(src)

            dlabel = classify_direction(r["polarity_known_from_source"])
            src_dir_labels.append(dlabel)
            direction_pool.append(dlabel)
            src_dirs[dlabel] += 1
            src_box[box_loc] += 1
            box_counts_pool[box_loc] += 1
            if lk_h in seen_layout_hashes:
                src_seen_hit_pids.append(pid)
                src_seen_hit_cands += cand_count_by_srcprob[(src, pid)]
                seen_hits_by_hash[lk_h].append(uid)
            src_trans_keys[uid] = sha256_text(translation_layout_key(pos.black, pos.white, pos.to_play))

        dcounts = direction_counts(src_dir_labels)
        lk_class_summary = summarize_key_classes(src_lk_for_class, src_sources_for_class)
        trans_class_summary = summarize_key_classes(src_trans_keys)
        extra: dict[str, Any] = {
            "tasuki_or_local_pl_distribution": dict(sorted(src_pl.items())),
            "to_move_distribution": dict(sorted(src_to_move.items())),
            "ru_nonempty_nodes": src_ru_nonempty,
            "km_nonempty_nodes": src_km_nonempty,
            "km_value_distribution": dict(sorted(src_km_values.items())),
            "box_location_matches_meta_and_problems_tsv": src_meta_loc_match,
            "candidates_in_mapping": cand_per_source[src],
            "pure_translation_layout_review_classes": trans_class_summary["distinct_classes"],
            "pure_translation_layout_multi_member_groups": trans_class_summary["multi_member_classes"],
        }
        if src == "cho":
            extra["local_ko_rule_field_distribution"] = dict(sorted(cho_ko_rules.items()))
            extra["cho_pl_fill_source"] = dict(sorted(cho_pl_source.items()))
        per_source[src] = {
            "file_box_location_counts": {k: src_box[k] for k in ("corner", "edge", "center")},
            "direction_counts": dcounts,
            "seen_solver_layout_hit_problems_count": len(src_seen_hit_pids),
            "seen_solver_layout_hit_problem_ids": sorted(src_seen_hit_pids),
            "seen_solver_layout_hit_candidates": src_seen_hit_cands,
            "layout_key_classes": lk_class_summary["distinct_classes"],
            "layout_key_multi_member_classes_within_source": lk_class_summary["multi_member_classes"],
            "extra": extra,
        }
    # Verify SEEN 4 self-hashes from reconstructed seen source positions
    for s in seen_aliases["seen"]:
        uid = f"cho/{s['problem_id']}"
        computed_h = all_lk_hash.get(uid)
        seen_hash_verify.append({
            "problem_id": s["problem_id"],
            "layout_key_sha256": s["layout_key_sha256"],
            "recomputed_sha256": computed_h,
            "match": computed_h == s["layout_key_sha256"],
            "pool_problems_sharing_layout_key": len(seen_hits_by_hash.get(s["layout_key_sha256"], [])),
        })
        check(computed_h == s["layout_key_sha256"], f"seen layout hash self-check failed for {s['problem_id']}")

    seen_hit_total_pids = sum(len(v) for v in seen_hits_by_hash.values())
    seen_hit_total_cands = sum(per_source[s]["seen_solver_layout_hit_candidates"] for s in per_source)
    seen_hit_per_pid = {
        uid.split("/", 1)[1]: cand_count_by_srcprob[(uid.split("/", 1)[0], uid.split("/", 1)[1])]
        for h in sorted(seen_hits_by_hash) for uid in sorted(seen_hits_by_hash[h])
    }
    check(seen_hit_total_pids == 8, f"seen pool hit problems {seen_hit_total_pids} != 8")
    check(seen_hit_total_cands == 35, f"seen pool hit candidates {seen_hit_total_cands} != 35")
    check(seen_hit_per_pid == SEEN_POOL_EXCLUDE_PER_PROBLEM, f"seen per-problem candidate counts mismatch: {seen_hit_per_pid}")

    near_layout_hashes = {all_lk_hash.get(uid) for uid in ADJUDICATED_NEAR_DUPLICATE_EXCLUDE}
    check(len(near_layout_hashes) == 1 and None not in near_layout_hashes,
          f"{ADJUDICATED_NEAR_DUPLICATE_CLASS_ID} members do not share one recomputed layout_key")
    near_hash = next(iter(near_layout_hashes))
    near_pool_uids = sorted(uid for uid, digest in all_lk_hash.items() if digest == near_hash)
    check(set(near_pool_uids) == set(ADJUDICATED_NEAR_DUPLICATE_EXCLUDE),
          f"{ADJUDICATED_NEAR_DUPLICATE_CLASS_ID} pool aliases differ from the adjudicated two members: {near_pool_uids}")
    near_per_uid = {uid: cand_count_by_srcprob[tuple(uid.split("/", 1))] for uid in near_pool_uids}
    check(near_per_uid == ADJUDICATED_NEAR_DUPLICATE_EXCLUDE,
          f"{ADJUDICATED_NEAR_DUPLICATE_CLASS_ID} candidate counts mismatch: {near_per_uid}")
    near_per_pid = {uid.split("/", 1)[1]: count for uid, count in sorted(near_per_uid.items())}
    combined_hashes = set(seen_layout_hashes) | near_layout_hashes
    combined_per_pid = dict(seen_hit_per_pid)
    combined_per_pid.update(near_per_pid)
    combined_totals = {
        "classes": len(seen_layout_hashes | near_layout_hashes),
        "pool_problems": seen_hit_total_pids + len(near_pool_uids),
        "pool_candidates": seen_hit_total_cands + sum(near_per_uid.values()),
        "outside_pool_items": 2,
    }
    check(combined_totals == ADJUDICATED_EXCLUSION_TOTALS,
          f"combined exclusion totals {combined_totals} != {ADJUDICATED_EXCLUSION_TOTALS}")
    for src, metrics in per_source.items():
        src_near = {uid: count for uid, count in near_per_uid.items() if uid.startswith(src + "/")}
        metrics["adjudicated_near_duplicate_exclusion"] = {
            "problem_ids": sorted(uid.split("/", 1)[1] for uid in src_near),
            "candidates_count": sum(src_near.values()),
        }

    counts_ref = json.loads((audit_v2 / "results/counts.json").read_text(encoding="utf-8"))
    variant_match = {}
    for label in LAYOUT_VARIANT_LABELS:
        got = layout_variant_metrics(variant_keys[label], variant_sources)
        expected = counts_ref["layouts"][label]
        variant_match[label] = {"computed": got, "audit_counts_json": expected, "match": got == expected}
        check(got == expected, f"layout variant {label} does not match counts.json")

    pool_lk_summary = summarize_key_classes(all_lk_hash, all_sources_map)

    # cho overlap with other sources
    lk_in_srcs: dict[str, set[str]] = collections.defaultdict(set)
    for uid, lk in all_lk.items():
        lk_in_srcs[lk].add(all_sources_map[uid])
    cho_shared_other_source = sum(
        1 for uid in cho_pids if len(lk_in_srcs[all_lk[uid]] - {"cho"}) > 0
    )
    check(cho_shared_other_source == counts_ref["local_cho_problems_with_an_isomorphic_problem_elsewhere"], "cho shared-with-other-sources count mismatch")

    # Public candidate isomorphism / whole-target / translation production collision analysis
    files_keys: dict[str, dict[str, tuple[str, str, str]]] = {src: {} for src in PUBLIC_CANDIDATE_JSONLS}
    for cid, info in public_candidate_views.items():
        src = info["source"]
        v = info["view"]
        iso_k, lk_only = bc.problem_keys(v)
        tk = bc.translation_key(v)
        files_keys[src][cid] = (iso_k, lk_only, tk)
    raw_coll = iso_tool.find_collisions(files_keys)
    public_coll_summary = summarize_collision_report(raw_coll)

    # Author-original direction and location cross-cuts for feasibility ceilings
    center_pool_uids = [uid for uid, loc in all_box_loc.items() if loc == "center"]
    center_pool_distinct_layouts = len({all_lk[uid] for uid in center_pool_uids})
    center_pool_seen_hits = sum(1 for uid in center_pool_uids if all_lk_hash[uid] in combined_hashes)
    author_orig_box = collections.Counter(all_box_loc[f"ggg/{pid}"] for pid in meta_by_src["ggg"])
    author_orig_stated_dir = sum(
        1 for pid in meta_by_src["ggg"]
        if classify_direction(p_by_src_pid[("ggg", pid)]["polarity_known_from_source"]) != "UNSPECIFIED"
    )

    pool_summary = {
        "problems_total": len(all_lk),
        "candidates_total": len(m_rows),
        "sources": per_source,
        "position_semantics_note": (
            "file_box_location 按审计 b31_v2_placement 全盘棋子外接框是否触及 1/2 线或 18/19 线分类（centre 归一化为 center）；"
            "不同于 validate_dataset.position_class（目标点/目标区均值在 6 线内）。"
        ),
        "file_box_location_pool_counts": {k: box_counts_pool[k] for k in ("corner", "edge", "center")},
        "direction_pool_counts": direction_counts(direction_pool),
        "direction_291_layout_classes": None,  # filled below
        "tasuki_generated_sgf_hash_check": tasuki_hash_summary,
        "public_candidate_integrity": {
            "candidate_jsonl_records": len(public_candidate_views),
            "problem_view_or_replay_errors": public_view_errors,
            "stone_count_vs_meta_mismatches": public_meta_stone_mismatch,
            "to_move_vs_meta_mismatches": public_meta_to_move_mismatch,
            "source_problems_with_multiple_candidate_layouts": public_layout_variants_per_srcprob,
            "note": "仅读取 problem_id/sgf/target_coord/history_origin；绝不读取 expected/purpose 或构框结果列。",
        },
        "public_candidate_isomorphism_summary": public_coll_summary,
        "layout_key_pool_summary": pool_lk_summary,
        "layout_variants_vs_counts_json": variant_match,
        "cho_shared_layout_key_with_other_sources": cho_shared_other_source,
        "seen_exclusion": {
            "seen_source_problems": len(seen_aliases["seen"]),
            "seen_layout_key_sha256_hashes": sorted(seen_layout_hashes),
            "self_hash_recomputation": seen_hash_verify,
            "pool_problems_hit": seen_hit_total_pids,
            "pool_candidates_hit": seen_hit_total_cands,
            "pool_hit_candidates_per_problem_id": dict(sorted(seen_hit_per_pid.items())),
            "adjudicated_near_duplicate_exclusion": {
                "class_id": ADJUDICATED_NEAR_DUPLICATE_CLASS_ID,
                "decision": "EXCLUDE",
                "decision_basis": "总控 T8.1/T8.2/T8.3 联合复核：按‘无关外围加子不另算一道题’排除 L0250",
                "layout_key_sha256": near_hash,
                "pool_problem_ids": [uid.split("/", 1)[1] for uid in near_pool_uids],
                "pool_candidates_per_problem_id": near_per_pid,
                "pool_problems_hit": len(near_pool_uids),
                "pool_candidates_hit": sum(near_per_uid.values()),
            },
            "combined_exclusion_after_adjudication": {
                **combined_totals,
                "layout_key_sha256_hashes": sorted(combined_hashes),
                "pool_candidates_per_problem_id": dict(sorted(combined_per_pid.items())),
            },
            "outside_pool_isomorphic_items_documented_in_seen_md": [
                "tasuki 官子谱第 117 题",
                "UliGo 官子谱一第 173 棵树",
            ],
            "hard_exclusion_rule": (
                "SEEN.md §3 规则 2：已见排除必须用 layout_key（不含目标），不能只靠含目标点的 isomorphism_key；"
                "本任务已给 check_isomorphism_disjoint.py 增加 --seen-layout-hashes/--forbid-layout-sha256 并以退出码 1 阻断。"
                "总控复核已裁决叠加 L0250 近重复类；冻结时须使用 combined_exclusion_after_adjudication 的 5 个哈希。"
            ),
            "pending_user_decisions_from_seen_md_s4": [
                "cho-vol1-p057 两条记录未进入求解搜索，是否保留在已见清单由用户决定（当前从严保留并排除其 8 个池内同构/自身共 1 题、2 候选）。",
                "规则 4：今后每用求解器跑一道真实题，须按 layout_key 追加登记全部同构题。B 本次 T8.2 未用真实题跑求解器。",
            ],
        },
        "position_and_direction_ceilings": {
            "author_original_position_confirmed_sources": ["ggg"],
            "author_original_position_ggg_box_counts": {k: author_orig_box[k] for k in ("corner", "edge", "center")},
            "author_original_ggg_stated_polarity_count": author_orig_stated_dir,
            "pool_center_file_box_problems": len(center_pool_uids),
            "pool_center_file_box_distinct_layout_keys": center_pool_distinct_layouts,
            "pool_center_file_box_seen_layout_hits": center_pool_seen_hits,
        },
    }
    # 291 direction layout classes
    dir_keys = {}
    for r in p_rows:
        if classify_direction(r["polarity_known_from_source"]) != "UNSPECIFIED":
            uid = f"{r['source']}/{r['problem_id']}"
            dir_keys[uid] = all_lk_hash[uid]
    pool_summary["direction_291_layout_classes"] = len(set(dir_keys.values()))

    # Attach metrics into source eligibility profiles dynamically
    pool_metrics: dict[str, dict[str, Any]] = {}
    for src in POOL_SOURCE_SPECS:
        pool_metrics[src] = {
            "layout_key_classes": per_source[src]["layout_key_classes"],
            "file_box_location_counts": per_source[src]["file_box_location_counts"],
            "direction_counts": per_source[src]["direction_counts"],
            "extra": per_source[src]["extra"],
        }

    return pool_summary, pool_metrics, discrepancies, per_source


def collect_uligo_and_new_four(survey_v2: pathlib.Path) -> tuple[dict[str, dict[str, Any]], dict[str, Any]]:
    ured = json.loads((survey_v2 / "data/uligo_analysis_reduced.json").read_text(encoding="utf-8"))
    ko = json.loads((survey_v2 / "data/ko_recapture_isolated.json").read_text(encoding="utf-8"))
    ulay = json.loads((survey_v2 / "data/uligo_layouts.json").read_text(encoding="utf-8"))
    tbooks = json.loads((survey_v2 / "data/tasuki_books.json").read_text(encoding="utf-8"))

    discrepancies: list[str] = []
    uli_metrics: dict[str, dict[str, Any]] = {}
    ko_total_check = 0
    ko_isolation_lists = {}
    for cid, payload in ko["collections"].items():
        iso_nums = list(payload["ko_recapture_isolated"])
        ko_isolation_lists[cid] = iso_nums
        ko_total_check += len(iso_nums)
        summary_entry = ured["summary"]["collections"][cid]
        if summary_entry.get("problems_isolated_for_an_illegal_ko_recapture") != iso_nums:
            discrepancies.append(f"{cid} ko isolated list differs between ko_recapture_isolated.json and uli summary")
    if ko_total_check != ko["total"] or ko["total"] != 9:
        discrepancies.append(f"ko isolated total mismatch: computed={ko_total_check} declared={ko['total']}")

    for cid in ("qjzm-a", "xxqj", "gzp1", "gzp2", "gzp3"):
        rows = ured["problems"][cid]
        sref = ured["summary"]["collections"][cid]
        loc_counts = collections.Counter(normalize_location(r["location_in_the_file"]) for r in rows)
        tri_problems = sum(1 for r in rows if r.get("triangle_marked_first_moves", 0) > 0)
        replay_err_problems = sum(1 for r in rows if r.get("replay_errors"))
        side_stated = sum(1 for r in rows if r.get("side_stated_by_file"))
        tri_hist = collections.Counter(str(r.get("triangle_marked_first_moves", 0)) for r in rows)
        tri_hist_ref = {str(k): int(v) for k, v in sref["triangle_marked_first_moves_per_problem"].items()}
        tri_hist_ref_nonzero = {k: v for k, v in tri_hist_ref.items() if v > 0}
        tri_hist_got_nonzero = {k: v for k, v in dict(tri_hist).items() if v > 0}
        if tri_hist_got_nonzero != tri_hist_ref_nonzero:
            discrepancies.append(f"uligo {cid} triangle histogram mismatch vs summary")
        computed = {
            "problems": len(rows),
            "side_stated_by_file": side_stated,
            "problems_with_replay_errors": replay_err_problems,
            "problems_with_triangle_marks": tri_problems,
            "location_in_file_box": {k: loc_counts[k] for k in ("corner", "edge", "center")},
        }
        expected = {
            "problems": sref["problems"],
            "side_stated_by_file": sref["side_stated_by_file"],
            "problems_with_replay_errors": sref["problems_with_replay_errors"],
            "problems_with_triangle_marks": sum(v for k, v in tri_hist_ref.items() if k != "0"),
            "location_in_file_box": {
                "corner": sref["location_of_all_stones"].get("corner", 0),
                "edge": sref["location_of_all_stones"].get("edge", 0),
                "center": sref["location_of_all_stones"].get("centre", 0),
            },
        }
        if computed != expected:
            discrepancies.append(f"uligo {cid} dynamic aggregate mismatch vs summary: {computed} != {expected}")
        uli_metrics[f"uligo:{cid}"] = {
            "layout_key_classes": sref.get("distinct_layouts"),
            "file_box_location_counts": computed["location_in_file_box"],
            "direction_counts": {"TOLIVE": 0, "TOKILL": 0, "UNSPECIFIED": len(rows), "stated_total": 0},
            "extra": {
                "side_stated_by_file": side_stated,
                "side_from_first_move": sref.get("side_from_first_move"),
                "side_unknown": sref.get("side_unknown"),
                "goal_stated_by_file": sref.get("goal_stated_by_file"),
                "problems_with_replay_errors": replay_err_problems,
                "replay_error_kind_counts": sref.get("replay_errors"),
                "problems_with_triangle_marks": tri_problems,
                "ko_recapture_isolated_indices": ko_isolation_lists.get(cid, []),
                "target_hint_geometric_counts_not_labels": sref.get("target_hint"),
            },
        }

    new_metrics: dict[str, dict[str, Any]] = {}
    for bid in ("guanzi-pu", "gokyo-seimyo", "shikatsu-myoki", "wangyou-qingle-ji"):
        b = tbooks[bid]
        new_metrics[f"tasuki-new:{bid}"] = {
            "layout_key_classes": b["distinct_layouts"],
            "direction_counts": {"TOLIVE": 0, "TOKILL": 0, "UNSPECIFIED": b["problems"], "stated_total": 0},
            "extra": {
                "entries": b["problems"],
                "distinct_layouts_as_recorded": b["distinct_layouts"],
                "with_title": b.get("with_title"),
                "with_triangle_marks": b.get("with_triangle_marks"),
                "isomorphic_to_probed_problems": b.get("isomorphic_to_probed_problems"),
                "isomorphic_to_uligo_problems": b.get("isomorphic_to_uligo_problems"),
            },
        }

    overview = {
        "uligo_five_files": ulay.get("five_files"),
        "uligo_guanzipu_three_parts": {
            "distinct_layouts_over_three_parts": ulay.get("distinct_layouts_over_the_three_parts"),
            "sum_of_per_part_counts": ulay.get("sum_of_the_per_part_counts"),
            "layouts_in_more_than_one_part": ulay.get("layouts_in_more_than_one_part"),
            "isomorphic_to_probed": ulay.get("of_them_isomorphic_to_a_probed_problem"),
            "note": "按 CHANGES-v2 第 6 条：UliGo 官子谱三文件合起来是 1,106 个不同棋面；1,086 是按文件顺序归属到首个文件的口径，不可混用。",
        },
        "ko_recapture_isolation": {
            "rule": ko["rule"],
            "total_isolated_problems": ko["total"],
            "collections": ko_isolation_lists,
        },
        "tasuki_new_four_totals": {
            "entries_total": sum(tbooks[b]["problems"] for b in ("guanzi-pu", "gokyo-seimyo", "shikatsu-myoki", "wangyou-qingle-ji")),
            "distinct_layouts_original_stat_scope": 1405,
            "cross_book_duplicate_layouts": 4,
            "reference_diagrams_in_gokyo_seimyo_145": 3,
            "actual_gokyo_seimyo_problem_diagrams": 142,
            "note": "以勘误 1 增补 1 为准：1,409 是条目数（含 3 幅参考图），不是题数；1,405 为原统计口径不同棋面数。",
        },
    }
    merged_metrics = {**uli_metrics, **new_metrics}
    return merged_metrics, {"overview": overview, "discrepancies": discrepancies}


def scan_local_file_links(dirs: Iterable[pathlib.Path], max_depth: int = 3) -> dict[str, Any]:
    link_re = re.compile(r"file:///Users/[A-Za-z0-9_.-]+/[^\s\)\]\"'<>]+")
    total_hits = 0
    files_with_hits = []
    for d in dirs:
        if not d.is_dir():
            continue
        for root, dirnames, filenames in os.walk(d):
            rp = pathlib.Path(root)
            rel_depth = len(rp.relative_to(d).parts)
            dirnames[:] = [
                dn for dn in dirnames
                if dn not in (".git", "build", "node_modules") and not dn.startswith("build-") and rel_depth < max_depth
            ]
            for fn in sorted(filenames):
                p = rp / fn
                if p.suffix.lower() not in (".md", ".json", ".txt"):
                    continue
                try:
                    if p.stat().st_size > 5_000_000:
                        continue
                    text = p.read_text(encoding="utf-8", errors="ignore")
                except OSError:
                    continue
                matches = link_re.findall(text)
                concrete = [m for m in matches if not m.startswith("file:///Users/go4ai/...")]
                if concrete:
                    rel = p.as_posix()
                    files_with_hits.append({"path_tail": rel[-140:], "occurrences": len(concrete)})
                    total_hits += len(concrete)
    return {
        "concrete_file_users_links_total": total_hits,
        "files_containing_them": len(files_with_hits),
        "per_file": sorted(files_with_hits, key=lambda x: x["path_tail"]),
        "interpretation": (
            "扫描到的具体链接样本形如 file:///Users/go4ai/.codex/visualizations/...（Mac 本机可视化/复核文件路径），"
            "Windows 端无法打开；不能替代包内 SHA256SUMS 与共享目录内证据副本。许可/问询专包（b3-p2/b3-permission）中该模式为 0 处，"
            "v1.15 汇总 P1-2 的占位写法 `file:///Users/go4ai/...` 属问题描述引用，本扫描已剔除纯占位符计数。"
        ),
    }


# ---------------------------------------------------------------------------
# Feasibility and assembly
# ---------------------------------------------------------------------------

def build_feasibility(pool_summary: dict[str, Any], survey_v2_overview: dict[str, Any]) -> dict[str, Any]:
    ceilings = pool_summary["position_and_direction_ceilings"]
    box_pool = pool_summary["file_box_location_pool_counts"]
    return {
        "overall_verdict": "NOT_PROVEN_FEASIBLE_FROM_CURRENT_SOURCES",
        "no_source_unconditionally_eligible_now": True,
        "unconditional_freeze_eligible_source_count": 0,
        "formal_t04_t05_sampling_status": "BLOCKED_PENDING_T8_4_DECISION_AND_OWNER_SCOPE_CONFIRMATION",
        "anti_selection_rule": (
            "禁止按求解结果或构框是否通过筛题。可行性判断只使用授权、原位证据、规则核验状态、方向/目标标签、"
            "已见隔离、同构与平移审查以及位置配额结构；文中引用历史构框统计仅作既有审计背景，绝不作为抽样筛选条件。"
        ),
        "regression_200": {
            "required_definition_task_card": "独立回归正例：角、边、中腹三类合计 200（任务卡要求三类覆盖；三类均非零）。",
            "historical_quota_also_recorded": (
                "B3.2/B3.2 v2 README §5/行 89 另记裁定 2 的‘边部 60、局部中腹 40 道真题’口径；"
                "两套口径（合计 200 三类非零 vs 边 60/中腹 40 配额）的分摊关系须负责人在 T0.4 前书面确认。"
            ),
            "evidence_facts": {
                "pool_file_box_counts_4878": box_pool,
                "pool_file_box_center_problems": ceilings["pool_center_file_box_problems"],
                "pool_file_box_center_distinct_layouts": ceilings["pool_center_file_box_distinct_layout_keys"],
                "author_original_only_source": "ggg",
                "author_original_ggg_box_counts": ceilings["author_original_position_ggg_box_counts"],
                "author_original_ggg_stated_polarity_count": ceilings["author_original_ggg_stated_polarity_count"],
                "direction_291_source_stated": pool_summary["direction_pool_counts"],
                "direction_291_author_original_share": 0,
                "direction_291_note": "291 道方向题全部来自非原位已证的本地赵（117）与棋经众妙（174）；作者原位已证的 GGG stated polarity 为 0。",
            },
            "assessment": (
                "现有来源不足以证明可无条件下满足独立回归正例配额：4,878 池文件外接框中腹仅 53 道且主要来自整理放置位置；"
                "唯一作者原位已证的 GGG 中腹只有 14 道、边 68 道且无机器可读题源方向标签、许可为 CC BY-NC-SA 非商业独立管理；"
                "UliGo 虽有文件内边/中腹题但许可与目标/行棋方未确认且已撤回‘保留原位’说法；SL 两系列为条件候选且未批公开入库/再分发、"
                "棋经精妙仅 142 道真题目径且位置/目标未核。不能按构框/求解通过率凑数。"
            ),
            "what_would_make_it_feasible": [
                "负责人确认正例配额口径（角/边/中腹合计 200 的三类最小配额，以及与边 60/局部中腹 40 裁定的关系）与‘中腹/边部’的位置定义（作者原位外接框 vs 目标 6 线桶）。",
                "扩充并核实新的未做构框测量的题源或经确认的原位来源（如作者原始 SGF 或可合法重录版本），优先补齐原位中腹与带目标/方向的边部候选池，使各类在权利、规则、SEEN 排除、同构去重和分层抽样余量后仍有充足候选。",
                "若负责人裁定允许非原位研究样本或放宽原位条件，须明确写入分母与标签规则并重新做 T0.4 前裁决，不得暗中用挪位题充当原位题。",
            ],
        },
        "tune_200": {
            "role": "调参/校准 200（与独立回归、盲测严格隔离）",
            "status": "CONDITIONAL_ONLY_NOT_YET_CERTIFIED",
            "requirements": [
                "与盲测集、独立回归集按 isomorphism_key（D4+换色+整串目标）完全不相交（check_isomorphism_disjoint.py 退出 0）。",
                "按 layout_key 排除全部求解器已见题及同构（--seen-layout-hashes / --forbid-layout-sha256），并人工处理同 layout_key 异目标组。",
                "来源可组合候选：GGG 非商业独立管理池（如负责人批准其调参用途）+ 完成重录/许可与标签核验的古典条件池 + 完成版本核实的 SL 条件池；现代受限源与 UliGo 未授权解答不得混入。",
            ],
            "blockers": "当前无任一来源完成全部前置核验；调参 200 未冻结、未抽样。",
        },
        "blind_500": {
            "role": "盲测 500（最高隔离级别）",
            "status": "CONDITIONAL_ONLY_NOT_YET_CERTIFIED",
            "requirements": [
                "预先登记分层随机抽样方案与主键清单后冻结（T0.6），抽样脚本不得读取构框/求解结果列；抽完即封存哈希并禁止事后换题。",
                "与调参集 isomorphism_key 不相交，同盘异目标组按 layout_groups/人工裁定规则处理；SEEN 采用 layout_key 硬排除（含未来每次求解器真题运行的新登记）。",
                "与构框测量已见的关系须显式裁决：4,878 池全部跑过构框测量，若盲测要求‘对构框测量未见’，须从未做过构框测量的新来源抽取并全程不跑探测构框。",
                "权利约束：CC BY-NC-SA 仅非商业独立研究；SL OCL 条件候选须满足衍生同许可等条款且不默许公开入库；现代受限源与 UliGo 未授权源不得进入对外/发布盲测包。",
                "规则与金标须先经 chinese-ogs 全变化重放与 A/B 交叉复核冻结，再对求解器封闭；绝不用求解器表现反向修改金标。",
            ],
            "blockers": "T0.4/T0.5 未批准、T8.4 未裁决、金标与 chinese-ogs 迁移未完成；严禁启动 500 题盲测。",
        },
        "surveyed_pool_exposure_layers": {
            "layer_1_solver_seen": "SEEN.md 的 4 道源题对应池内 4 类、8 题、35 候选；叠加总控已裁决的 L0250 近重复类后为 5 类、10 题、43 条池内候选，另有池外已见同构 2 条（tasuki 官子谱 #117、UliGo gzp1 #173 树）。",
            "layer_2_framing_measurement_seen": "4,878 池全部跑过构框测量（包括 GGG 420、291 方向题等）；因此‘求解器未见’不等于‘构框测量未见’。",
            "layer_3_publicly_published_problems": "古典书、赵/李现代辞典、GGG、UliGo 题面本身均公开发表过；KataGo b18 网络权重是否训练见过公开题面无法从文件证明，只能按项目定义的求解器/调参已见隔离口径表述，不宣称对网络权重绝对未见。",
            "role_b_this_stage": "角色 B 本次 T8.2 仅用合成题与 A 固定样本轨迹离线读回测试工具，未对任何真实题源运行求解器或构框器。",
        },
        "surveyed_uligo_exposure_note": (
            f"UliGo 五文件共 {survey_v2_overview['overview']['uligo_five_files']['problems']} 题、"
            f"{survey_v2_overview['overview']['uligo_five_files']['distinct_layouts']} 个不同棋面，其中 "
            f"{survey_v2_overview['overview']['uligo_five_files']['among_the_probed']} 个已在 4,878 池出现（同构暴露），"
            f"{survey_v2_overview['overview']['uligo_five_files']['not_among_the_probed']} 个不在 4,878 池中。"
        ),
    }


CSV_COLUMNS = [
    "source_id", "group", "problems_or_entries", "entry_count_note",
    "file_box_corner", "file_box_edge", "file_box_center", "layout_key_classes",
    "dir_TOLIVE", "dir_TOKILL", "dir_UNSPECIFIED",
    "licence_and_rights", "fixed_version_or_source", "original_rules_and_sgf_facts",
    "chinese_ogs_rule_migration", "position_evidence", "direction_evidence", "seen_exposure",
    "d4_color_swap_target_isomorphism", "translation_near_duplicates",
    "v_t04_t05_freeze", "v_regression_200", "v_tune_200", "v_blind_500",
    "reasons_joined", "conditions_joined",
]


def render_csv(rows: list[dict[str, Any]]) -> str:
    buf = io.StringIO()
    w = csv.writer(buf, lineterminator="\n")
    w.writerow(CSV_COLUMNS)
    for r in rows:
        loc = r["file_box_location_counts"]
        d = r["direction_counts"]
        ev = r["eligibility"]
        w.writerow([
            r["source_id"], r["group"], r["problems_or_entries"], r["entry_count_note"],
            loc.get("corner", ""), loc.get("edge", ""), loc.get("center", ""),
            r.get("layout_key_classes", ""),
            d.get("TOLIVE", ""), d.get("TOKILL", ""), d.get("UNSPECIFIED", ""),
            r["licence_and_rights"], r["fixed_version_or_source"], r["original_rules_and_sgf_facts"],
            r["chinese_ogs_rule_migration"], r["position_evidence"], r["direction_evidence"], r["seen_exposure"],
            r["d4_color_swap_target_isomorphism"], r["translation_near_duplicates"],
            ev["verdicts"]["t04_t05_freeze"], ev["verdicts"]["regression_200"],
            ev["verdicts"]["tune_200"], ev["verdicts"]["blind_500"],
            " | ".join(ev["reasons"]), " | ".join(ev["required_conditions"]),
        ])
    return buf.getvalue()


def _md_cell(text: Any) -> str:
    return str(text).replace("|", "\\|").replace("\n", " ")


def render_md(report: dict[str, Any]) -> str:
    lines: list[str] = []
    a = lines.append
    a("# T8.2 题源资格调查表（角色 B，基线 0a5f429）")
    a("")
    a("本表由 `bench/scripts/source_eligibility_survey.py` 离线只读生成；未执行任何证据包脚本，未向证据包写文件，未读取候选 `expected`/`purpose` 或构框/求解结果做筛题。表中不含受限 SGF、棋面坐标或答案着法，只含聚合计数、题号标识和 `layout_key` 的 SHA-256 摘要。")
    a("")
    a("## 0. 总结论与证据完整性")
    a("")
    s = report["summary"]
    a(f"- **无条件可直接进入正式冻结（T0.4/T0.5）的题源数：{s['unconditional_freeze_eligible_source_count']}**；正式 T0.4/T0.5 状态：`{s['formal_t04_t05_sampling_status']}`。")
    a(f"- 资格表行数：{len(report['eligibility_rows'])}（4,878 池 9 源 + UliGo 5 文件 + tasuki 新四套 4 源）；其中 `CONDITIONAL_ONLY` 源 {s['conditional_only_source_rows']} 个、`QUARANTINED` 源 {s['quarantined_source_rows']} 个。")
    a("- 注意：`CONDITIONAL_ONLY` 仅表示满足列明前置条件并经负责人裁定后可作为候选，不表示现在可抽样；`QUARANTINED` 表示权利/许可或规则未裁决前必须隔离。")
    integ = report["integrity"]
    a(f"- 证据完整性与交叉核验：`all_integrity_checks_passed={str(integ['all_integrity_checks_passed']).lower()}`，失败检查数 {len(integ['failed_checks'])}。")
    for p in integ["packages_sha256sums"]:
        a(f"  - `{p['package']}`：SHA256SUMS {p['verified_ok']}/{p['entries']} 通过，缺失 {p['missing_count']}、不符 {p['mismatch_count']}，SHA256SUMS 文件 sha256 `{p['sha256sums_sha256']}`。")
    th = report["pool"]["tasuki_generated_sgf_hash_check"]
    a(f"- 本地固定 tasuki2sgf `{TASUKI2SGF_COMMIT}` 生成 SGF 与审计包 `tasuki2sgf-generated.sha256` 比对：{th['matched_files']}/{th['checked_files']} 一致。")
    if integ["failed_checks"]:
        a("- 失败核验项：")
        for c in integ["failed_checks"]:
            a(f"  - {_md_cell(c)}")
    a("")
    a("## 1. 资格主表（来源、位置、方向、规则与隔离结论）")
    a("")
    a("| 源 | 题数/条目口径 | 文件外接框角/边/中 | layout_key 类数 | 题源方向 活/杀/未写 | 资格档位 | T0.4/T0.5 冻结 | 回归200 | 调参200 | 盲测500 |")
    a("|---|---:|---:|---:|---|---|---|---|---|---|")
    for r in report["eligibility_rows"]:
        loc = r["file_box_location_counts"]
        d = r["direction_counts"]
        v = r["eligibility"]["verdicts"]
        if loc:
            box_s = f"{loc.get('corner', 0)} / {loc.get('edge', 0)} / {loc.get('center', 0)}"
        else:
            box_s = "未统一测量（见该源备注）"
        d_s = f"{d.get('TOLIVE', 0)} / {d.get('TOKILL', 0)} / {d.get('UNSPECIFIED', 0)}" if d else "-"
        a(f"| `{_md_cell(r['source_id'])}` | {r['problems_or_entries']} | {box_s} | {r.get('layout_key_classes') or '-'} | {d_s} | `{r['eligibility']['licence_tier']}` | `{v['t04_t05_freeze']}` | `{v['regression_200']}` | `{v['tune_200']}` | `{v['blind_500']}` |")
    a("")
    a("> 位置口径：上表角/边/中为审计 `stones_box_location` 全盘棋子外接框触及 1/2 或 18/19 线的分类（原始拼写 `centre` 已归一化为 `center`），不是 `validate_dataset.position_class` 的目标 6 线桶；文件位置不等于作者原位（见下表与逐源备注）。tasuki 新四套的盒位置未在 B3.2 统一按同口径列表，故标“未统一测量”并在各源备注说明。")
    a("")
    a("## 2. 权利、规则（chinese-ogs）、方向、位置与同构/平移明细")
    a("")
    for r in report["eligibility_rows"]:
        ev = r["eligibility"]
        a(f"### `{r['source_id']}` — {r['group']}")
        a(f"- 规模口径：{r['problems_or_entries']}；{r['entry_count_note']}。`layout_key` 类数：{r.get('layout_key_classes')}。")
        a(f"- 授权与范围：{r['licence_and_rights']}")
        a(f"- 固定版本/来源：{r['fixed_version_or_source']}")
        a(f"- 原规则与 SGF 事实：{r['original_rules_and_sgf_facts']}")
        a(f"- 向 `{TARGET_RULESET}` 迁移与 A 复核：{r['chinese_ogs_rule_migration']} {r['rule_owner_review']}")
        a(f"- 位置：{r['position_evidence']}")
        a(f"- 方向：{r['direction_evidence']}")
        a(f"- 已见暴露：{r['seen_exposure']}")
        a(f"- D4/换色/整串目标同构：{r['d4_color_swap_target_isomorphism']}")
        a(f"- 平移近重复：{r['translation_near_duplicates']}")
        if r["metrics_extra"]:
            extra_compact = json.dumps(r["metrics_extra"], ensure_ascii=False, sort_keys=True)
            a(f"- 实测结构指标（JSON 同步收录）：`{_md_cell(extra_compact)}`")
        a(f"- 阻断/保留理由：{'；'.join(ev['reasons'])}")
        a(f"- 正式纳入前必做：{'；'.join(ev['required_conditions'])}")
        a("")

    a("## 3. 同构、近重复与已见隔离专项核验")
    a("")
    pool = report["pool"]
    lks = pool["layout_key_pool_summary"]
    a(f"- 4,878 池 `layout_key`（8 D4 × 换色并翻转行棋方，含行棋方；`bc.layout_key` 已含换色）：{lks['distinct_classes']} 类；多成员类 {lks['multi_member_classes']} 个（大小分布 {lks['class_size_histogram']}，共 {lks['items_in_multi_member_classes']} 题）；跨源多成员类 {lks['cross_source_classes']}、仅单源内多成员类 {lks['single_source_multi_member_classes']}。")
    a("- 五种布局等价口径独立重算并与 `counts.json.layouts` 比对：")
    for label, vm in pool["layout_variants_vs_counts_json"].items():
        a(f"  - {_md_cell(label)}：计算 {vm['computed']['classes']} 类，审计记录 {vm['audit_counts_json']['classes']} 类，一致=`{str(vm['match']).lower()}`。")
    a(f"- 本地 `cho` 117 题中与其他源共享同一 `layout_key` 的题数：{pool['cho_shared_layout_key_with_other_sources']}（与 `counts.json` 一致）。")
    pub = pool["public_candidate_isomorphism_summary"]
    a(f"- 4 个公开候选 JSONL（共 {sum(pub['files_item_counts'].values())} 条候选，`problem_view`+`replay_history` 全过，目标点均为棋串棋子；源级 `sgf` 每源题内 layout_key 唯一）：D4+换色+整串目标 `isomorphism_key` 类 {pub['distinct_isomorphism_classes']}；源内同构碰撞组 {pub['intra_set_isomorphism_collisions']['groups']}（涉及 {pub['intra_set_isomorphism_collisions']['member_items']} 候选）；4 源之间跨源同构组 {pub['cross_set_isomorphism_collisions']['groups']}（涉及 {pub['cross_set_isomorphism_collisions']['member_items']} 候选）。")
    a(f"- 同 `layout_key` 异整串目标近重复组：{pub['layout_only_near_duplicates']['groups']}（{pub['layout_only_near_duplicates']['member_items']} 候选）——自动 `isomorphism_key` 检查会放过同盘异目标；但此处数量大主要源于‘每棋串机械生成候选’的设计（同一源题各棋串天然同盘异目标链），不能把这些候选全当作重复题源题。源题级真正需要人工并案的是 4,878 源题的 4,597 个 `layout_key` 类中的 {lks['multi_member_classes']} 个多题类（{lks['items_in_multi_member_classes']} 题，其中跨源 {lks['cross_source_classes']} 类、仅集内 {lks['single_source_multi_member_classes']} 类）。")
    a(f"- 同 `translation_key`（纯平移、不旋转翻转，锚定最小行列且含目标链相对坐标）异目标近重复组：{pub['translation_near_duplicates']['groups']}（{pub['translation_near_duplicates']['member_items']} 候选）。为 0 的原因：同盘异目标候选的相对目标不同（`T:` 段不同）已被 `translation_key` 分开，而不同盘面的 16,232 条候选中没有恰好构成‘全盘纯平移且目标相对位置一致’的非平凡配对。结论：平移键只作特定平移变体的审查线索，抓‘同盘异目标’必须靠 `layout_key`，抓跨源平移同形需用平移审查（源级纯平移布局多成员组已逐源列入 `extra.pure_translation_layout_multi_member_groups`），三者互补。")
    se = pool["seen_exclusion"]
    a(f"- SEEN 硬排除：4 道源题的 4 个 `layout_key` sha256 自哈希重算全部一致（{sum(1 for x in se['self_hash_recomputation'] if x['match'])}/4），池内命中 {se['pool_problems_hit']} 道题、{se['pool_candidates_hit']} 条候选，逐题候选数与 SEEN.md §3 完全相符：")
    for h in se["seen_layout_key_sha256_hashes"]:
        a(f"  - `{h}`")
    near = se["adjudicated_near_duplicate_exclusion"]
    combined = se["combined_exclusion_after_adjudication"]
    a(f"- 总控已裁决近重复排除类 `{near['class_id']}`：{near['decision_basis']}；成员 {near['pool_problem_ids']}，"
      f"各题候选数 {near['pool_candidates_per_problem_id']}，layout_key sha256 `{near['layout_key_sha256']}`。")
    a(f"- 叠加后的硬排除总计：**{combined['classes']} 类、{combined['pool_problems']} 题、{combined['pool_candidates']} 条池内候选**；"
      f"池外另 {combined['outside_pool_items']} 条。逐题候选数：{combined['pool_candidates_per_problem_id']}。")
    for h in combined["layout_key_sha256_hashes"]:
        a(f"  - 冻结排除哈希 `{h}`")
    a(f"- 池外已见同构（SEEN.md 记录）：{'、'.join(se['outside_pool_isomorphic_items_documented_in_seen_md'])}。")
    a(f"- 规则：{se['hard_exclusion_rule']}")
    for item in se["pending_user_decisions_from_seen_md_s4"]:
        a(f"- 待用户决定/纪律：{item}")
    a("")
    a("## 4. UliGo 与 tasuki 新四套的专项核验")
    a("")
    uo = report["extended_survey"]["overview"]
    ko = uo["ko_recapture_isolation"]
    a(f"- `chinese-ogs`（位置超级劫 PSK）下立即回提劫非法隔离清单（`ko_recapture_isolated.json`，合计 {ko['total_isolated_problems']} 题，与 `uligo_analysis_reduced.json` 逐集合一致）：")
    for cid, nums in ko["collections"].items():
        a(f"  - `{cid}`：{nums if nums else '无'}")
    a("- 各 UliGo 文件实测复核补充：")
    for r in report["eligibility_rows"]:
        if r["source_id"].startswith("uligo:"):
            ex = r["metrics_extra"]
            a(f"  - `{r['source_id']}`：题数 {r['problems_or_entries']}，文件写 PL {ex['side_stated_by_file']}（首手推 {ex['side_from_first_move']}、未知 {ex['side_unknown']}），重放异常题 {ex['problems_with_replay_errors']}（{ex['replay_error_kind_counts']}），带三角标记题 {ex['problems_with_triangle_marks']}，文件外接框角/边/中 {r['file_box_location_counts']}。")
    tnew = uo["tasuki_new_four_totals"]
    a(f"- tasuki 新四套总数口径：{tnew['note']} 条目合计 {tnew['entries_total']}，跨套重复棋面 {tnew['cross_book_duplicate_layouts']}，原统计口径不同棋面 {tnew['distinct_layouts_original_stat_scope']}；棋经精妙 145 图含 {tnew['reference_diagrams_in_gokyo_seimyo_145']} 幅参考图（实际题目图 {tnew['actual_gokyo_seimyo_problem_diagrams']}）。")
    a(f"- 431 对 tasuki↔UliGo 同 layout_key 配对的坐标关系（B3.2 v2 CHANGES 第 5 条）：位置相同 7、差旋转 127、差翻转 297，差平移 0、换色 0、行棋方变化 0；因 `layout_key` 含 D4/换色且不含平移，v1‘挪位对构框测量影响为零’与‘UliGo 保留原位’均被撤回。")
    a("")

    f = report["feasibility"]
    a("## 5. 独立回归正例 200 / 调参 200 / 盲测 500 来源可行性")
    a("")
    a(f"- 总判断：`{f['overall_verdict']}`。{f['anti_selection_rule']}")
    r200 = f["regression_200"]
    a("### 独立回归正例 200")
    a(f"- 任务卡口径：{r200['required_definition_task_card']}")
    a(f"- 历史裁定口径并存说明：{r200['historical_quota_also_recorded']}")
    a(f"- 评估：{r200['assessment']}")
    for w in r200["what_would_make_it_feasible"]:
        a(f"  - 补证路径：{w}")
    for key, title in [("tune_200", "调参 200"), ("blind_500", "盲测 500")]:
        blk = f[key]
        a(f"### {title}（{blk['status']}）")
        for req in blk["requirements"]:
            a(f"- {req}")
        a(f"- 当前阻断：{blk['blockers']}")
    a("### 已见的三层口径（防止把‘公开题面’或‘构框已测’与‘求解器未见’混同）")
    for v in f["surveyed_pool_exposure_layers"].values():
        a(f"- {v}")
    a(f"- {f['surveyed_uligo_exposure_note']}")
    a("")

    a("## 6. 封存包与本地链接只读核验")
    a("")
    for fp in report["sealed_packages"]:
        a(f"- `{fp['package']}`：SHA256SUMS {fp['sha256sums_entries']} 行（sha256 `{fp['sha256sums_sha256']}`），`preflight-lock.json` sha256 `{fp['lock_sha256']}`；抽查 {fp['spot_checked_entries']} 项根级清单文件哈希，不符 {len(fp['spot_check_mismatches'])} 项（未做全量 623/169 项大文件重哈希，范围已注明）。锁字段 `{_md_cell(json.dumps(fp['lock_fields'], ensure_ascii=False, sort_keys=True))}`")
    chain = report["sealed_parent_chain"]
    a(f"- A24 父子锁链哈希核对：{chain}")
    lnk = report["local_file_links"]
    a(f"- Mac 本地 `file:///Users/...` 链接扫描：具体链接 {lnk['concrete_file_users_links_total']} 处、分布于 {lnk['files_containing_them']} 个 `.md/.json` 文件（深度≤3、剔除 build 目录、剔除纯占位符写法）。{lnk['interpretation']}")
    a("")
    a("## 7. 勘误优先级与引用口径")
    a("")
    a("本报告按以下优先级合并证据文本（原包均不改动，自锁哈希已核）：")
    for item in report["source_precedence"]:
        a(f"- {item}")
    a("")
    return "\n".join(lines) + "\n"


def build_integrity(
    pkg_hashes: list[dict[str, Any]],
    pool_disc: list[str],
    ext_disc: list[str],
    frozen: list[dict[str, Any]],
) -> dict[str, Any]:
    failed: list[str] = []
    for p in pkg_hashes:
        if not p["sha256sums_present"] or p["missing_count"] or p["mismatch_count"]:
            failed.append(f"{p['package']} SHA256SUMS check failed: verified={p['verified_ok']}/{p['entries']}")
    audit_pkg = next((p for p in pkg_hashes if p["package"] == "b3-r1-source-audit-v2"), None)
    if audit_pkg is not None:
        if audit_pkg["sha256sums_sha256"] != AUDIT_V2_SUMS_SHA256_RECORDED:
            failed.append("audit-v2 SHA256SUMS sha256 differs from erratum-3 recorded fingerprint")
    for f in frozen:
        if f["spot_check_mismatches"]:
            failed.append(f"{f['package']} spot-check mismatches: {f['spot_check_mismatches']}")
    failed.extend(pool_disc)
    failed.extend(ext_disc)
    return {
        "all_integrity_checks_passed": not failed,
        "failed_checks": failed,
        "packages_sha256sums": pkg_hashes,
        "note": "只核对证据完整性、固定版本哈希与题源结构一致性；题源能否入集由 eligibility_rows 单独判定。",
    }


def run_survey(args: argparse.Namespace) -> tuple[int, dict[str, Any] | None, str | None]:
    audit_v2 = pathlib.Path(args.audit_v2)
    tasuki_sgf_dir = pathlib.Path(args.tasuki_sgf_dir)
    cho_json_dir = pathlib.Path(args.cho_json_dir)
    survey_v2 = pathlib.Path(args.survey_v2)
    licence_v2 = pathlib.Path(args.licence_v2)
    parent = pathlib.Path(args.evidence_parent) if args.evidence_parent else audit_v2.resolve().parent

    protected_roots = [
        audit_v2, tasuki_sgf_dir, cho_json_dir, cho_json_dir.parent, survey_v2, licence_v2,
        parent / "b3-r1-source-audit-v2-erratum-3",
        parent / "b3-2-source-survey-v2-erratum-1",
        parent / "b3-2-source-survey-v2-erratum-1-addendum-1",
        parent / "a24-controlled-containment-experiment-r1",
        parent / "a24-controlled-containment-experiment-r1-rev1",
        parent / "a24-controlled-containment-experiment-r1-rev2",
        parent / "b54-controlled-placement-experiment-r1",
    ]
    outputs = [pathlib.Path(p) for p in (args.out_json, args.out_csv, args.out_md) if p]
    try:
        guard_output_paths(outputs, protected_roots)
    except bc.DataError as exc:
        sys.stderr.write(f"output path refused: {exc}\n")
        return 2, None, str(exc)

    pkg_dirs = [
        audit_v2,
        parent / "b3-r1-source-audit-v2-erratum-3",
        survey_v2,
        parent / "b3-2-source-survey-v2-erratum-1",
        parent / "b3-2-source-survey-v2-erratum-1-addendum-1",
        licence_v2,
    ]
    pkg_hashes = [verify_sha256sums(d) for d in pkg_dirs]
    pool_summary, pool_metrics, pool_disc, per_source = collect_pool(audit_v2, tasuki_sgf_dir, cho_json_dir)

    # Cross-check cho rawsgf hash manifest fingerprint recorded in erratum-3
    sources_sha = sha256_file_stream(audit_v2 / "SOURCES.md")
    pool_summary["audit_v2_sources_md_sha256"] = sources_sha
    pool_summary["audit_v2_sources_md_matches_erratum3_recorded"] = (sources_sha == AUDIT_V2_SOURCES_SHA256_RECORDED)
    if not pool_summary["audit_v2_sources_md_matches_erratum3_recorded"]:
        pool_disc.append("SOURCES.md sha256 differs from erratum-3 recorded value")

    # GGG commit typo/correct occurrence facts (erratum-3 verification, read-only text search)
    sources_text = (audit_v2 / "SOURCES.md").read_text(encoding="utf-8")
    notice_text = (audit_v2 / "candidates/cc-by-nc-sa-gogameguru/NOTICE.md").read_text(encoding="utf-8")
    downloads_text = (audit_v2 / "sources/downloads.sh").read_text(encoding="utf-8")
    pool_summary["ggg_commit_pinning"] = {
        "correct_commit": GGG_COMMIT_CORRECT,
        "typo_commit": GGG_COMMIT_TYPO,
        "correct_len_40_hex": len(GGG_COMMIT_CORRECT) == 40 and bool(re.fullmatch(r"[0-9a-f]{40}", GGG_COMMIT_CORRECT)),
        "typo_only_in_sources_md_line9": (
            sources_text.count(GGG_COMMIT_TYPO) == 1
            and GGG_COMMIT_TYPO not in notice_text
            and GGG_COMMIT_TYPO not in downloads_text
            and GGG_COMMIT_CORRECT in notice_text
            and GGG_COMMIT_CORRECT in downloads_text
        ),
        "citation_rule": "GGG 提交号引用一律以 b3-r1-source-audit-v2-erratum-3 更正后的值为准（仅第 39 位 4->2）。",
    }
    if not pool_summary["ggg_commit_pinning"]["correct_len_40_hex"]:
        pool_disc.append("GGG_COMMIT_CORRECT is not 40-hex")

    # SEEN layout_key hashes from SEEN.md self-test cross-check already in collect_pool.
    frozen_dirs = [
        parent / "a24-controlled-containment-experiment-r1",
        parent / "a24-controlled-containment-experiment-r1-rev1",
        parent / "a24-controlled-containment-experiment-r1-rev2",
        parent / "b54-controlled-placement-experiment-r1",
    ]
    frozen = [audit_frozen_package(d) for d in frozen_dirs]
    f_by_name = {f["package"]: f for f in frozen}
    r1 = f_by_name["a24-controlled-containment-experiment-r1"]
    rev1 = f_by_name["a24-controlled-containment-experiment-r1-rev1"]
    rev2 = f_by_name["a24-controlled-containment-experiment-r1-rev2"]
    b54 = f_by_name["b54-controlled-placement-experiment-r1"]
    chain_checks = {
        "a24_rev1_parent_lock_matches_r1": rev1["lock_fields"].get("parent_preflight_lock_sha256") == r1["lock_sha256"],
        "a24_rev1_parent_sums_matches_r1": rev1["lock_fields"].get("parent_SHA256SUMS_sha256") == r1["sha256sums_sha256"],
        "a24_rev2_parent_lock_matches_rev1": rev2["lock_fields"].get("parent_preflight_lock_sha256") == rev1["lock_sha256"],
        "a24_rev2_parent_sums_matches_rev1": rev2["lock_fields"].get("parent_sha256sums_sha256") == rev1["sha256sums_sha256"],
        "a24_rev2_lock_sha256_matches_recorded": rev2["lock_sha256"] == A24_REV2_LOCK_SHA256_RECORDED,
        "a24_rev2_full_safe_disabled_and_a1_not_approved": (
            rev2["lock_fields"].get("full_safe_disabled_in_rev2") is True
            and rev2["lock_fields"].get("a1_approved") is False
            and rev2["lock_fields"].get("official_3_keys_executed") is False
        ),
        "b54_lock_sha256_matches_recorded": b54["lock_sha256"] == B54_LOCK_SHA256_RECORDED,
        "b54_stays_at_b0_and_formal_not_run": (
            b54["lock_fields"].get("b0_status") == "READY_FOR_B1_REVIEW"
            and b54["lock_fields"].get("formal_main_keys_status") == "NOT_RUN"
        ),
        "sha256sums_line_counts": {f["package"]: f["sha256sums_entries"] for f in frozen},
    }
    for k, v in chain_checks.items():
        if k != "sha256sums_line_counts" and not v:
            pool_disc.append(f"sealed lock chain check failed: {k}")

    ext_metrics, ext_info = collect_uligo_and_new_four(survey_v2)
    merged_metrics = {**pool_metrics, **ext_metrics}
    profiles = static_survey_profiles()
    # attach pool file_box/direction where available into profile copies
    for sid, m in pool_metrics.items():
        profiles[sid]["file_box_location_counts"] = m["file_box_location_counts"]
        profiles[sid]["direction_counts"] = m["direction_counts"]
    for sid, m in ext_metrics.items():
        if "file_box_location_counts" in m:
            profiles[sid]["file_box_location_counts"] = m["file_box_location_counts"]
        if "direction_counts" in m:
            profiles[sid]["direction_counts"] = m["direction_counts"]

    rows = build_source_profile_table(merged_metrics, profiles)
    # Keep pool/uligo measured seen/layout metrics also visible per source row in metrics_extra
    for r in rows:
        sid = r["source_id"]
        if sid in per_source:
            r["seen_solver_layout_hits_in_source"] = {
                "problems_count": per_source[sid]["seen_solver_layout_hit_problems_count"],
                "problem_ids": per_source[sid]["seen_solver_layout_hit_problem_ids"],
                "candidates_count": per_source[sid]["seen_solver_layout_hit_candidates"],
            }
            near = per_source[sid]["adjudicated_near_duplicate_exclusion"]
            r["combined_exclusion_hits_in_source"] = {
                "problem_ids": sorted(set(per_source[sid]["seen_solver_layout_hit_problem_ids"] + near["problem_ids"])),
                "candidates_count": per_source[sid]["seen_solver_layout_hit_candidates"] + near["candidates_count"],
            }

    ext_info["discrepancies"] = ext_info.get("discrepancies", [])
    integrity = build_integrity(pkg_hashes, pool_disc, ext_info["discrepancies"], frozen)
    feasibility = build_feasibility(pool_summary, ext_info)
    cond_rows = sum(1 for r in rows if r["eligibility"]["verdicts"]["t04_t05_freeze"] == "CONDITIONAL_ONLY")
    quar_rows = sum(1 for r in rows if r["eligibility"]["verdicts"]["t04_t05_freeze"] == "QUARANTINED")
    summary = {
        "unconditional_freeze_eligible_source_count": sum(1 for r in rows if r["eligibility"]["unconditional_freeze_ready"]),
        "conditional_only_source_rows": cond_rows,
        "quarantined_source_rows": quar_rows,
        "formal_t04_t05_sampling_status": feasibility["formal_t04_t05_sampling_status"],
        "eligibility_row_count": len(rows),
        "exit_code_semantics": "退出 0 仅表示证据完整性与交叉核验通过；题源资格结论见各字段（本报告正式抽样为 BLOCKED）。",
    }
    parent_for_links = audit_v2.resolve().parent
    link_dirs = sorted([
        d for d in parent_for_links.iterdir()
        if d.is_dir() and (d.name.startswith("a23-") or d.name.startswith("a-b5") or d.name.startswith("b3-p2") or d.name.startswith("b3-permission"))
    ], key=lambda p: p.name)
    links = scan_local_file_links(link_dirs, max_depth=3)

    report = {
        "schema_version": "t8.2-source-eligibility-survey-v2",
        "baseline_commit": "0a5f429c02250a995464b6e85275e49b2195602c",
        "implementation_revision": "T8.2-R2",
        "role": "B",
        "scope_and_non_filtering": {
            "target_ruleset": TARGET_RULESET,
            "executed_package_scripts": False,
            "wrote_into_evidence_packages": False,
            "read_candidate_expected_or_purpose_for_selection": False,
            "ran_solver_or_framer_on_real_problems": False,
            "restricted_sgf_coordinates_or_answers_serialized": False,
            "superko_position_replay_note": "源级 layout_key/isomorphism_key 按项目定义含 D4+换色（layout_key 不含目标与历史），已见硬排除按 SEEN.md 用 layout_key；候选级 isomorphism_key 用 problem_keys 绑定整串目标链 target_chain_points。",
        },
        "summary": summary,
        "integrity": integrity,
        "pool": pool_summary,
        "extended_survey": ext_info,
        "eligibility_rows": rows,
        "feasibility": feasibility,
        "sealed_packages": frozen,
        "sealed_parent_chain": chain_checks,
        "local_file_links": links,
        "source_precedence": [
            f"GoGameGuru 提交号：`b3-r1-source-audit-v2-erratum-3` 更正 {GGG_COMMIT_TYPO} -> {GGG_COMMIT_CORRECT}（仅第 39 位）。",
            "tasuki 新四套题名、142+3 与 OGS 47 来源：`b3-2-source-survey-v2-erratum-1`（棋经精妙、死活妙机题名更正；棋经精妙 146 条目/145 图/142 题+3 参考图；死活妙机 1910 初版非简单公有领域；忘忧清乐集来自 OGS 用户 xhu98 第 47 题集）。",
            "条目数 vs 题数：`b3-2-source-survey-v2-erratum-1-addendum-1`（1,409 条目含 3 参考图，原统计口径 1,405 不同棋面；死活妙机四节杀48/活30/劫32/对杀10）。",
            "许可与三源裁定：`b3-p2-licence-evidence-v2` README §2（SL 为 Open Content License 1.0 1998-07-14，非 OPL 1999；棋经精妙条件候选、死活妙机条件候选版本风险高、忘忧清乐集继续受限；不批准公开入库或再分发）。",
            "位置口径：`b3-2-source-survey-v2` CHANGES-v2 第 5、6、9 条与 `b3-r1-source-audit-v2` SOURCES.md 行 26（撤回‘UliGo 保留原位’与 v1 平移影响结论；仅 GGG 确认作者原位；官子谱 1,106 vs 1,086 归属口径区分）。",
            "已见隔离：`b3-r1-source-audit-v2` SEEN.md §3–4 与 `results/seen_aliases.json`（layout_key 而非含目标 isomorphism_key 排除）；总控 T8.1/T8.2/T8.3 联合复核裁定 L0250 近重复类一并排除。",
        ],
    }

    md_text = render_md(report)
    csv_text = render_csv(rows)
    forbidden = find_forbidden_serialization(report)
    if forbidden:
        raise bc.DataError(f"forbidden serialization detected: {forbidden[:5]}")
    for label, txt in (("markdown", md_text), ("csv", csv_text)):
        bad = find_forbidden_text(txt)
        if bad:
            raise bc.DataError(f"forbidden pattern in {label}: {bad}")

    if args.out_json:
        p = pathlib.Path(args.out_json)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes((json.dumps(report, ensure_ascii=False, indent=2, sort_keys=False) + "\n").encode("utf-8"))
    if args.out_csv:
        p = pathlib.Path(args.out_csv)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(csv_text.encode("utf-8"))
    if args.out_md:
        p = pathlib.Path(args.out_md)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(md_text.encode("utf-8"))

    return (0 if integrity["all_integrity_checks_passed"] else 1), report, None


def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(description="Read-only T8.2 source eligibility survey (no sampling, no solver runs).")
    ap.add_argument("--audit-v2", help="b3-r1-source-audit-v2 package directory (read-only)")
    ap.add_argument("--tasuki-sgf-dir", help="verified tasuki2sgf b5e717e generated/ directory")
    ap.add_argument("--cho-json-dir", help="local study-LD-RZ-main/tsumego JSON directory (read-only)")
    ap.add_argument("--survey-v2", help="b3-2-source-survey-v2 package directory (read-only)")
    ap.add_argument("--licence-v2", help="b3-p2-licence-evidence-v2 package directory (read-only)")
    ap.add_argument("--evidence-parent", help="parent directory containing audit/sealed evidence packages")
    ap.add_argument("--out-json", help="output JSON path (must not be inside any evidence package)")
    ap.add_argument("--out-csv", help="output CSV path")
    ap.add_argument("--out-md", help="output Markdown report path")
    return ap


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    required = ("audit_v2", "tasuki_sgf_dir", "cho_json_dir", "survey_v2", "licence_v2", "out_json")
    missing = [name for name in required if not getattr(args, name)]
    if missing:
        sys.stderr.write(f"usage error: missing required arguments: {', '.join('--' + m.replace('_', '-') for m in missing)}\n")
        return 2
    try:
        code, report, err = run_survey(args)
        if err is not None and code == 2:
            return 2
        assert report is not None
        sys.stdout.write(json.dumps({
            "integrity_passed": report["integrity"]["all_integrity_checks_passed"],
            "unconditional_freeze_eligible_sources": report["summary"]["unconditional_freeze_eligible_source_count"],
            "formal_t04_t05_sampling_status": report["summary"]["formal_t04_t05_sampling_status"],
            "out_json": args.out_json,
        }, ensure_ascii=False) + "\n")
        return code
    except bc.DataError as exc:
        sys.stderr.write(f"input/output error: {exc}\n")
        return 2
    except OSError as exc:
        sys.stderr.write(f"I/O error: {exc}\n")
        return 2
    except Exception as exc:
        sys.stderr.write(f"survey error ({type(exc).__name__}): {exc}\n")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
