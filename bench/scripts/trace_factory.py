"""Reference TrajectoryRecord assembler (test fixture factory and executable format example).

Shows how an exporter turns a problem plus a SolveReport-like summary plus controller diagnostics
into one consistent TrajectoryRecord: stage counts are derived from the query list, the root ledger
is derived from the candidate lists, and top-level fields mirror best_moves[0]. goal_proving_move
defaults to best_moves[0] and takes another proven candidate for the S4 split. Tests use it to build
valid records and then corrupt single fields to prove the read-back assertions fire.
"""
from __future__ import annotations

import copy
from typing import Any

import bench_common as bc

WIN_ASSET = "https://github.com/lightvector/KataGo/releases/download/v1.18.2/katago-v1.18.2-cuda12.8-cudnn9.8.0-windows-x64.zip"


def sample_manifest(with_solver_config: bool = False) -> dict[str, Any]:
    """A structurally valid engine-stage manifest with a correct self hash (synthetic hashes)."""
    manifest: dict[str, Any] = {
        "schema_version": 1,
        "freeze_stage": "pre_blind" if with_solver_config else "engine",
        "created_utc": "2026-12-04T00:00:00.000Z",
        "created_by": "trace_factory.sample_manifest",
        "engine": {
            "name": "KataGo", "version": bc.FROZEN_ENGINE_VERSION, "backend": "cuda-cudnn",
            "executable_file": "katago.exe", "executable_sha256": "3" * 64,
            "source": {"kind": "release_asset", "url": WIN_ASSET, "archive_sha256": "4" * 64,
                       "git_commit": None, "git_tag": None, "build_options": []},
        },
        "model": {"name": bc.FROZEN_MODEL_NAME, "file": bc.FROZEN_MODEL_NAME + ".bin.gz",
                  "source": "https://media.katagotraining.org/uploaded/networks/models/kata1/" + bc.FROZEN_MODEL_NAME + ".bin.gz",
                  "sha256": "5" * 64, "bytes": 97898094},
        "platform": {"os": "windows", "arch": "x64", "hardware": "synthetic", "gpu": "synthetic", "gpu_driver": "0",
                     "backend_version": "CUDA 12.8 / cuDNN 9.8.0.87", "precision": "auto", "compiler": "MSVC 19.44.35207 (v143)",
                     "boost_version": "1.92.0", "vcpkg_triplet": "x64-windows",
                     "runtime_dlls": [{"name": "katago.exe", "version": "1.18.2", "sha256": "3" * 64, "bytes": 21638144,
                                       "origin": "katago-v1.18.2-cuda12.8-cudnn9.8.0-windows-x64.zip"}]},
        "analysis_config": {"file": "analysis.cfg", "sha256": "6" * 64, "rules": "chinese-ogs",
                            "report_analysis_winrates_as": "BLACK", "ignore_pre_root_history": False,
                            "ignore_all_history": False, "max_analysis_threads": 2,
                            "num_search_threads_per_analysis_thread": 16, "nn_max_batch_size": 64,
                            "engine_process_count": 1, "max_in_flight": 4, "max_queue": 64,
                            "trt_engine_cache_dir": None, "precision_param": "auto", "startup_overrides": {}},
    }
    if with_solver_config:
        config = copy.deepcopy(bc.DEFAULT_SOLVER_CONFIG)
        config["ko_threat_template_set_version"] = "kb-fixture-v1"
        config["override_settings"] = dict(config["override_settings"])
        manifest["solver_config"] = config
    manifest["manifest_sha256"] = bc.manifest_self_hash(manifest)
    return manifest


SAMPLE_ANALYSIS_CFG = """# KataGo v1.18.2 analysis engine config (frozen by engine_manifest.*.json: analysis_config.sha256).
reportAnalysisWinratesAs = BLACK
rules = chinese-ogs
ignorePreRootHistory = false
ignoreAllHistory = false
numAnalysisThreads = 2
numSearchThreadsPerAnalysisThread = 16
nnMaxBatchSize = 64
cudaUseFP16 = auto
"""


