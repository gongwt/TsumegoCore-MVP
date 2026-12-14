#include "solver/ranker.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace tsumego::v1 {
namespace {

inline constexpr double kScoreEps = 1e-9;

[[nodiscard]] double NormalizeZero(double v) noexcept {
    return (v == 0.0) ? 0.0 : v;
}

[[nodiscard]] ErrorDetail MakeConfigError(std::string field, std::string reason) {
    return ErrorDetail{
        .field = std::move(field),
        .reason = std::move(reason),
        .query_id = std::nullopt,
        .actual_rules = std::nullopt,
    };
}

[[nodiscard]] std::optional<double> SumMaskOwnershipSolver(
    const BitMask361& mask,
    std::span<const float, kBoardIntersections> ownership_defender,
    double polarity_sign) noexcept {
    double sum = 0.0;
    bool valid = true;
    ForEachPoint(mask, [&](uint16_t idx) {
        if (!valid) {
            return;
        }
        const double v = static_cast<double>(ownership_defender[idx]);
        if (!std::isfinite(v)) {
            valid = false;
            return;
        }
        sum += v;
    });
    if (!valid) {
        return std::nullopt;
    }
    return NormalizeZero(sum * polarity_sign);
}

struct PrimaryKey {
    bool is_proving_priority = false;
    bool satisfies_target = false;
    uint8_t status_rank = 0;

