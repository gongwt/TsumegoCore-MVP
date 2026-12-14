#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/board_state.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Arbitrates concurrent `StopReason` values strictly according to `StopReasonPriority`.
[[nodiscard]] StopReason ArbitrateStopReason(
    std::span<const StopReason> observed_reasons,
    StopReason fallback_reason = StopReason::kSearchConverged) noexcept;

/// Computes solver-perspective `LifeStatus` rank (5 highest .. 1 lowest; `kUnknown` -> 0).
/// Under `ProblemPolarity::kKill`, strictly reverses the defender preference order (`kKill + kSekiOverKo`:
/// `kDead(5) > kDefenderUnfavorableKo(4) > kDefenderFavorableKo(3) > kSeki(2) > kUnconditionalAlive(1)`).
[[nodiscard]] uint8_t RankerStatusRank(
    LifeStatus status,
    ProblemPolarity resolved_polarity,
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki) noexcept;

/// Evaluates whether `status` satisfies `problem`'s configured objective under `resolved_polarity`.
[[nodiscard]] bool RankerStatusSatisfiesObjective(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    LifeStatus status) noexcept;

/// Formats solver-facing status text from defender-perspective `LifeStatus` and `resolved_polarity`.
[[nodiscard]] std::string RankerFormatSolverFacingLabel(
    LifeStatus status,
    ProblemPolarity resolved_polarity);

/// Result of computing F5 fixed `M`-mask (`roi_mask & ~artificial_probe_moves`) local score leads.
/// Missing or non-finite ownership tensors leave corresponding score fields as `std::nullopt`
/// (NEVER zero-filled) alongside an explicit `missing_metric_reason`.
struct RoiScoreCalculation {
    std::optional<double> roi_score_strict_solver;
    std::optional<double> roi_score_lenient_solver;
    std::optional<double> roi_score_lead_solver;
    std::optional<std::string> missing_metric_reason;
};

[[nodiscard]] RoiScoreCalculation ComputeRoiScoreLeadSolver(
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    ProblemPolarity resolved_polarity,
    std::optional<std::span<const float, kBoardIntersections>> strict_ownership_defender,
    std::optional<std::span<const float, kBoardIntersections>> lenient_ownership_defender);

/// Explicit PV comparability contract (design doc F5 Rule 2 item 4):
/// PV length may break ties within a subgroup ONLY when all tied moves share identical probe config,
/// visits cap, and truncation rule (`comparable == true` and equal signatures).
struct PvComparabilitySignature {
    bool comparable = false;
    std::string probe_signature;
    uint32_t visits_cap = 0;
    std::string truncation_rule;

    [[nodiscard]] bool operator==(const PvComparabilitySignature& rhs) const noexcept = default;
};

struct RankerCandidateInput {
    MoveEvalSummary summary;
    std::optional<double> roi_score_strict_solver;
    std::optional<double> roi_score_lenient_solver;
    std::optional<std::string> missing_metric_reason;
    PvComparabilitySignature pv_comparability;
    /// True iff this candidate's rule proof triggered legal early sibling cancellation while
    /// `!optimize_sente_and_score` (S2b early-return path).
    bool short_circuited_winner = false;
};

struct RankerInput {
    const TsumegoProblem* problem = nullptr;
    ProblemPolarity resolved_polarity = ProblemPolarity::kLive;
    RoiTiebreakConflictPolicy roi_tiebreak_conflict_policy = RoiTiebreakConflictPolicy::kUseMean;
    double suboptimal_score_gap = 0.60;

    bool root_candidates_enumerated = false;
    uint32_t legal_root_candidate_count = 0;
    bool all_higher_statuses_strictly_excluded = false;
    bool unevaluated_candidates_strictly_excluded_from_best = false;
    bool top_tiebreak_strictly_rule_proven = false;

    BitMask361 artificial_probe_moves;
    std::vector<RankerCandidateInput> candidates;
    std::vector<MoveOrPass> unchecked_candidates;
};

struct RankedCandidateMetadata {
    MoveEvalSummary summary;
    std::optional<double> roi_score_strict_solver;
    std::optional<double> roi_score_lenient_solver;
    std::optional<std::string> missing_metric_reason;
};

struct RankerResult {
    LifeStatus best_status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    std::optional<MoveOrPass> goal_proving_move;
    bool status_goal_achieved = false;
    bool tiebreak_optimization_completed = false;
    bool all_candidates_evaluated = false;
    bool root_optimality_confirmed = false;
    std::optional<bool> is_sente_solver;
    std::optional<double> roi_score_lead_solver;
    bool score_tiebreak_skipped_due_to_conflict = false;
    std::vector<MoveEvalSummary> best_moves;
    std::vector<MoveEvalSummary> unresolved_moves;
    std::vector<RankedCandidateMetadata> candidate_records;
};

/// Ranks evaluated candidates strictly according to the F5 S1–S9 contract:
/// isolates `kUnknown`/`kUnresolved`, distinguishes `goal_proving_move` from `best_moves[0]`,
/// applies whole-group skips on missing sente / missing or conflicting ROI score / non-comparable PV,
/// marks `is_suboptimal` strictly within comparable groups, computes exact optimality truth tables,
/// and mirrors top-level summary fields from `best_moves[0]`.
[[nodiscard]] Expected<RankerResult, ErrorDetail> RankCandidates(const RankerInput& input);

} // namespace tsumego::v1
