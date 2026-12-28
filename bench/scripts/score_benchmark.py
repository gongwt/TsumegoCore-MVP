#!/usr/bin/env python3
"""L2 + L3 dual-gate scorer for TsumegoCore benchmark runs.

Consumes the artifacts of run_eval_batch.py (summary.jsonl, traces.jsonl, run metrics) plus the
scoring catalog and the frozen manifest, validates them against the exchange schemas, judges every
problem against the gold labels and reports:

  L2  full pass rate, precision on the defined subset, unresolved rate, single-candidate and root
      evidence distributions, all_candidates_evaluated ratio, root_optimality_confirmed ratio,
      root-terminal count, proven-theoretical-top count, per-group and per-rank breakdown,
      erroneous kRuleProven defects
  L3  regular-problem wall time P50/P95 (denominator: all core problems incl. root-terminal,
      unresolved and timeouts; a missing sample fails the gate), extended-group latency separately,
      cancel dispatch and stop-confirm latency over cancelled queries (fault restarts excluded)

Gates (design doc 5.3): basic >= 196/200, ko_seki >= 93/100, sente_score >= 76/80, core >= 365/380,
advanced >= 108/120, total >= 475/500, zero kRuleProven defects; regular P50 < 0.6 s, P95 < 2.2 s,
cancel dispatch < 5 ms, stop confirm P95 < 50 ms. Percentiles use the nearest-rank definition.

Exit codes: 0 all enforced gates pass (or none enforced), 1 an enforced gate failed, 2 input error.
``--selftest-gates`` proves that L2-passing-but-L3-violating input returns non-zero.
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import math
import re
import sys
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_eval_batch import check_budget_tiers, verify_sha256sums
from verify_eval_output import MIRRORED
import bench_common as bc  # noqa: E402
import jsonschema_lite as jl  # noqa: E402

CORE_GROUPS = ("basic_life_kill", "ko_seki", "sente_score")
L2_GATES = {
    "basic_life_kill": {"min_pass": 196, "count": 200},
    "ko_seki": {"min_pass": 93, "count": 100},
    "sente_score": {"min_pass": 76, "count": 80},
    "core_total": {"min_pass": 365, "count": 380},
    "advanced": {"min_pass": 108, "count": 120},
    "total": {"min_pass": 475, "count": 500},
}
L3_LIMITS = {"regular_p50_ms": 600.0, "regular_p95_ms": 2200.0, "cancel_dispatch_ms": 5.0, "stop_confirm_p95_ms": 50.0}
TOP_STATUS = {"kLive": "kUnconditionalAlive", "kKill": "kDead"}


class InputError(Exception):
    pass


def nearest_rank(values: list[float], percentile: float) -> float | None:
    """Nearest-rank percentile: smallest value such that at least ``percentile`` % of samples are <= it."""
    if not values:
        return None
    ordered = sorted(values)
    rank = max(1, math.ceil(percentile / 100.0 * len(ordered)))
    return ordered[rank - 1]


def load_jsonl(path: Path, schema_file: str, label: str, data: bytes | None = None) -> list[dict[str, Any]]:
    try:
        records = [obj for _n, _raw, obj in bc.parse_jsonl_bytes(
            path.read_bytes() if data is None else data, str(path))]
    except bc.DataError as exc:
        raise InputError(str(exc)) from exc
    validator = jl.Validator.from_file(bc.SCHEMA_DIR / schema_file)
    for index, obj in enumerate(records, 1):
        errors = validator.validate(obj)
        if errors:
            raise InputError(f"{label}:{index}: {errors[0]}")
    return records


def _parse_utc(text: str) -> dt.datetime:
    if not isinstance(text, str) or re.fullmatch(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z", text) is None:
        raise InputError(f"invalid UTC timestamp {text!r}")
    try:
        return dt.datetime.fromisoformat(text[:-1] + "+00:00")
    except ValueError as exc:
        raise InputError(f"invalid UTC timestamp {text!r}") from exc


def _fmt_utc(value: dt.datetime) -> str:
    return value.strftime("%Y-%m-%dT%H:%M:%S.") + f"{value.microsecond // 1000:03d}Z"


def load_json(path: Path, schema_file: str | None, label: str, data: bytes | None = None) -> dict[str, Any]:
    try:
        obj = json.loads((path.read_bytes() if data is None else data).decode("utf-8"),
                         parse_constant=bc._reject_constant, parse_float=bc._finite_float)
    except (OSError, ValueError, bc.DataError) as exc:
        raise InputError(f"{label}: {exc}") from exc
    if schema_file:
        errors = jl.Validator.from_file(bc.SCHEMA_DIR / schema_file).validate(obj)
        if errors:
            raise InputError(f"{label}: {errors[0]}")
    return obj


def judge(summary: dict[str, Any], entry: dict[str, Any], trace: dict[str, Any]) -> dict[str, Any]:
    accepted = {m["move"]: m["defender_status"] for m in entry["accepted_first_moves"]}
    polarity = trace.get("resolved_polarity")
    preference = trace.get("preference_order", "kFavorableKoOverSeki")
    first = summary["best_moves"][0] if summary["best_moves"] else None
    unresolved = summary["evidence_level"] == "kUnresolved" or summary["best_status"] == "kUnknown"
    if unresolved:
        outcome = "unresolved"
    elif "root_status" in entry:
        outcome = "pass" if (first is None and summary["stop_reason"] == "kRuleTerminated"
                             and summary["evidence_level"] == "kRuleProven"
                             and summary["best_status"] == entry["root_status"]) else "wrong_status"
    elif first in accepted and summary["best_status"] == accepted[first]:
        outcome = "pass"
    elif first in accepted:
        outcome = "wrong_status"
    else:
        outcome = "wrong_move"
    passed = outcome == "pass"

    defects: list[str] = []
    suspects: list[str] = []
    for cand in trace.get("best_moves", []):
        if cand["evidence_level"] != "kRuleProven":
            continue
        if cand["move"] in accepted:
            if cand["status"] != accepted[cand["move"]]:
                defects.append(f"{cand['move']}: kRuleProven {cand['status']} contradicts gold {accepted[cand['move']]}")
        elif not accepted:
            defects.append("non-terminal recommendation on a terminal root")
        elif polarity is not None:
            claimed = bc.status_rank(cand["status"], polarity, preference)
            best_gold = max(bc.status_rank(status, polarity, preference) for status in accepted.values())
            if claimed > best_gold:
                defects.append(f"{cand['move']}: kRuleProven {cand['status']} on a non-accepted move outranks every accepted move")
            else:
                suspects.append(f"{cand['move']}: kRuleProven {cand['status']} on a non-accepted move (catalog may miss an alternative)")
        else:
            suspects.append(f"{cand['move']}: kRuleProven {cand['status']} on a non-accepted move (polarity unresolved)")
    if not summary["best_moves"] and summary["evidence_level"] == "kRuleProven" \
            and summary["best_status"] != entry.get("root_status"):
        # Root board terminated without a move: the proven root status must be one of the gold statuses.
        defects.append(f"root-terminal kRuleProven {summary['best_status']} is not among the gold statuses")
    return {
        "outcome": outcome,
        "passed": passed,
        "first_move": first,
        "best_status": summary["best_status"],
        "evidence_level": summary["evidence_level"],
        "stop_reason": summary["stop_reason"],
        "rule_proven_defects": defects,
        "rule_proven_suspects": suspects,
    }


def score(
    summaries: list[dict[str, Any]],
    traces: list[dict[str, Any]],
    metrics: dict[str, Any] | None,
    catalog: dict[str, Any],
    manifest: dict[str, Any],
    os_name: str,
    problems: dict[str, dict[str, Any]] | None = None,
    *,
    allow_synthetic_rule_proof: bool = False,
) -> dict[str, Any]:
    summary_validator = jl.Validator.from_file(bc.SCHEMA_DIR / "eval_summary.schema.json")
    for index, s in enumerate(summaries, 1):
        s_errors = summary_validator.validate(s)
        if s_errors:
            raise InputError(f"summary.jsonl:{index}: {s_errors[0]}")
    entries = {e["problem_id"]: e for e in catalog["problems"]}
    traces_by_id = {t["problem_id"]: t for t in traces}
    trace_validator = jl.Validator.from_file(bc.SCHEMA_DIR / "trajectory_record.schema.json")
    if len(entries) != len(catalog["problems"]) or set(traces_by_id) != set(entries):
        raise InputError("catalog ids must be unique and match traces exactly")
    if metrics is not None:
        ids = [m["problem_id"] for m in metrics["problems"]]
        if len(ids) != len(set(ids)) or set(ids) != set(entries):
            raise InputError("metrics must contain exactly one sample per catalog problem")
        if any(type(m["wall_ms"]) is not int or m["wall_ms"] < 0 for m in metrics["problems"]):
            raise InputError("metrics wall_ms samples must be non-negative integer literals")
    if len(traces_by_id) != len(traces):
        raise InputError("traces.jsonl contains duplicate problem_id")
    views: dict[str, bc.ProblemView] = {}
    if problems is not None:
        if set(problems) != set(entries):
            raise InputError("input problems and catalog entries must have the same problem_id set")
        try:
            views = {pid: bc.problem_view(p) for pid, p in problems.items()}
            bc.check_catalog_labels(catalog, views)
        except bc.DataError as exc:
            raise InputError(f"input problem or catalog label semantics invalid: {exc}") from exc
    for pid, entry in entries.items():
        if entry["group"] not in L2_GATES:
            raise InputError(f"{pid}: catalog group {entry['group']!r} is not a benchmark group")
    manifest_sha = manifest["manifest_sha256"]
    missing_responses = set()
    for t in traces:
        errors = trace_validator.validate(t)
        if errors:
            raise InputError(f"traces.jsonl ({t.get('problem_id')}): {errors[0]}")
        pid = t["problem_id"]
        problem = problems[pid] if problems is not None else None
        defaults = (manifest.get("solver_config") or {}).get("default_budget")
        try:
            errors = bc.verify_trajectory_record(
                t, problem, defaults, manifest,
                require_complete_root_u=problem is not None,
                check_solution_sgf=problem is not None,
                allow_synthetic_rule_proof=allow_synthetic_rule_proof)
        except bc.DataError as exc:
            raise InputError(f"traces.jsonl ({pid}): input/history read failed: {exc}") from exc
        if problem is not None and t["best_moves"]:
            top = t["best_moves"][0]["move"]
            gold = next((m for m in entries[pid]["accepted_first_moves"] if m["move"] == top), None)
            if gold and gold.get("key_responses"):
                try:
                    lines = bc.solution_lines(views[pid], t["solution_sgf"])
                except (bc.DataError, RecursionError) as exc:
                    raise InputError(f"{pid}: invalid solution SGF: {exc}") from exc
                replies = gold["key_responses"]
                if not any(line[0][1] == top and line[1:1+len(replies)] == replies for line in lines):
                    missing_responses.add(pid)
        if errors:
            raise InputError(f"traces.jsonl ({t.get('problem_id')}): semantic violation: {errors[0]}")

    results: dict[str, dict[str, Any]] = {}
    for summary in summaries:
        pid = summary["problem_id"]
        if pid in results:
            raise InputError(f"summary.jsonl contains duplicate problem_id {pid!r}")
        entry = entries.get(pid)
        if entry is None:
            raise InputError(f"summary problem {pid!r} has no catalog entry")
        trace = traces_by_id.get(pid)
        if trace is None:
            raise InputError(f"no trajectory record for problem {pid!r}")
        if ([c["move"] for c in trace["best_moves"]] != summary["best_moves"]
                or any(trace[k] != summary[k] for k in MIRRORED)):
            raise InputError(f"{pid}: summary and trajectory disagree on best_moves / best_status / evidence_level")
        results[pid] = judge(summary, entry, trace)
        if pid in missing_responses and results[pid]["passed"]:
            results[pid].update(passed=False, outcome="missing_key_response")
        if problems is not None and results[pid]["passed"] and summary["best_moves"]:
            gold = entry["accepted_first_moves"]
            chosen = next(m for m in gold if m["move"] == summary["best_moves"][0])
            same = [m for m in gold if m["defender_status"] == chosen["defender_status"]]
            if entry["group"] == "sente_score" and any(
                    m.get("sente") is None or m.get("score_order") is None for m in same):
                raise InputError(f"{pid}: missing sente/score order labels")
            if chosen.get("sente") is not None and (chosen["sente"] != trace["is_sente_solver"] or
                    any(m.get("sente") and not chosen["sente"] for m in same)):
                results[pid].update(passed=False, outcome="wrong_sente")
            elif chosen.get("score_order") is not None and any(
                    m.get("sente") == chosen.get("sente") and m.get("score_order") is not None
                    and m["score_order"] > chosen["score_order"] for m in same):
                results[pid].update(passed=False, outcome="wrong_score_order")
    missing = sorted(set(entries) - set(results))
    if missing:
        raise InputError(f"{len(missing)} catalog problems have no summary line, e.g. {missing[:3]}")

    # ---- aggregates -------------------------------------------------------------------------
    def subset(pids: list[str]) -> dict[str, Any]:
        judged = [results[p] for p in pids]
        passed = sum(1 for r in judged if r["passed"])
        unresolved = sum(1 for r in judged if r["outcome"] == "unresolved")
        defined = len(judged) - unresolved
        defined_correct = passed
        return {
            "count": len(judged), "passed": passed, "pass_rate": (passed / len(judged)) if judged else 0.0,
            "defined": defined, "defined_precision": (defined_correct / defined) if defined else None,
            "unresolved": unresolved, "unresolved_rate": (unresolved / len(judged)) if judged else 0.0,
            "wrong_move": sum(1 for r in judged if r["outcome"] == "wrong_move"),
            "wrong_status": sum(1 for r in judged if r["outcome"] == "wrong_status"),
            "wrong_sente": sum(1 for r in judged if r["outcome"] == "wrong_sente"),
            "wrong_score_order": sum(1 for r in judged if r["outcome"] == "wrong_score_order"),
            "missing_key_response": sum(1 for r in judged if r["outcome"] == "missing_key_response"),
        }

    by_group = {g: [p for p, e in entries.items() if e["group"] == g] for g in (*CORE_GROUPS, "advanced")}
    ranks: dict[str, list[str]] = {}
    polarities: dict[str, list[str]] = {}
    for pid, entry in entries.items():
        ranks.setdefault(entry["rank"], []).append(pid)
        polarities.setdefault(str(traces_by_id[pid]["resolved_polarity"]), []).append(pid)
    all_ids = list(entries)
    evidence_root: dict[str, int] = {}
    evidence_single: dict[str, int] = {}
    single_candidate = 0
    root_terminal = 0
    for pid in all_ids:
        trace = traces_by_id[pid]
        evidence_root[trace["evidence_level"]] = evidence_root.get(trace["evidence_level"], 0) + 1
        if len(trace["best_moves"]) == 1:
            single_candidate += 1
            level = trace["best_moves"][0]["evidence_level"]
            evidence_single[level] = evidence_single.get(level, 0) + 1
        if trace["stop_reason"] == "kRuleTerminated" and not trace["best_moves"]:
            root_terminal += 1
    entered = [p for p in all_ids if traces_by_id[p]["entered_move_selection"]]
    proven_top = 0
    for pid in entered:
        trace = traces_by_id[pid]
        polarity = trace["resolved_polarity"]
        if polarity is None:
            continue
        top = TOP_STATUS[polarity]
        if any(c["evidence_level"] == "kRuleProven" and c["status"] == top for c in trace["best_moves"]):
            proven_top += 1
    defects = {pid: results[pid]["rule_proven_defects"] for pid in all_ids if results[pid]["rule_proven_defects"]}
    suspects = {pid: results[pid]["rule_proven_suspects"] for pid in all_ids if results[pid]["rule_proven_suspects"]}
    failures = {
        pid: {"outcome": results[pid]["outcome"], "first_move": results[pid]["first_move"],
              "best_status": results[pid]["best_status"], "evidence_level": results[pid]["evidence_level"],
              "stop_reason": results[pid]["stop_reason"], "accepted": (None if "root_status" in entries[pid] else entries[pid]["accepted_first_moves"][0]["move"]),
              "root_status": entries[pid].get("root_status")}
        for pid in all_ids if not results[pid]["passed"]
    }

    # ---- L2 gates -----------------------------------------------------------------------------
    overall = subset(all_ids)
    core_ids = [p for g in CORE_GROUPS for p in by_group[g]]
    core = subset(core_ids)
    observed = {
        "basic_life_kill": (len(by_group["basic_life_kill"]), subset(by_group["basic_life_kill"])["passed"]),
        "ko_seki": (len(by_group["ko_seki"]), subset(by_group["ko_seki"])["passed"]),
        "sente_score": (len(by_group["sente_score"]), subset(by_group["sente_score"])["passed"]),
        "core_total": (core["count"], core["passed"]),
        "advanced": (len(by_group["advanced"]), subset(by_group["advanced"])["passed"]),
        "total": (overall["count"], overall["passed"]),
    }
    l2: dict[str, Any] = {}
    for gate, rule in L2_GATES.items():
        count, passed = observed[gate]
        l2[gate] = {"count": count, "expected_count": rule["count"], "passed": passed, "min_pass": rule["min_pass"],
                    "ok": count == rule["count"] and passed >= rule["min_pass"]}
    l2["zero_rule_proven_defects"] = {"defects": len(defects), "ok": not defects}

    # ---- L3 gates -----------------------------------------------------------------------------
    wall_by_id = {m["problem_id"]: m["wall_ms"] for m in (metrics or {}).get("problems", [])}
    core_walls = [wall_by_id[p] for p in core_ids if p in wall_by_id]
    adv_walls = [wall_by_id[p] for p in by_group["advanced"] if p in wall_by_id]
    dispatch: list[float] = []
    confirm: list[float] = []
    for trace in traces:
        for q in trace["query_diagnostics"]:
            if q["completion_reason"] == "cancelled":
                if q["cancel_dispatch_ms"] is not None:
                    dispatch.append(float(q["cancel_dispatch_ms"]))
                if q["stop_confirm_ms"] is not None:
                    confirm.append(float(q["stop_confirm_ms"]))
    metrics_ok = bool(metrics) and metrics.get("exit_code") == 0
    l3 = {
        "metrics_present": bool(metrics),
        "metrics_exit_code": (metrics or {}).get("exit_code"),
        "regular_samples": len(core_walls), "regular_expected": len(core_ids),
        "regular_missing": len(core_ids) - len(core_walls),
        "regular_p50_ms": nearest_rank(core_walls, 50), "regular_p95_ms": nearest_rank(core_walls, 95),
        "extended_samples": len(adv_walls),
        "extended_p50_ms": nearest_rank(adv_walls, 50), "extended_p95_ms": nearest_rank(adv_walls, 95),
        "cancel_dispatch_samples": len(dispatch), "cancel_dispatch_max_ms": max(dispatch) if dispatch else None,
        "stop_confirm_samples": len(confirm), "stop_confirm_p95_ms": nearest_rank(confirm, 95),
    }
    l3["regular_p50_ms_ok"] = metrics_ok and l3["regular_p50_ms"] is not None and l3["regular_p50_ms"] < L3_LIMITS["regular_p50_ms"]
    l3["regular_p95_ms_ok"] = metrics_ok and l3["regular_p95_ms"] is not None and l3["regular_p95_ms"] < L3_LIMITS["regular_p95_ms"]
    l3["regular_samples_complete"] = metrics_ok and l3["regular_missing"] == 0 and len(core_ids) > 0
    l3["cancel_dispatch_ms_ok"] = bool(dispatch) and l3["cancel_dispatch_max_ms"] < L3_LIMITS["cancel_dispatch_ms"]
    l3["stop_confirm_p95_ms_ok"] = l3["stop_confirm_p95_ms"] is not None and l3["stop_confirm_p95_ms"] < L3_LIMITS["stop_confirm_p95_ms"]
    # K15: trace cancelled-query latencies are observed/natural cancels, not the controlled in-flight sample.
    l3["cancel_latency_basis"] = "trace_observed_cancelled_queries_not_controlled_sla_evidence"
    l3["natural_cancel"] = {
        "dispatch_samples": len(dispatch), "dispatch_max_ms": max(dispatch) if dispatch else None,
        "confirm_samples": len(confirm), "stop_confirm_p95_ms": nearest_rank(confirm, 95),
    }
    controlled = (metrics or {}).get("controlled_cancel")
    controlled_block: dict[str, Any] = {
        "provided": controlled is not None, "source": None, "samples": 0,
        "dispatch_max_ms": None, "stop_confirm_p95_ms": None,
        "dispatch_under_5ms": None, "confirm_p95_under_50ms": None,
        "sample_count_sufficient": None, "ok": None, "failures": [],
    }
    if controlled is not None:
        c_samples = controlled.get("samples", [])
        c_dispatch = [s["cancel_dispatch_ms"] for s in c_samples]
        c_confirm = [s["stop_confirm_ms"] for s in c_samples]
        if not all(bc._finite_number(v) for v in c_dispatch + c_confirm):
            raise InputError("controlled_cancel samples must be finite numbers")
        c_p95 = nearest_rank(c_confirm, 95)
        controlled_block.update({
            "source": controlled.get("source"),
            "samples": len(c_samples),
            "dispatch_max_ms": max(c_dispatch) if c_dispatch else None,
            "stop_confirm_p95_ms": c_p95,
            "dispatch_under_5ms": bool(c_dispatch) and max(c_dispatch) < L3_LIMITS["cancel_dispatch_ms"],
            "confirm_p95_under_50ms": c_p95 is not None and c_p95 < L3_LIMITS["stop_confirm_p95_ms"],
            "sample_count_sufficient": len(c_samples) >= 100,
        })
        independent_failures = []
        if not controlled_block["sample_count_sufficient"]:
            independent_failures.append(f"controlled cancel requires >=100 samples, got {len(c_samples)}")
        if not controlled_block["dispatch_under_5ms"]:
            independent_failures.append("controlled cancel dispatch is not < 5 ms")
        if not controlled_block["confirm_p95_under_50ms"]:
            independent_failures.append("controlled cancel stop-confirm P95 is not < 50 ms")
        controlled_block["ok"] = not independent_failures
        controlled_block["failures"] = independent_failures
    l3["controlled_cancel"] = controlled_block

    def coverage_of(pids: list[str]) -> dict[str, int]:
        tr = [traces_by_id[p] for p in pids]
        entered_n = sum(1 for t in tr if t["entered_move_selection"])
        f_rej = sum(1 for t in tr if t["framing_error"] is not None)
        defined_out = sum(
            t["best_status"] != "kUnknown" and t["evidence_level"] != "kUnresolved"
            and (bool(t["best_moves"]) or (t["stop_reason"] == "kRuleTerminated" and t["evidence_level"] == "kRuleProven"))
            for t in tr)
        return {
            "total": len(tr), "root_terminal": sum(1 for t in tr if t["stop_reason"] == "kRuleTerminated" and not t["best_moves"]),
            "framing_rejected": f_rej, "framing_attempted": entered_n + f_rej, "framing_succeeded": entered_n,
            "entered_move_selection": entered_n, "recommended": sum(1 for t in tr if t["best_moves"]),
            "defined_outputs": defined_out, "passed": sum(1 for p in pids if results[p]["passed"]),
        }

    dataset_meta = (metrics or {}).get("dataset") or {}
    return {
        "dataset": catalog["dataset"], "dataset_version": catalog.get("dataset_version"),
        "os": os_name, "backend": manifest["engine"]["backend"], "engine_version": manifest["engine"]["version"],
        "model_sha256": manifest["model"]["sha256"], "manifest_sha256": manifest_sha,
        "input_sha256": dataset_meta.get("input_sha256"), "catalog_sha256": dataset_meta.get("catalog_sha256"),
        "eval_bin_sha256": ((metrics or {}).get("eval_bin") or {}).get("sha256"),
        "coverage": coverage_of(all_ids),
        "coverage_by_group": {**{g: coverage_of(p) for g, p in by_group.items()}, "core_total": coverage_of(core_ids)},
        "overall": overall, "core": core, "by_group": {g: subset(p) for g, p in by_group.items()},
        "by_rank": {r: subset(p) for r, p in sorted(ranks.items())},
        "by_polarity": {p: subset(ids) for p, ids in sorted(polarities.items())},
        "evidence_root": evidence_root, "evidence_single_candidate": evidence_single,
        "single_candidate_count": single_candidate,
        "all_candidates_evaluated": sum(1 for p in all_ids if traces_by_id[p]["all_candidates_evaluated"]),
        "all_candidates_evaluated_ratio": sum(1 for p in all_ids if traces_by_id[p]["all_candidates_evaluated"]) / len(all_ids) if all_ids else 0.0,
        "root_optimality_confirmed": sum(1 for p in all_ids if traces_by_id[p]["root_optimality_confirmed"]),
        "root_optimality_confirmed_ratio": sum(1 for p in all_ids if traces_by_id[p]["root_optimality_confirmed"]) / len(all_ids) if all_ids else 0.0,
        "root_optimality_confirmed_all_denominator_ratio": (sum(1 for p in all_ids if traces_by_id[p]["root_optimality_confirmed"]) / len(all_ids)) if all_ids else 0.0,
        "root_terminal_count": root_terminal,
        "entered_move_selection_count": len(entered), "proven_theoretical_top_count": proven_top,
        "rule_proven_defects": defects, "rule_proven_suspects": suspects,
        "failures": failures, "l2": l2, "l3": l3, "l3_limits": L3_LIMITS,
    }


def evaluate_gates(report: dict[str, Any], enforce_l2: bool, enforce_l3: bool) -> tuple[bool, list[str]]:
    failures: list[str] = []
    if enforce_l2:
        for gate, result in report["l2"].items():
            if not result["ok"]:
                if "passed" in result:
                    failures.append(f"L2 {gate}: {result['passed']}/{result['count']} (need >= {result['min_pass']}/{result['expected_count']})")
                else:
                    failures.append(f"L2 {gate}: {result['defects']} erroneous kRuleProven")
    if enforce_l3:
        l3 = report["l3"]
        labels = {
            "regular_samples_complete": f"L3 regular-problem latency samples incomplete ({l3['regular_missing']} missing of {l3['regular_expected']})",
            "regular_p50_ms_ok": f"L3 regular P50 {l3['regular_p50_ms']} ms is not < {L3_LIMITS['regular_p50_ms']} ms",
            "regular_p95_ms_ok": f"L3 regular P95 {l3['regular_p95_ms']} ms is not < {L3_LIMITS['regular_p95_ms']} ms",
            "cancel_dispatch_ms_ok": f"L3 cancel dispatch max {l3['cancel_dispatch_max_ms']} ms is not < {L3_LIMITS['cancel_dispatch_ms']} ms (samples: {l3['cancel_dispatch_samples']})",
            "stop_confirm_p95_ms_ok": f"L3 stop confirm P95 {l3['stop_confirm_p95_ms']} ms is not < {L3_LIMITS['stop_confirm_p95_ms']} ms (samples: {l3['stop_confirm_samples']})",
        }
        if l3["metrics_exit_code"] not in (None, 0):
            failures.append(f"L3 run metrics report exit_code {l3['metrics_exit_code']}")
        for key, text in labels.items():
            if not l3[key]:
                failures.append(text)
    return (not failures), failures


def to_markdown(report: dict[str, Any], failures: list[str], enforce_l2: bool, enforce_l3: bool) -> str:
    lines = [
        f"# {report['dataset']} 盲测报告 — {report['os']} / {report['backend']}",
        "",
        f"- 题集: `{report['dataset']}` `{report['dataset_version']}`",
        f"- Manifest: `{report['manifest_sha256']}`（引擎 v{report['engine_version']}，权重 `{report['model_sha256'][:12]}…`）",
        f"- 输入/金标哈希: input `{report.get('input_sha256')}` / catalog `{report.get('catalog_sha256')}`",
        f"- 自动检查{('通过' if not failures else '未通过') if enforce_l2 or enforce_l3 else '未启用门禁'}（L2 门禁{'启用' if enforce_l2 else '未启用'}，L3 门禁{'启用' if enforce_l3 else '未启用'}）",
        "",
        "自动检查不包含硬件身份、预热、独立受控取消和金标棋理复核。生产签收须另附这些证据。"
        "L3 取消延迟数值取自轨迹中的自然/观测取消回包，不能替代每生产组合 ≥100 次的受控在途取消验收。",
        "",
        "| 分组 | 通过/题数 | 通过率 | 已定性精确率 | 未决率 | 门禁 |",
        "| --- | --- | --- | --- | --- | --- |",
    ]
    for group, stats in report["by_group"].items():
        gate = report["l2"].get(group, {})
        lines.append(f"| {group} | {stats['passed']}/{stats['count']} | {stats['pass_rate']:.2%} | "
                     f"{('%.2f%%' % (100 * stats['defined_precision'])) if stats['defined_precision'] is not None else '-'} | "
                     f"{stats['unresolved_rate']:.2%} | {'通过' if gate.get('ok') else '未通过'} |")
    core, overall = report["core"], report["overall"]
    lines += [
        f"| **核心集 380** | {core['passed']}/{core['count']} | {core['pass_rate']:.2%} | - | {core['unresolved_rate']:.2%} | "
        f"{'通过' if report['l2']['core_total']['ok'] else '未通过'} |",
        f"| **全量 500** | {overall['passed']}/{overall['count']} | {overall['pass_rate']:.2%} | - | {overall['unresolved_rate']:.2%} | "
        f"{'通过' if report['l2']['total']['ok'] else '未通过'} |",
        "",
        "## 证据与覆盖",
        "",
        f"- 根证据级分布: {json.dumps(report['evidence_root'], ensure_ascii=False)}",
        f"- 单候选题 {report['single_candidate_count']} 道，证据级分布: {json.dumps(report['evidence_single_candidate'], ensure_ascii=False)}",
        f"- all_candidates_evaluated: {report['all_candidates_evaluated']} ({report['all_candidates_evaluated_ratio']:.1%})",
        f"- root_optimality_confirmed: {report['root_optimality_confirmed']} ({report['root_optimality_confirmed_ratio']:.1%}，分母为全部题目)",
        f"- 根盘直接终局: {report['root_terminal_count']}；进入选着: {report['entered_move_selection_count']}；"
        f"已证理论最高档: {report['proven_theoretical_top_count']}（分母为进入选着的题数）",
        f"- 错误 kRuleProven 缺陷: {len(report['rule_proven_defects'])}",
        "",
        "## 分段位",
        "",
        "| 段位 | 通过/题数 | 通过率 | 未决率 |",
        "| --- | --- | --- | --- |",
    ]
    for rank, stats in report["by_rank"].items():
        lines.append(f"| {rank} | {stats['passed']}/{stats['count']} | {stats['pass_rate']:.2%} | {stats['unresolved_rate']:.2%} |")
    l3 = report["l3"]
    lines += [
        "",
        "## L3 延迟",
        "",
        f"- 常规题（核心 380，分母含根终局/未决/超时）: 样本 {l3['regular_samples']}/{l3['regular_expected']}，"
        f"P50 {l3['regular_p50_ms']} ms，P95 {l3['regular_p95_ms']} ms（门禁 < {L3_LIMITS['regular_p50_ms']:.0f} / < {L3_LIMITS['regular_p95_ms']:.0f}）",
        f"- 高段扩展 120: 样本 {l3['extended_samples']}，P50 {l3['extended_p50_ms']} ms，P95 {l3['extended_p95_ms']} ms（另报，不设门禁）",
        f"- 取消派发: 样本 {l3['cancel_dispatch_samples']}，最大 {l3['cancel_dispatch_max_ms']} ms（门禁 < {L3_LIMITS['cancel_dispatch_ms']:.0f}）",
        f"- 停止确认: 样本 {l3['stop_confirm_samples']}，P95 {l3['stop_confirm_p95_ms']} ms（门禁 < {L3_LIMITS['stop_confirm_p95_ms']:.0f}）",
        f"- 受控在途取消证据（独立附加项）: {'已提供' if l3['controlled_cancel']['provided'] else '未提供'}，"
        f"样本 {l3['controlled_cancel']['samples']}（T5.4 生产签收须 ≥100 次且单独复核，不由本页数值签 SLA）",
        f"- 独立受控取消 SLA 裁决: {'NOT RUN' if not l3['controlled_cancel']['provided'] else ('PASS' if l3['controlled_cancel']['ok'] else 'FAIL')}；"
        "该结论独立展示，不得用评分器总退出码代替。",
    ]
    for text in l3["controlled_cancel"]["failures"]:
        lines.append(f"  - 受控取消失败: {text}")
    if failures:
        lines += ["", "## 未通过项", ""] + [f"- {text}" for text in failures]
    return "\n".join(lines) + "\n"


def run(args: argparse.Namespace, *, allow_synthetic_rule_proof: bool = False) -> tuple[int, dict[str, Any] | None]:
    input_names = ("catalog", "manifest", "summary", "traces", "metrics", "input", "sha256sums")
    snapshots = {name: Path(getattr(args, name)).read_bytes()
                 for name in input_names if getattr(args, name)}
    snapshot_by_path = {bc.os_path_key(Path(getattr(args, name))): snapshots[name]
                        for name in input_names if getattr(args, name)}
    catalog = load_json(Path(args.catalog), "benchmark_catalog.schema.json", "catalog", snapshots["catalog"])
    manifest = load_json(Path(args.manifest), "engine_manifest.schema.json", "manifest", snapshots["manifest"])
    manifest_errors = bc.check_manifest_semantics(manifest)
    if manifest_errors:
        raise InputError("manifest: " + "; ".join(manifest_errors[:5]))
    if manifest["platform"]["os"] != args.os:
        raise InputError(f"manifest platform.os {manifest['platform']['os']} differs from --os {args.os}")
    summaries = load_jsonl(Path(args.summary), "eval_summary.schema.json", "summary", snapshots["summary"])
    traces = load_jsonl(Path(args.traces), "trajectory_record.schema.json", "traces", snapshots["traces"])
    metrics = load_json(Path(args.metrics), "run_metrics.schema.json", "metrics", snapshots["metrics"]) if args.metrics else None
    try:
        bc.check_catalog_labels(catalog)
    except bc.DataError as exc:
        raise InputError(f"catalog labels invalid: {exc}") from exc
    if metrics:
        if metrics["manifest"]["manifest_sha256"] != manifest["manifest_sha256"]:
            raise InputError("metrics were produced under a different manifest")
        if metrics["os"] != args.os:
            raise InputError(f"metrics os {metrics['os']} differs from --os {args.os}")
        started_t = _parse_utc(metrics["started_utc"])
        finished_t = _parse_utc(metrics["finished_utc"])
        if finished_t < started_t:
            raise InputError("metrics finished_utc is earlier than started_utc")
        if metrics["manifest"].get("file_sha256") is not None \
                and metrics["manifest"]["file_sha256"] != bc.sha256_bytes(snapshots["manifest"]):
            raise InputError("metrics manifest file_sha256 differs from the manifest bytes at hand")

    enforce = bool(args.enforce_l2_gates or args.enforce_l3_gates)
    is_blind = catalog["dataset"] == "blind_500"
    need_binding = bool(enforce or is_blind or args.input or args.sha256sums or args.metrics)
    problems = None
    if need_binding:
        if not args.input or not args.sha256sums or not metrics:
            raise InputError("bound scoring requires --input, --sha256sums and --metrics (no partial batches)")
        if is_blind and args.input and catalog.get("input_file") \
                and Path(catalog["input_file"]).name != Path(args.input).name:
            raise InputError("catalog input_file does not name --input")
        if (is_blind or enforce) and (manifest.get("freeze_stage") != "pre_blind" or not manifest.get("solver_config")
                                      or not is_blind):
            raise InputError("require matching pre_blind manifest and blind_500 catalog")
        ok, faults = verify_sha256sums(Path(args.sha256sums), [Path(args.input), Path(args.catalog)], snapshot_by_path)
        if not ok:
            raise InputError("; ".join(faults))
        records = load_jsonl(Path(args.input), "problem_jsonl.schema.json", "input", snapshots["input"])
        if not records or any(any(type(v) is not int for v in p.get("budget", {}).values()) for p in records):
            raise InputError("input budget fields require integer literals")
        problems = {p["problem_id"]: p for p in records}
        if len(problems) != len(records) or len(catalog["problems"]) != len(
                {e["problem_id"] for e in catalog["problems"]}):
            raise InputError("input and catalog problem_id values must each be unique")
        if set(problems) != {e["problem_id"] for e in catalog["problems"]}:
            raise InputError("input and catalog must bind the same problem_id set")
        ids = [p["problem_id"] for p in records]
        expected_n = 500 if (is_blind or enforce) else len(records)
        metrics_problems = metrics["problems"]
        if (len(ids) != expected_n or len(metrics_problems) != len(ids)
                or [(i, pid) for i, pid in enumerate(ids, 1)] !=
                   [(m["line_no"], m["problem_id"]) for m in metrics_problems]):
            raise InputError(f"input/metrics must match in line order with {expected_n} unique ids")
        if (is_blind or enforce) and (ids != [t["problem_id"] for t in traces]
                                      or ids != [s["problem_id"] for s in summaries]):
            raise InputError(f"input/summary/trace must match in order with {expected_n} unique ids")

        data = metrics["dataset"]
        if (metrics.get("tool") != "run_eval_batch.py"
                or data["input_sha256"] != bc.sha256_bytes(snapshots["input"])
                or data["catalog_sha256"] != bc.sha256_bytes(snapshots["catalog"])
                or data["dataset_version"] != catalog["dataset_version"]
                or data.get("sha256sums_ok") is not True or metrics["exit_code"] != 0
                or metrics["process_returncode"] != 0 or metrics["stdout_lines"] != len(records)
                or metrics["manifest"].get("backend") != manifest["engine"]["backend"]
                or metrics["manifest"].get("engine_version") != manifest["engine"]["version"]
                or metrics["manifest"].get("model_sha256") != manifest["model"]["sha256"]):
            raise InputError("run is not a complete successful run bound to the same inputs/manifest/tool")
        if (is_blind or enforce) and (metrics["submit_mode"] != "sequential" or metrics["jobs"] != 1):
            raise InputError("blind/gated scoring requires sequential submission with jobs=1")
        previous_complete: dt.datetime | None = None
        for m in metrics_problems:
            if "submit_utc" not in m or "complete_utc" not in m:
                raise InputError("metrics samples lack submit_utc/complete_utc timestamps")
            submit_t = _parse_utc(m["submit_utc"])
            complete_t = _parse_utc(m["complete_utc"])
            delta_ms = (complete_t - submit_t).total_seconds() * 1000.0
            if delta_ms < -2.0 or abs(m["wall_ms"] - delta_ms) > 2.0:
                raise InputError(f"{m['problem_id']}: wall_ms {m['wall_ms']} disagrees with submit/complete timestamps")
            if submit_t < started_t - dt.timedelta(milliseconds=2):
                raise InputError(f"{m['problem_id']}: submit_utc precedes the batch started_utc")
            if complete_t > finished_t + dt.timedelta(milliseconds=2):
                raise InputError(f"{m['problem_id']}: complete_utc is after the batch finished_utc")
            if metrics["submit_mode"] == "sequential" and previous_complete is not None \
                    and submit_t < previous_complete - dt.timedelta(milliseconds=2):
                raise InputError(f"{m['problem_id']}: submitted before previous problem completed in sequential run")
            previous_complete = complete_t
        faults = check_budget_tiers([(i, "", p) for i, p in enumerate(records, 1)], catalog)
        if faults:
            raise InputError(faults[0])

    report = score(summaries, traces, metrics, catalog, manifest, args.os, problems,
                   allow_synthetic_rule_proof=allow_synthetic_rule_proof)
    report["input_bound"] = problems is not None
    report["scope"] = "automated_checks_only"
    report["manifest_file_sha256"] = bc.sha256_bytes(snapshots["manifest"])
    report["sha256sums_file_sha256"] = bc.sha256_bytes(snapshots["sha256sums"]) if args.sha256sums else None
    ok, failures = evaluate_gates(report, args.enforce_l2_gates, args.enforce_l3_gates)
    report["gates"] = {"l2_enforced": args.enforce_l2_gates, "l3_enforced": args.enforce_l3_gates,
                       "ok": ok, "failures": failures}
    backend = report["backend"]
    stem = args.report_name or f"{report['dataset']}_{args.os}_{backend}_{manifest['manifest_sha256'][:8]}"
    if args.report_name and re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,200}", args.report_name) is None:
        raise InputError(f"invalid --report-name {args.report_name!r}")
    if args.report_dir:
        out_dir = Path(args.report_dir)
        targets = [out_dir / f"{stem}.json", out_dir / f"{stem}.md"]
        protected = [p for p in (args.input, args.summary, args.traces, args.metrics,
                                args.catalog, args.manifest, args.sha256sums) if p]
        bc.check_output_file_collisions(targets, protected)
        out_dir.mkdir(parents=True, exist_ok=True)
        targets[0].write_bytes((json.dumps(report, ensure_ascii=False, indent=1) + "\n").encode("utf-8"))
        targets[1].write_bytes(to_markdown(report, failures, args.enforce_l2_gates, args.enforce_l3_gates).encode("utf-8"))
        print(f"reports written: {targets[0]} / {targets[1]}")
    overall = report["overall"]
    print(f"score_benchmark: {overall['passed']}/{overall['count']} passed ({overall['pass_rate']:.2%}), "
          f"unresolved {overall['unresolved']}, defects {len(report['rule_proven_defects'])}; "
          f"L2 {'on' if args.enforce_l2_gates else 'off'} L3 {'on' if args.enforce_l3_gates else 'off'} -> "
          f"{'PASS' if ok else 'FAIL'}")
    for text in failures:
        print(f"  gate failure: {text}")
    controlled = report["l3"]["controlled_cancel"]
    if controlled["provided"]:
        print(f"  controlled cancel SLA (independent): {'PASS' if controlled['ok'] else 'FAIL'}")
        for text in controlled["failures"]:
            print(f"    controlled cancel failure: {text}")
    return (0 if ok else 1), report


# ---- selftest ----------------------------------------------------------------------------------
def _build_small_u_sgf() -> str:
    """Dense checkerboard leaving dd=(3,3) and pp=(15,15) empty.

    Each empty point captures its four adjacent white stones, so legal root U is exactly {dd, pp, pass}
    for PL[B]. Every other stone has no adjacent same-color stone and stays alive. Synthetic U is tiny yet
    complete, so partial-U fixtures cannot accidentally pass strict U checks.
    """
    skip = {bc.sgf_to_coord("dd"), bc.sgf_to_coord("pp")}
    black, white = [], []
    for r in range(19):
        for c in range(19):
            if (r, c) in skip:
                continue
            (black if (r + c) % 2 == 0 else white).append(f"[{bc.coord_to_sgf(r, c)}]")
    return f"(;FF[4]GM[1]SZ[19]PL[B]AB{''.join(black)}AW{''.join(white)})"


SMALL_U_SGF = _build_small_u_sgf()


def _synthetic(tmp: Path, *, slow_core: int = 0, break_basic: int = 0, drop_core_samples: int = 0,
               add_defect: bool = False, cancel_samples: bool = True) -> dict[str, Path]:
    import trace_factory as tf

    sizes = {"basic_life_kill": 200, "ko_seki": 100, "sente_score": 80, "advanced": 120}
    inputs = []
    frozen = tf.sample_manifest(True)
    catalog_entries = []
    summaries = []
    traces = []
    problems_meta = []
    serial = 0
    base_dt = dt.datetime(2026, 1, 1, tzinfo=dt.timezone.utc)
    cursor_ms = 0
    for group, count in sizes.items():
        for i in range(count):
            serial += 1
            pid = f"{group}_{i:03d}"
            catalog_entries.append({"problem_id": pid, "group": group, "rank": "5d", "source": {"name": "selftest"},
                                    "classification_reason": "synthetic", "history_origin_review": "synthetic",
                                    "accepted_first_moves": [{"move": "pp", "defender_status": "kDead", "sente": True, "score_order": 1}]})
            wrong = group == "basic_life_kill" and i < break_basic
            move = "dd" if wrong else "pp"
            # Defect case: a kRuleProven claim whose status contradicts the gold label of the same move.
            proven = add_defect and group == "basic_life_kill" and i == 0
            status = "kSeki" if proven else "kDead"
            evidence = "kRuleProven" if proven else "kEngineEstimated"
            best = [tf.candidate(move, status, evidence, source="benson_original_board" if proven else "strict+lenient",
                                 is_sente_solver=True, roi_strict=1.0, roi_lenient=1.0, roi_lead=1.0)]
            unchecked = [{"move": m, "reason": "not_dispatched", "detail": None}
                         for m in sorted({"dd", "pp", "pass"} - {move}, key=bc._move_sort_key)]
            queries = [tf.query(f"{pid}_strict", "root_probe", "strict"), tf.query(f"{pid}_lenient", "root_probe", "lenient")]
            if cancel_samples and serial == 1:
                queries.append(tf.query(f"{pid}_cancel", "root_probe", "equal", completion_reason="cancelled",
                                        cancel_dispatch_ms=1.5, stop_confirm_ms=20.0))
            record = {"problem_id": pid, "sgf": SMALL_U_SGF,
                      "history_origin": "kSetupPosition", "budget": {"total_query_budget": 64 if group == "advanced" else 32}}
            inputs.append(record)
            trace_rec = tf.make_trajectory_record(
                record, solution_sgf=record["sgf"][:-1] + ";B[" + move + "])",
                resolved_polarity="kKill", stop_reason="kSearchConverged", history_assumption="kFreshSetup",
                best=best, unresolved=[], unchecked=unchecked, queries=queries,
                target_zone=["oo"], target_chains=["oo"], status_goal_achieved=proven, manifest_sha256=frozen["manifest_sha256"])
            traces.append(trace_rec)
            summaries.append({"problem_id": pid, "best_status": status, "evidence_level": evidence, "best_moves": [move],
                              "goal_proving_move": "pp" if proven else None, "status_goal_achieved": proven,
                              "tiebreak_optimization_completed": False,
                              "all_candidates_evaluated": trace_rec["all_candidates_evaluated"],
                              "root_optimality_confirmed": False, "history_assumption": "kFreshSetup",
                              "stop_reason": "kSearchConverged"})
            slow = group != "advanced" and serial % max(1, 380 // slow_core) == 0 if slow_core else False
            wall = 2300 if slow else (900 if group == "advanced" else 100)
            submit_dt = base_dt + dt.timedelta(milliseconds=cursor_ms)
            complete_dt = submit_dt + dt.timedelta(milliseconds=wall)
            cursor_ms += wall + 5
            problems_meta.append({"problem_id": pid, "line_no": serial, "wall_ms": wall,
                                  "submit_utc": _fmt_utc(submit_dt), "complete_utc": _fmt_utc(complete_dt)})
    if drop_core_samples:
        problems_meta = [m for m in problems_meta if m["problem_id"] not in {f"basic_life_kill_{i:03d}" for i in range(drop_core_samples)}]
    paths = {}
    (tmp / "catalog.json").write_bytes(json.dumps({"schema_version": 1, "dataset": "blind_500", "dataset_version": "selftest",
                                                    "usage_scope": "selftest", "problems": catalog_entries}).encode("utf-8"))
    paths["catalog"] = tmp / "catalog.json"
    (tmp / "summary.jsonl").write_bytes(b"".join(bc.dump_json_line(s) for s in summaries))
    paths["summary"] = tmp / "summary.jsonl"
    (tmp / "traces.jsonl").write_bytes(b"".join(bc.dump_json_line(t) for t in traces))
    paths["traces"] = tmp / "traces.jsonl"
    paths["input"] = tmp / "blind_500.jsonl"
    paths["input"].write_bytes(b"".join(bc.dump_json_line(p) for p in inputs))
    paths["sums"] = tmp / "SHA256SUMS"
    paths["sums"].write_bytes("".join(f"{bc.sha256_file(p)}  {p.name}\n" for p in (paths["input"], paths["catalog"])).encode("utf-8"))
    (tmp / "metrics.json").write_bytes(json.dumps({
        "schema_version": 1, "tool": "run_eval_batch.py", "os": "windows", "started_utc": "2026-01-01T00:00:00.000Z",
        "finished_utc": "2026-01-01T00:10:00.000Z", "eval_bin": {"path": "tsumego-eval", "sha256": "1" * 64},
        "manifest": {"path": "m.json", "manifest_sha256": frozen["manifest_sha256"], "engine_version": frozen["engine"]["version"],
                     "backend": frozen["engine"]["backend"], "model_sha256": frozen["model"]["sha256"]},
        "dataset": {"input_path": "blind_500.jsonl", "input_sha256": bc.sha256_file(paths["input"]), "sha256sums_ok": True, "catalog_path": "catalog.json",
                    "catalog_sha256": bc.sha256_file(paths["catalog"]), "dataset_version": "selftest"},
        "submit_mode": "sequential", "jobs": 1, "problems": problems_meta, "exit_code": 0,
        "process_returncode": 0, "stdout_lines": 500}).encode("utf-8"))
    paths["metrics"] = tmp / "metrics.json"
    return paths


def selftest_gates() -> int:
    import tempfile

    import trace_factory as tf

    failures: list[str] = []
    with tempfile.TemporaryDirectory() as tmp_name:
        tmp = Path(tmp_name)
        cases = [
            ("L2 and L3 within limits -> exit 0", {}, ["--enforce-l2-gates", "--enforce-l3-gates"], 0),
            ("L2 passes but L3 regular P95 exceeds 2200 ms -> non-zero", {"slow_core": 30}, ["--enforce-l2-gates", "--enforce-l3-gates"], 1),
            ("L3 ok but L2 basic group below 196 -> non-zero", {"break_basic": 5}, ["--enforce-l2-gates", "--enforce-l3-gates"], 1),
            ("missing regular latency samples -> non-zero", {"drop_core_samples": 1}, ["--enforce-l2-gates", "--enforce-l3-gates"], 2),
            ("no cancel samples -> L3 fails closed", {"cancel_samples": False}, ["--enforce-l2-gates", "--enforce-l3-gates"], 1),
            ("erroneous kRuleProven -> non-zero", {"add_defect": True}, ["--enforce-l2-gates", "--enforce-l3-gates"], 1),
            ("gates not enforced -> exit 0 even with slow problems", {"slow_core": 30}, [], 0),
            ("only L2 enforced ignores slow problems", {"slow_core": 30}, ["--enforce-l2-gates"], 0),
        ]
        for index, (label, kwargs, flags, expected) in enumerate(cases):
            case_dir = tmp / f"case_{index}"
            case_dir.mkdir()
            paths = _synthetic(case_dir, **kwargs)  # type: ignore[arg-type]
            manifest_path = case_dir / "manifest.json"
            manifest_path.write_text(json.dumps(tf.sample_manifest(True)), encoding="utf-8")
            code, _report = run_main_quiet([
                "--os", "windows", "--manifest", str(manifest_path), "--summary", str(paths["summary"]),
                "--traces", str(paths["traces"]), "--metrics", str(paths["metrics"]),
                "--input", str(paths["input"]), "--sha256sums", str(paths["sums"]),
                "--catalog", str(paths["catalog"]), *flags],
                allow_synthetic_rule_proof=kwargs.get("add_defect", False))
            status = "ok" if code == expected else "FAIL"
            if code != expected:
                failures.append(f"{label}: exit {code}, expected {expected}")
            print(f"  [{status}] {label}: exit={code} expected={expected}")
    if failures:
        for failure in failures:
            print(f"selftest FAIL: {failure}", file=sys.stderr)
        return 1
    print("score_benchmark --selftest-gates: PASS")
    return 0


def run_main_quiet(argv: list[str], *, allow_synthetic_rule_proof: bool = False) -> tuple[int, dict[str, Any] | None]:
    import contextlib
    import io

    with contextlib.redirect_stdout(io.StringIO()):
        try:
            return run(build_parser().parse_args(argv), allow_synthetic_rule_proof=allow_synthetic_rule_proof)
        except (InputError, bc.DataError, OSError, ValueError) as exc:
            print(f"input error: {exc}", file=sys.stderr)
            return 2, None


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="score_benchmark.py", description="L2 + L3 dual-gate benchmark scorer.")
    # Required arguments are checked in main() so that --selftest-gates can run without them.
    parser.add_argument("--os", choices=["windows", "linux", "macos"])
    parser.add_argument("--manifest")
    parser.add_argument("--summary")
    parser.add_argument("--traces")
    parser.add_argument("--metrics")
    parser.add_argument("--catalog")
    parser.add_argument("--input")
    parser.add_argument("--sha256sums")
    parser.add_argument("--report-dir")
    parser.add_argument("--report-name", help="override the report file stem")
    parser.add_argument("--enforce-l2-gates", action="store_true")
    parser.add_argument("--enforce-l3-gates", action="store_true")
    parser.add_argument("--selftest-gates", action="store_true")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest_gates:
        return selftest_gates()
    missing = [name for name in ("os", "manifest", "summary", "traces", "catalog") if getattr(args, name) is None]
    if missing:
        parser.error("the following arguments are required: " + ", ".join("--" + m for m in missing))
    try:
        code, _ = run(args)
        return code
    except (InputError, bc.DataError, OSError, ValueError) as exc:
        print(f"score_benchmark: input error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