    [[nodiscard]] bool operator==(const PrimaryKey& rhs) const noexcept = default;
};

[[nodiscard]] bool PrimaryHigher(const PrimaryKey& lhs, const PrimaryKey& rhs) noexcept {
    if (lhs.is_proving_priority != rhs.is_proving_priority) {
        return lhs.is_proving_priority;
    }
    if (lhs.satisfies_target != rhs.satisfies_target) {
        return lhs.satisfies_target;
    }
    return lhs.status_rank > rhs.status_rank;
}

struct NormalizedEntry {
    MoveEvalSummary summary;
    std::optional<double> roi_score_strict_solver;
    std::optional<double> roi_score_lenient_solver;
    std::optional<std::string> missing_metric_reason;
    PvComparabilitySignature pv_comparability;
    bool short_circuited_winner = false;
    bool is_qualified = false;
    bool is_proving = false;
    uint8_t status_rank = 0;
    PrimaryKey primary{};
};

void NormalizeMissingMetricReason(NormalizedEntry& entry) {
    const bool any_missing = !entry.summary.is_sente_solver.has_value() ||
                             !entry.roi_score_strict_solver.has_value() ||
                             !entry.roi_score_lenient_solver.has_value() ||
                             !entry.summary.roi_score_lead_solver.has_value();
    if (!any_missing) {
        entry.missing_metric_reason = std::nullopt;
        return;
    }
    if (!entry.missing_metric_reason.has_value() || entry.missing_metric_reason->empty()) {
        if (!entry.summary.is_sente_solver.has_value() &&
            !entry.summary.roi_score_lead_solver.has_value()) {
            entry.missing_metric_reason = "missing_sente_and_roi_score_metrics";
        } else if (!entry.summary.is_sente_solver.has_value()) {
            entry.missing_metric_reason = "missing_sente_metric";
        } else if (!entry.roi_score_strict_solver.has_value()) {
            entry.missing_metric_reason = "missing_strict_roi_score";
        } else if (!entry.roi_score_lenient_solver.has_value()) {
            entry.missing_metric_reason = "missing_lenient_roi_score";
        } else {
            entry.missing_metric_reason = "missing_roi_score_lead";
        }
    }
}

[[nodiscard]] bool SubgroupHasProbeOrderConflict(
    const std::vector<NormalizedEntry*>& subgroup,
    RoiTiebreakConflictPolicy policy) noexcept {
    if (policy != RoiTiebreakConflictPolicy::kSkipScoreKeyOnConflict || subgroup.size() < 2U) {
        return false;
    }
    for (std::size_t i = 0; i < subgroup.size(); ++i) {
        const auto* a = subgroup[i];
        if (!a->roi_score_strict_solver.has_value() || !a->roi_score_lenient_solver.has_value()) {
            continue;
        }
        for (std::size_t j = i + 1U; j < subgroup.size(); ++j) {
            const auto* b = subgroup[j];
            if (!b->roi_score_strict_solver.has_value() || !b->roi_score_lenient_solver.has_value()) {
                continue;
            }
            const double sa = *a->roi_score_strict_solver;
            const double sb = *b->roi_score_strict_solver;
            const double la = *a->roi_score_lenient_solver;
            const double lb = *b->roi_score_lenient_solver;
            const bool strict_a_gt_b = (sa > sb + kScoreEps);
            const bool strict_b_gt_a = (sb > sa + kScoreEps);
            const bool lenient_a_gt_b = (la > lb + kScoreEps);
            const bool lenient_b_gt_a = (lb > la + kScoreEps);
            if ((strict_a_gt_b && lenient_b_gt_a) || (strict_b_gt_a && lenient_a_gt_b)) {
                return true;
            }
        }
    }
    return false;
}

void SortEvidencePvAndCoordSubgroup(
    std::vector<NormalizedEntry*>& items,
    bool enable_pv_tiebreak) {
    if (items.size() <= 1U) {
        return;
    }
    std::sort(items.begin(), items.end(), [](const NormalizedEntry* a, const NormalizedEntry* b) {
        if (a->summary.evidence_level != b->summary.evidence_level) {
            return static_cast<uint8_t>(a->summary.evidence_level) >
                   static_cast<uint8_t>(b->summary.evidence_level);
        }
        return a->summary.move.index < b->summary.move.index;
    });

    if (!enable_pv_tiebreak) {
        return;
    }

    // Within each equal evidence_level slice, check whole-slice PV comparability before sorting by pv.size().
    std::size_t begin = 0U;
    while (begin < items.size()) {
        std::size_t end = begin + 1U;
        while (end < items.size() &&
               items[end]->summary.evidence_level == items[begin]->summary.evidence_level) {
            ++end;
        }
        if (end - begin > 1U) {
            bool all_pv_comparable = items[begin]->pv_comparability.comparable;
            const PvComparabilitySignature& ref_sig = items[begin]->pv_comparability;
            for (std::size_t k = begin + 1U; k < end && all_pv_comparable; ++k) {
                if (!items[k]->pv_comparability.comparable ||
                    !(items[k]->pv_comparability == ref_sig)) {
                    all_pv_comparable = false;
                }
            }
            if (all_pv_comparable) {
                std::sort(
                    items.begin() + static_cast<std::ptrdiff_t>(begin),
                    items.begin() + static_cast<std::ptrdiff_t>(end),
                    [](const NormalizedEntry* a, const NormalizedEntry* b) {
                        if (a->summary.pv.size() != b->summary.pv.size()) {
                            return a->summary.pv.size() < b->summary.pv.size();
                        }
                        return a->summary.move.index < b->summary.move.index;
                    });
            }
        }
        begin = end;
    }
}

struct TiebreakOutcome {
    bool top_sente_skipped = false;
    bool top_score_skipped = false;
    bool top_score_conflict_skipped = false;
};

void ApplyLexicographicTiebreak(
    std::vector<NormalizedEntry*>& qualified,
    const RankerInput& input,
    TiebreakOutcome& out_info) {
    if (qualified.size() <= 1U) {
        return;
    }

    std::size_t pg_begin = 0U;
    bool first_primary_group = true;
    while (pg_begin < qualified.size()) {
        std::size_t pg_end = pg_begin + 1U;
        while (pg_end < qualified.size() &&
               qualified[pg_end]->primary == qualified[pg_begin]->primary) {
            ++pg_end;
        }

        if (pg_end - pg_begin > 1U) {
            bool all_have_sente = true;
            for (std::size_t i = pg_begin; i < pg_end; ++i) {
                if (!qualified[i]->summary.is_sente_solver.has_value()) {
                    all_have_sente = false;
                    break;
                }
            }

            std::vector<std::pair<std::size_t, std::size_t>> sente_subgroups;
            if (all_have_sente) {
                std::stable_sort(
                    qualified.begin() + static_cast<std::ptrdiff_t>(pg_begin),
                    qualified.begin() + static_cast<std::ptrdiff_t>(pg_end),
                    [](const NormalizedEntry* a, const NormalizedEntry* b) {
                        return (*a->summary.is_sente_solver && !*b->summary.is_sente_solver);
                    });
                std::size_t sb = pg_begin;
                while (sb < pg_end) {
                    std::size_t se = sb + 1U;
                    while (se < pg_end &&
                           *qualified[se]->summary.is_sente_solver ==
                               *qualified[sb]->summary.is_sente_solver) {
                        ++se;
                    }
                    sente_subgroups.emplace_back(sb, se);
                    sb = se;
                }
            } else {
                if (first_primary_group) {
                    out_info.top_sente_skipped = true;
                }
                sente_subgroups.emplace_back(pg_begin, pg_end);
            }

            bool first_sente_subgroup = true;
            for (const auto& [sb, se] : sente_subgroups) {
                std::vector<NormalizedEntry*> sub(
                    qualified.begin() + static_cast<std::ptrdiff_t>(sb),
                    qualified.begin() + static_cast<std::ptrdiff_t>(se));

                bool all_have_lead = (sub.size() > 1U);
                if (sub.size() > 1U) {
                    for (const NormalizedEntry* e : sub) {
                        if (!e->summary.roi_score_lead_solver.has_value() ||
                            !std::isfinite(*e->summary.roi_score_lead_solver)) {
                            all_have_lead = false;
                            break;
                        }
                    }
                }
                const bool conflict_skip =
                    all_have_lead &&
                    SubgroupHasProbeOrderConflict(sub, input.roi_tiebreak_conflict_policy);

                if (sub.size() > 1U && all_have_lead && !conflict_skip) {
                    double max_lead = *sub[0]->summary.roi_score_lead_solver;
                    for (std::size_t k = 1U; k < sub.size(); ++k) {
                        max_lead = std::max(max_lead, *sub[k]->summary.roi_score_lead_solver);
                    }
                    for (NormalizedEntry* e : sub) {
                        const double gap = max_lead - *e->summary.roi_score_lead_solver;
                        e->summary.is_suboptimal = (gap > input.suboptimal_score_gap + kScoreEps);
                    }
                    // Pure strict-weak-order total sort before fixed-anchor epsilon tie-bucket grouping.
                    std::sort(sub.begin(), sub.end(), [](const NormalizedEntry* a, const NormalizedEntry* b) {
                        const double sa = *a->summary.roi_score_lead_solver;
                        const double sb = *b->summary.roi_score_lead_solver;
                        if (sa != sb) {
                            return sa > sb;
                        }
                        if (a->summary.evidence_level != b->summary.evidence_level) {
                            return static_cast<uint8_t>(a->summary.evidence_level) >
                                   static_cast<uint8_t>(b->summary.evidence_level);
                        }
                        return a->summary.move.index < b->summary.move.index;
                    });
                    // Apply PV/coord tiebreak inside each equal-score sub-bucket.
                    std::size_t eb = 0U;
                    while (eb < sub.size()) {
                        std::size_t ee = eb + 1U;
                        while (ee < sub.size() &&
                               std::abs(*sub[ee]->summary.roi_score_lead_solver -
                                        *sub[eb]->summary.roi_score_lead_solver) <= kScoreEps) {
                            ++ee;
                        }
                        std::vector<NormalizedEntry*> bucket(
                            sub.begin() + static_cast<std::ptrdiff_t>(eb),
                            sub.begin() + static_cast<std::ptrdiff_t>(ee));
                        SortEvidencePvAndCoordSubgroup(bucket, /*enable_pv_tiebreak=*/true);
                        std::copy(bucket.begin(), bucket.end(), sub.begin() + static_cast<std::ptrdiff_t>(eb));
                        eb = ee;
                    }
                } else {
                    if (sub.size() > 1U && first_primary_group && first_sente_subgroup) {
                        out_info.top_score_skipped = true;
                        if (conflict_skip) {
                            out_info.top_score_conflict_skipped = true;
                        }
                    }
                    SortEvidencePvAndCoordSubgroup(sub, /*enable_pv_tiebreak=*/true);
                }

                std::copy(sub.begin(), sub.end(), qualified.begin() + static_cast<std::ptrdiff_t>(sb));
                first_sente_subgroup = false;
            }
        }
        first_primary_group = false;
        pg_begin = pg_end;
    }
}

} // namespace