def candidate(
    move: str,
    status: str,
    evidence_level: str,
    *,
    satisfies_target: bool = False,
    source: str = "strict+lenient",
    visits_strict: int = 800,
    visits_lenient: int = 800,
    visits_equal: int | None = None,
    is_sente_solver: bool | None = None,
    roi_strict: float | None = None,
    roi_lenient: float | None = None,
    roi_lead: float | None = None,
    missing_metric_reason: str | None = None,
    pv: list[str] | None = None,
) -> dict[str, Any]:
    metrics = (is_sente_solver, roi_strict, roi_lenient, roi_lead)
    if any(m is None for m in metrics) and missing_metric_reason is None:
        missing_metric_reason = "not_computed_in_this_fixture"
    return {
        "move": move,
        "status": status,
        "evidence_level": evidence_level,
        "satisfies_target": satisfies_target,
        "solver_facing_label": status,
        "is_suboptimal": False,
        "proof_or_probe_source": source,
        "visits_strict": visits_strict,
        "visits_lenient": visits_lenient,
        "visits_equal": visits_equal,
        "is_sente_solver": is_sente_solver,
        "roi_score_strict_solver": roi_strict,
        "roi_score_lenient_solver": roi_lenient,
        "roi_score_lead_solver": roi_lead,
        "missing_metric_reason": missing_metric_reason,
        "pv": pv if pv is not None else [move],
    }


def query(
    query_id: str,
    stage: str,
    probe_id: str,
    *,
    history_path: list[list[str]] | None = None,
    visits: int = 800,
    max_visits: int = 800,
    calibrated_komi: float = 0.0,
    completion_reason: str = "converged",
    reference_state: dict[str, Any] | None = None,
    cancel_dispatch_ms: float | None = None,
    stop_confirm_ms: float | None = None,
) -> dict[str, Any]:
    if reference_state is None:
        reference_state = {
            "template_set_version": "kb-fixture-v1",
            "sente_dame_point": None,
            "instances": [{"template_id": "throwin-lg", "anchor": "qs", "orientation": 0, "color_swapped": False}],
        }
    return {
        "query_id": query_id,
        "stage": stage,
        "probe_id": probe_id,
        "history_path": history_path or [],
        "reference_state": reference_state,
        "reference_state_reason": None,
        "calibrated_komi": calibrated_komi,
        "max_visits_requested": max_visits,
        "visits": visits,
        "elapsed_ms": 3,
        "queue_ms": 0,
        "completion_reason": completion_reason,
        "rules_overridden": completion_reason == "rules_overridden",
        "cancel_dispatch_ms": cancel_dispatch_ms,
        "stop_confirm_ms": stop_confirm_ms,
    }


def reference_state(template_id: str = "throwin-lg", anchor: str = "qs", sente_dame_point: str | None = None) -> dict[str, Any]:
    return {
        "template_set_version": "kb-fixture-v1",
        "sente_dame_point": sente_dame_point,
        "instances": [{"template_id": template_id, "anchor": anchor, "orientation": 0, "color_swapped": False}],
    }