StopReason ArbitrateStopReason(
    std::span<const StopReason> observed_reasons,
    StopReason fallback_reason) noexcept {
    if (observed_reasons.empty()) {
        return fallback_reason;
    }
    StopReason best = observed_reasons.front();
    uint8_t best_prio = StopReasonPriority(best);
    for (const StopReason r : observed_reasons.subspan(1U)) {
        const uint8_t p = StopReasonPriority(r);
        if (p > best_prio) {
            best = r;
            best_prio = p;
        }
    }
    return best;
}

uint8_t RankerStatusRank(
    LifeStatus status,
    ProblemPolarity resolved_polarity,
    LifePreferenceOrder preference_order) noexcept {
    if (status == LifeStatus::kUnknown) {
        return 0U;
    }
    uint8_t live_rank = 0U;
    switch (status) {
    case LifeStatus::kUnconditionalAlive:
        live_rank = 5U;
        break;
    case LifeStatus::kDefenderFavorableKo:
        live_rank = (preference_order == LifePreferenceOrder::kSekiOverKo) ? 3U : 4U;
        break;
    case LifeStatus::kSeki:
        live_rank = (preference_order == LifePreferenceOrder::kSekiOverKo) ? 4U : 3U;
        break;
    case LifeStatus::kDefenderUnfavorableKo:
        live_rank = 2U;
        break;
    case LifeStatus::kDead:
        live_rank = 1U;
        break;
    case LifeStatus::kUnknown:
        return 0U;
    }
    if (resolved_polarity == ProblemPolarity::kKill) {
        return static_cast<uint8_t>(6U - live_rank);
    }
    return live_rank;
}

bool RankerStatusSatisfiesObjective(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    LifeStatus status) noexcept {
    if (status == LifeStatus::kUnknown) {
        return false;
    }
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            return false;
        }
        return (problem.acceptable_statuses & ToStatusBit(status)) != 0U;
    }
    if (resolved_polarity == ProblemPolarity::kLive) {
        return status == LifeStatus::kUnconditionalAlive;
    }
    if (resolved_polarity == ProblemPolarity::kKill) {
        return status == LifeStatus::kDead;
    }
    return false;
}

std::string RankerFormatSolverFacingLabel(
    LifeStatus status,
    ProblemPolarity resolved_polarity) {
    if (status == LifeStatus::kUnknown) {
        return "未决";
    }
    if (resolved_polarity == ProblemPolarity::kKill) {
        switch (status) {
        case LifeStatus::kUnconditionalAlive:
            return "攻方失败（守方净活）";
        case LifeStatus::kDefenderFavorableKo:
            return "攻方不利劫（守方有利劫）";
        case LifeStatus::kSeki:
            return "双活";
        case LifeStatus::kDefenderUnfavorableKo:
            return "攻方有利劫";
        case LifeStatus::kDead:
            return "杀棋成功（守方净死）";
        case LifeStatus::kUnknown:
            return "未决";
        }
    }
    switch (status) {
    case LifeStatus::kUnconditionalAlive:
        return "守方净活";
    case LifeStatus::kDefenderFavorableKo:
        return "守方有利劫";
    case LifeStatus::kSeki:
        return "双活";
    case LifeStatus::kDefenderUnfavorableKo:
        return "守方不利劫";
    case LifeStatus::kDead:
        return "守方净死";
    case LifeStatus::kUnknown:
        return "未决";
    }
    return "未决";
}

RoiScoreCalculation ComputeRoiScoreLeadSolver(
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    ProblemPolarity resolved_polarity,
    std::optional<std::span<const float, kBoardIntersections>> strict_ownership_defender,
    std::optional<std::span<const float, kBoardIntersections>> lenient_ownership_defender) {
    RoiScoreCalculation out;
    if (resolved_polarity != ProblemPolarity::kLive &&
        resolved_polarity != ProblemPolarity::kKill) {
        out.missing_metric_reason = "unresolved_polarity_for_roi_score";
        return out;
    }

    const BitMask361 m_mask = SanitizeMask(roi_mask) & ~SanitizeMask(artificial_probe_moves);
    if (m_mask.empty()) {
        out.missing_metric_reason = "empty_roi_mask_for_score_lead";
        return out;
    }

    const double sign = (resolved_polarity == ProblemPolarity::kLive) ? 1.0 : -1.0;
    if (strict_ownership_defender.has_value()) {
        out.roi_score_strict_solver =
            SumMaskOwnershipSolver(m_mask, *strict_ownership_defender, sign);
    }
    if (lenient_ownership_defender.has_value()) {
        out.roi_score_lenient_solver =
            SumMaskOwnershipSolver(m_mask, *lenient_ownership_defender, sign);
    }

    if (out.roi_score_strict_solver.has_value() && out.roi_score_lenient_solver.has_value()) {
        out.roi_score_lead_solver =
            NormalizeZero(0.5 * (*out.roi_score_strict_solver + *out.roi_score_lenient_solver));
        out.missing_metric_reason = std::nullopt;
        return out;
    }

    if (!strict_ownership_defender.has_value() && !lenient_ownership_defender.has_value()) {
        out.missing_metric_reason = "missing_strict_and_lenient_ownership_tensors";
    } else if (!strict_ownership_defender.has_value()) {
        out.missing_metric_reason = "missing_strict_ownership_tensor";
    } else if (!lenient_ownership_defender.has_value()) {
        out.missing_metric_reason = "missing_lenient_ownership_tensor";
    } else if (!out.roi_score_strict_solver.has_value()) {
        out.missing_metric_reason = "non_finite_strict_roi_ownership";
    } else {
        out.missing_metric_reason = "non_finite_lenient_roi_ownership";
    }
    return out;
}