def make_trajectory_record(
    problem: dict[str, Any],
    *,
    resolved_polarity: str | None,
    stop_reason: str,
    history_assumption: str,
    best: list[dict[str, Any]],
    unresolved: list[dict[str, Any]],
    unchecked: list[dict[str, Any]],
    queries: list[dict[str, Any]],
    target_zone: list[str] | None,
    target_chains: list[str] | None,
    status_goal_achieved: bool = False,
    goal_proving_move: str = "",
    tiebreak_optimization_completed: bool = False,
    root_optimality_confirmed: bool = False,
    framing_error: str | None = None,
    entered_move_selection: bool = True,
    manifest_sha256: str = "0" * 64,
    defaults: dict[str, int] | None = None,
    seki_check_result: str | None = None,
    seki_check_reason: str | None = "not_triggered_no_dame_neutrality",
    ko_diagnostic: dict[str, Any] | None = None,
    tier2_branches: list[dict[str, Any]] | None = None,
    error_detail: dict[str, Any] | None = None,
    solution_sgf: str | None = None,
) -> dict[str, Any]:
    view = bc.problem_view(problem)
    stats = {"root_probe_queries": 0, "focus_and_refill_queries": 0, "tier2_queries": 0, "fallback_queries": 0, "total_wall_ms": 12}
    stage_key = {"root_probe": "root_probe_queries", "focus_refill": "focus_and_refill_queries",
                 "tier2": "tier2_queries", "fallback": "fallback_queries"}
    for q in queries:
        stats[stage_key[q["stage"]]] += 1
    if not entered_move_selection:
        best, unresolved, unchecked = [], [], []
    if ko_diagnostic is None:
        ko_diagnostic = {"involved": False, "first_capture_side": None, "first_threat_side": None,
                         "approach_extra_plies": None, "exchange_delta_solver": None,
                         "answered_branch": None, "ignored_branch": None, "reason": "no_ko_flip_between_probes"}
    record: dict[str, Any] = {
        "schema_version": 1,
        "problem_id": problem["problem_id"],
        "input_sha256": bc.input_sha256(problem, defaults),
        "manifest_sha256": manifest_sha256,
        "effective_budget": bc.effective_budget(problem, defaults),
        "target_coord": bc.coord_to_sgf(*view.target_coord) if view.target_coord is not None else None,
        "target_zone": bc.sorted_coords(target_zone) if target_zone is not None else None,
        "target_zone_reason": None if target_zone is not None else "no_explicit_target_zone",
        "target_chains": bc.sorted_coords(target_chains) if target_chains is not None else None,
        "target_chains_reason": None if target_chains is not None else "target_unresolved_before_selection",
        "entered_move_selection": entered_move_selection,
        "resolved_polarity": resolved_polarity,
        "survival_semantics": problem.get("survival_semantics", "kLiveInZone"),
        "preference_order": problem.get("preference_order", "kFavorableKoOverSeki"),
        "objective_mode": problem.get("objective_mode", "kFindBestStatus"),
        "acceptable_statuses": sorted(problem.get("acceptable_statuses", [])),  # sorted by enum name: part of the canonical input text
        "best_status": best[0]["status"] if best else "kUnknown",
        "evidence_level": best[0]["evidence_level"] if best else "kUnresolved",
        # Empty = the recommendation itself proves the goal (rules 1 / 3a); pass another proven candidate for S4.
        "goal_proving_move": goal_proving_move or (best[0]["move"] if status_goal_achieved and best else None),
        "status_goal_achieved": status_goal_achieved,
        "tiebreak_optimization_completed": tiebreak_optimization_completed,
        "all_candidates_evaluated": bool(best) and not unresolved and not unchecked,
        "root_optimality_confirmed": root_optimality_confirmed,
        "stop_reason": stop_reason,
        "history_assumption": history_assumption,
        "framing_error": framing_error,
        "is_sente_solver": best[0]["is_sente_solver"] if best else None,
        "roi_score_lead_solver": best[0]["roi_score_lead_solver"] if best else None,
        "root_candidates_enumerated": entered_move_selection,
        "legal_root_candidate_count": (len(best) + len(unresolved) + len(unchecked)) if entered_move_selection else 0,
        "budget_stats": stats,
        "best_moves": best,
        "unresolved_moves": unresolved,
        "unchecked_candidates": unchecked,
        "seki_check_result": seki_check_result,
        "seki_check_reason": seki_check_reason,
        "ko_diagnostic": ko_diagnostic,
        "tier2_branches": tier2_branches or [],
        "query_diagnostics": queries,
        "error_detail": error_detail,
        "solution_sgf": solution_sgf if solution_sgf is not None else problem["sgf"],
    }
    return record