Expected<RankerResult, ErrorDetail> RankCandidates(const RankerInput& input) {
    if (input.problem == nullptr) {
        return tl::unexpected(MakeConfigError("problem", "RankerInput::problem is null."));
    }
    if (input.resolved_polarity != ProblemPolarity::kLive &&
        input.resolved_polarity != ProblemPolarity::kKill) {
        return tl::unexpected(
            MakeConfigError("resolved_polarity", "Ranker requires kLive or kKill polarity."));
    }
    const TsumegoProblem& problem = *input.problem;
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            return tl::unexpected(MakeConfigError(
                "acceptable_statuses",
                "kFindSatisfyingMove requires non-empty defined acceptable_statuses bitmask."));
        }
    }
    if (!std::isfinite(input.suboptimal_score_gap) || input.suboptimal_score_gap < 0.0) {
        return tl::unexpected(MakeConfigError(
            "suboptimal_score_gap",
            "suboptimal_score_gap must be finite and non-negative."));
    }

    const BitMask361 art_mask = SanitizeMask(input.artificial_probe_moves);
    std::array<bool, kBoardIntersections + 1U> seen_moves{};

    std::vector<NormalizedEntry> entries;
    entries.reserve(input.candidates.size());

    for (const RankerCandidateInput& cand : input.candidates) {
        const MoveOrPass mv = cand.summary.move;
        if (!mv.is_pass() && !mv.is_valid()) {
            return tl::unexpected(MakeConfigError("candidate.move", "Invalid MoveOrPass index."));
        }
        if (seen_moves[mv.index]) {
            return tl::unexpected(
                MakeConfigError("candidate.move", "Duplicate candidate passed to LexicographicRanker."));
        }
        seen_moves[mv.index] = true;
        if (!mv.is_pass() && art_mask.test(mv.index)) {
            return tl::unexpected(MakeConfigError(
                "candidate.move", "Artificial probe move cannot enter ranking ledger."));
        }

        NormalizedEntry norm;
        norm.summary = cand.summary;
        norm.summary.is_suboptimal = false;
        norm.roi_score_strict_solver = cand.roi_score_strict_solver;
        norm.roi_score_lenient_solver = cand.roi_score_lenient_solver;
        norm.missing_metric_reason = cand.missing_metric_reason;
        norm.pv_comparability = cand.pv_comparability;
        norm.short_circuited_winner = cand.short_circuited_winner;

        // Recompute lead mean if both strict & lenient finite sums were provided without summary lead.
        if (norm.roi_score_strict_solver.has_value() &&
            !std::isfinite(*norm.roi_score_strict_solver)) {
            norm.roi_score_strict_solver = std::nullopt;
        }
        if (norm.roi_score_lenient_solver.has_value() &&
            !std::isfinite(*norm.roi_score_lenient_solver)) {
            norm.roi_score_lenient_solver = std::nullopt;
        }
        if (norm.summary.roi_score_lead_solver.has_value() &&
            !std::isfinite(*norm.summary.roi_score_lead_solver)) {
            norm.summary.roi_score_lead_solver = std::nullopt;
        }
        if (!norm.summary.roi_score_lead_solver.has_value() &&
            norm.roi_score_strict_solver.has_value() &&
            norm.roi_score_lenient_solver.has_value()) {
            norm.summary.roi_score_lead_solver =
                NormalizeZero(0.5 * (*norm.roi_score_strict_solver + *norm.roi_score_lenient_solver));
        }

        norm.is_qualified = (norm.summary.status != LifeStatus::kUnknown &&
                             norm.summary.evidence_level != EvidenceLevel::kUnresolved);
        if (norm.is_qualified) {
            norm.status_rank = RankerStatusRank(
                norm.summary.status, input.resolved_polarity, problem.preference_order);
            norm.summary.satisfies_target = RankerStatusSatisfiesObjective(
                problem, input.resolved_polarity, norm.summary.status);
            norm.summary.solver_facing_label =
                RankerFormatSolverFacingLabel(norm.summary.status, input.resolved_polarity);
        } else {
            norm.summary.status = LifeStatus::kUnknown;
            norm.summary.evidence_level = EvidenceLevel::kUnresolved;
            norm.summary.satisfies_target = false;
            norm.status_rank = 0U;
            if (norm.summary.solver_facing_label.empty()) {
                norm.summary.solver_facing_label = "未决";
            }
        }
        NormalizeMissingMetricReason(norm);
        entries.push_back(std::move(norm));
    }

    // Outer unframed legal moves in U stay in `unchecked_candidates` (e.g., kOutsideRoi)
    // even when framing places artificial wall/ko-bank stones on those intersections.
    for (const MoveOrPass u : input.unchecked_candidates) {
        if (!u.is_pass() && !u.is_valid()) {
            return tl::unexpected(MakeConfigError("unchecked_candidates", "Invalid MoveOrPass."));
        }
        if (seen_moves[u.index]) {
            return tl::unexpected(MakeConfigError(
                "unchecked_candidates",
                "Duplicate or overlapping move in unchecked_candidates."));
        }
        seen_moves[u.index] = true;
    }

    RankerResult result;

    // Step 0: Partition unresolved candidates completely away from extremum ranking.
    std::vector<NormalizedEntry*> qualified;
    std::vector<NormalizedEntry*> unresolved;
    qualified.reserve(entries.size());
    unresolved.reserve(entries.size());
    for (NormalizedEntry& entry : entries) {
        if (entry.is_qualified) {
            qualified.push_back(&entry);
        } else {
            unresolved.push_back(&entry);
        }
    }

    std::sort(
        unresolved.begin(),
        unresolved.end(),
        [](const NormalizedEntry* a, const NormalizedEntry* b) {
            return a->summary.move.index < b->summary.move.index;
        });

    result.all_candidates_evaluated =
        input.root_candidates_enumerated && input.legal_root_candidate_count > 0U &&
        !qualified.empty() && unresolved.empty() && input.unchecked_candidates.empty() &&
        (qualified.size() == static_cast<std::size_t>(input.legal_root_candidate_count));

    if (qualified.empty()) {
        for (const NormalizedEntry* e : unresolved) {
            result.unresolved_moves.push_back(e->summary);
            result.candidate_records.push_back(RankedCandidateMetadata{
                .summary = e->summary,
                .roi_score_strict_solver = e->roi_score_strict_solver,
                .roi_score_lenient_solver = e->roi_score_lenient_solver,
                .missing_metric_reason = e->missing_metric_reason,
            });
        }
        return result;
    }

    // Determine which candidates qualify as goal-proving moves (`kRuleProven` only).
    uint8_t max_proven_rank = 0U;
    for (const NormalizedEntry* e : qualified) {
        if (e->summary.evidence_level == EvidenceLevel::kRuleProven) {
            max_proven_rank = std::max(max_proven_rank, e->status_rank);
        }
    }
    bool has_proving = false;
    for (NormalizedEntry* e : qualified) {
        if (e->summary.evidence_level != EvidenceLevel::kRuleProven) {
            continue;
        }
        if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
            e->is_proving = e->summary.satisfies_target;
        } else {
            e->is_proving =
                (e->status_rank == 5U) ||
                (input.all_higher_statuses_strictly_excluded &&
                 max_proven_rank > 0U && e->status_rank == max_proven_rank);
        }
        if (e->is_proving) {
            has_proving = true;
        }
    }
    result.status_goal_achieved = has_proving;

    const bool is_rule_1 =
        (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove &&
         result.status_goal_achieved);
    const bool is_rule_2 = (!is_rule_1 && problem.optimize_sente_and_score);

    for (NormalizedEntry* e : qualified) {
        e->primary = PrimaryKey{
            .is_proving_priority =
                (is_rule_1 || (result.status_goal_achieved && !problem.optimize_sente_and_score))
                    ? e->is_proving
                    : false,
            .satisfies_target =
                (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove)
                    ? e->summary.satisfies_target
                    : false,
            .status_rank = e->status_rank,
        };
    }

    if (is_rule_1) {
        if (problem.optimize_sente_and_score) {
            // S1: Rule 1 with optimize=true -> proving moves first, full group-wise tiebreak within proving moves.
            std::stable_sort(
                qualified.begin(),
                qualified.end(),
                [](const NormalizedEntry* a, const NormalizedEntry* b) {
                    return PrimaryHigher(a->primary, b->primary);
                });
            TiebreakOutcome tb;
            ApplyLexicographicTiebreak(qualified, input, tb);
            result.score_tiebreak_skipped_due_to_conflict = tb.top_score_conflict_skipped;
            result.goal_proving_move = qualified[0]->summary.move;
        } else {
            // S2a, S2b, S3: Rule 1 with optimize=false -> proving moves first, then deterministic coord asc.
            // If early short-circuit cancelled siblings, only the single proving move entered `qualified`;
            // if 2+ proving moves entered `qualified`, StatusRank desc -> coord asc stays order-invariant.
            std::sort(
                qualified.begin(),
                qualified.end(),
                [](const NormalizedEntry* a, const NormalizedEntry* b) {
                    if (PrimaryHigher(a->primary, b->primary) ||
                        PrimaryHigher(b->primary, a->primary)) {
                        return PrimaryHigher(a->primary, b->primary);
                    }
                    if (a->summary.evidence_level != b->summary.evidence_level) {
                        return static_cast<uint8_t>(a->summary.evidence_level) >
                               static_cast<uint8_t>(b->summary.evidence_level);
                    }
                    return a->summary.move.index < b->summary.move.index;
                });
            result.goal_proving_move = qualified[0]->summary.move;
        }
    } else if (is_rule_2) {
        // Rule 2 (S4, S5b, S8, S9): satisfy/StatusRank desc -> group-wise sente/score/evidence/PV/coord asc.
        std::stable_sort(
            qualified.begin(),
            qualified.end(),
            [](const NormalizedEntry* a, const NormalizedEntry* b) {
                return PrimaryHigher(a->primary, b->primary);
            });
        TiebreakOutcome tb;
        ApplyLexicographicTiebreak(qualified, input, tb);
        result.score_tiebreak_skipped_due_to_conflict = tb.top_score_conflict_skipped;

        if (result.status_goal_achieved) {
            for (const NormalizedEntry* e : qualified) {
                if (e->is_proving) {
                    result.goal_proving_move = e->summary.move;
                    break;
                }
            }
        }
    } else {
        // Rule 3a/3b/3c (S5a, S6, S7a, S7b): optimize=false, no sente/score/PV tiebreak, is_suboptimal=false.
        std::sort(
            qualified.begin(),
            qualified.end(),
            [](const NormalizedEntry* a, const NormalizedEntry* b) {
                if (PrimaryHigher(a->primary, b->primary) ||
                    PrimaryHigher(b->primary, a->primary)) {
                    return PrimaryHigher(a->primary, b->primary);
                }
                if (a->summary.evidence_level != b->summary.evidence_level) {
                    return static_cast<uint8_t>(a->summary.evidence_level) >
                           static_cast<uint8_t>(b->summary.evidence_level);
                }
                return a->summary.move.index < b->summary.move.index;
            });
        if (result.status_goal_achieved) {
            for (const NormalizedEntry* e : qualified) {
                if (e->is_proving) {
                    result.goal_proving_move = e->summary.move;
                    break;
                }
            }
        }
    }

    // Compute tiebreak_optimization_completed and root_optimality_confirmed truth table (F5 S1–S9).
    if (problem.optimize_sente_and_score) {
        const bool unique_legal_proven_best =
            (input.root_candidates_enumerated && input.legal_root_candidate_count == 1U &&
             qualified.size() == 1U && result.status_goal_achieved &&
             qualified[0]->status_rank == 5U);
        const bool all_competitors_accounted_for =
            result.all_candidates_evaluated || input.unevaluated_candidates_strictly_excluded_from_best;

        bool top_group_tiebreak_resolved = true;
        if (!unique_legal_proven_best) {
            // Re-check whether the winning primary group / top sente subgroup skipped sente or score keys.
            std::size_t pg_end = 1U;
            while (pg_end < qualified.size() &&
                   qualified[pg_end]->primary == qualified[0]->primary) {
                ++pg_end;
            }
            if (pg_end > 1U) {
                bool all_have_sente = true;
                for (std::size_t i = 0U; i < pg_end; ++i) {
                    if (!qualified[i]->summary.is_sente_solver.has_value()) {
                        all_have_sente = false;
                        break;
                    }
                }
                std::size_t sub_end = pg_end;
                if (all_have_sente) {
                    sub_end = 1U;
                    while (sub_end < pg_end &&
                           *qualified[sub_end]->summary.is_sente_solver ==
                               *qualified[0]->summary.is_sente_solver) {
                        ++sub_end;
                    }
                } else {
                    top_group_tiebreak_resolved = false;
                }

                if (top_group_tiebreak_resolved && sub_end > 1U) {
                    std::vector<NormalizedEntry*> top_sub(
                        qualified.begin(),
                        qualified.begin() + static_cast<std::ptrdiff_t>(sub_end));
                    bool all_have_lead = true;
                    for (const NormalizedEntry* e : top_sub) {
                        if (!e->summary.roi_score_lead_solver.has_value()) {
                            all_have_lead = false;
                            break;
                        }
                    }
                    const bool conflict_skip =
                        all_have_lead &&
                        SubgroupHasProbeOrderConflict(
                            top_sub, input.roi_tiebreak_conflict_policy);
                    if (!all_have_lead || conflict_skip) {
                        top_group_tiebreak_resolved = false;
                    }
                }
            }
        }

        result.tiebreak_optimization_completed =
            unique_legal_proven_best ||
            (all_competitors_accounted_for && top_group_tiebreak_resolved);
    } else {
        result.tiebreak_optimization_completed = false;
    }

    const NormalizedEntry* top = qualified[0];
    const bool top_proves_best_possible_status =
        result.status_goal_achieved &&
        (top->summary.evidence_level == EvidenceLevel::kRuleProven) &&
        ((problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove)
             ? top->summary.satisfies_target
             : true) &&
        ((top->status_rank == 5U) || input.all_higher_statuses_strictly_excluded);

    if (top_proves_best_possible_status) {
        if (!problem.optimize_sente_and_score) {
            result.root_optimality_confirmed = true;
        } else {
            // Check whether every competitor is strictly excluded by kRuleProven at a lower status rank.
            bool all_others_strictly_rule_lower = result.all_candidates_evaluated;
            for (const NormalizedEntry* e : qualified) {
                if (e == top) {
                    continue;
                }
                if (e->summary.evidence_level != EvidenceLevel::kRuleProven ||
                    e->status_rank >= top->status_rank) {
                    all_others_strictly_rule_lower = false;
                    break;
                }
            }
            result.root_optimality_confirmed =
                result.tiebreak_optimization_completed && result.all_candidates_evaluated &&
                (all_others_strictly_rule_lower || input.top_tiebreak_strictly_rule_proven);
        }
    } else {
        result.root_optimality_confirmed = false;
    }

    result.best_moves.reserve(qualified.size());
    for (const NormalizedEntry* e : qualified) {
        result.best_moves.push_back(e->summary);
        result.candidate_records.push_back(RankedCandidateMetadata{
            .summary = e->summary,
            .roi_score_strict_solver = e->roi_score_strict_solver,
            .roi_score_lenient_solver = e->roi_score_lenient_solver,
            .missing_metric_reason = e->missing_metric_reason,
        });
    }
    result.unresolved_moves.reserve(unresolved.size());
    for (const NormalizedEntry* e : unresolved) {
        result.unresolved_moves.push_back(e->summary);
        result.candidate_records.push_back(RankedCandidateMetadata{
            .summary = e->summary,
            .roi_score_strict_solver = e->roi_score_strict_solver,
            .roi_score_lenient_solver = e->roi_score_lenient_solver,
            .missing_metric_reason = e->missing_metric_reason,
        });
    }

    // Strict top-level mirroring from best_moves[0] (even when status_goal_achieved == false, e.g., S7b).
    result.best_status = result.best_moves[0].status;
    result.evidence_level = result.best_moves[0].evidence_level;
    result.is_sente_solver = result.best_moves[0].is_sente_solver;
    result.roi_score_lead_solver = result.best_moves[0].roi_score_lead_solver;

    return result;
}

} // namespace tsumego::v1
