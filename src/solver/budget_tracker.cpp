#include "solver/budget_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <tuple>
#include <utility>

namespace tsumego::v1 {
namespace {

BudgetTrackerError MakeError(
    BudgetTrackerErrorCode code,
    std::string message,
    std::optional<MoveOrPass> move = std::nullopt) {
    return BudgetTrackerError{
        .code = code,
        .message = std::move(message),
        .offending_move = move,
    };
}

constexpr std::size_t StageIndex(QueryBudgetStage stage) noexcept {
    return static_cast<std::size_t>(stage);
}

constexpr bool IsValidStage(QueryBudgetStage stage) noexcept {
    switch (stage) {
        case QueryBudgetStage::kRootBaseProbes:
        case QueryBudgetStage::kRootEqualProbe:
        case QueryBudgetStage::kFocusAndRefill:
        case QueryBudgetStage::kTier2:
        case QueryBudgetStage::kFallbackSweep:
            return true;
    }
    return false;
}

UncheckedReason UncheckedReasonFromStopReason(StopReason stop_reason) noexcept {
    switch (stop_reason) {
        case StopReason::kRuleTerminated:       return UncheckedReason::kLegalShortCircuit;
        case StopReason::kSearchConverged:      return UncheckedReason::kNotSelectedInSearch;
        case StopReason::kBudgetExhausted:      return UncheckedReason::kBudgetExhausted;
        case StopReason::kTimeout:              return UncheckedReason::kTimeout;
        case StopReason::kCancelled:            return UncheckedReason::kCancelled;
        case StopReason::kFramingUnsupported:   return UncheckedReason::kFramingUnsupported;
        case StopReason::kEngineError:          return UncheckedReason::kEngineError;
        case StopReason::kIncompleteHistory:
        case StopReason::kInvalidHistory:
        case StopReason::kAmbiguousGoal:
        case StopReason::kInvalidProblemConfig:
            return UncheckedReason::kNotSelectedInSearch;
    }
    return UncheckedReason::kNotSelectedInSearch;
}

} // namespace

QueryBudgetConfig MakeHighDanBudgetConfig(QueryBudgetConfig base) noexcept {
    base.total_query_budget = kHighDanTotalQueryBudget;
    return base;
}

Expected<void, BudgetTrackerError> ValidateQueryBudgetConfig(const QueryBudgetConfig& config) {
    if (config.total_query_budget < kMinTotalQueryBudget ||
        config.total_query_budget > kMaxTotalQueryBudget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::total_query_budget must be in [1, 64]."));
    }
    if (config.max_focus_queries > kMaxStageQueryBudget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::max_focus_queries must be in [0, 64]."));
    }
    if (config.max_tier2_queries > kMaxStageQueryBudget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::max_tier2_queries must be in [0, 64]."));
    }
    if (config.max_fallback_queries > kMaxStageQueryBudget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::max_fallback_queries must be in [0, 64]."));
    }
    if (config.min_candidate_visits < kMinCandidateVisits ||
        config.min_candidate_visits > kMaxCandidateVisits) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::min_candidate_visits must be in [1, 100000]."));
    }
    if (config.tier2_max_plies > kMaxTier2Plies) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::tier2_max_plies must be in [0, 256]."));
    }
    if (config.timeout_ms < kMinTimeoutMs || config.timeout_ms > kMaxTimeoutMs) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "QueryBudgetConfig::timeout_ms must be in [1, 3600000]."));
    }
    return {};
}

Expected<LifeStatus, BudgetTrackerError> TheoreticalBestDefinedStatus(
    ProblemPolarity resolved_polarity) noexcept {
    switch (resolved_polarity) {
        case ProblemPolarity::kLive: return LifeStatus::kUnconditionalAlive;
        case ProblemPolarity::kKill: return LifeStatus::kDead;
        case ProblemPolarity::kAuto: break;
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidPolarity,
        "TheoreticalBestDefinedStatus requires resolved polarity kLive or kKill."));
}

Expected<LifeStatus, BudgetTrackerError> TheoreticalLowestDefinedStatus(
    ProblemPolarity resolved_polarity) noexcept {
    switch (resolved_polarity) {
        case ProblemPolarity::kLive: return LifeStatus::kDead;
        case ProblemPolarity::kKill: return LifeStatus::kUnconditionalAlive;
        case ProblemPolarity::kAuto: break;
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidPolarity,
        "TheoreticalLowestDefinedStatus requires resolved polarity kLive or kKill."));
}

Expected<void, BudgetTrackerError> ValidateObjectiveSettings(
    ProblemPolarity resolved_polarity,
    QueryObjectiveMode objective_mode,
    LifeStatusMask acceptable_statuses) {
    if (resolved_polarity != ProblemPolarity::kLive &&
        resolved_polarity != ProblemPolarity::kKill) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidPolarity,
            "Objective validation requires resolved polarity kLive or kKill."));
    }
    if (objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (acceptable_statuses == 0U ||
            (acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidAcceptableStatuses,
                "kFindSatisfyingMove requires a non-empty subset of kValidDefinedStatusMask."));
        }
    }
    return {};
}

Expected<bool, BudgetTrackerError> ShouldTriggerFallbackSweep(
    ProblemPolarity resolved_polarity,
    QueryObjectiveMode objective_mode,
    LifeStatusMask acceptable_statuses,
    std::span<const MoveEvalSummary> evaluated_candidates) {
    auto valid = ValidateObjectiveSettings(resolved_polarity, objective_mode, acceptable_statuses);
    if (!valid) {
        return tl::unexpected(std::move(valid.error()));
    }

    for (const MoveEvalSummary& cand : evaluated_candidates) {
        if (cand.status == LifeStatus::kUnknown ||
            cand.evidence_level == EvidenceLevel::kUnresolved) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidCandidateSummary,
                "ShouldTriggerFallbackSweep received an unresolved or kUnknown candidate.",
                cand.move));
        }
    }

    if (objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        for (const MoveEvalSummary& cand : evaluated_candidates) {
            if ((acceptable_statuses & ToStatusBit(cand.status)) != 0U) {
                return false;
            }
        }
        return true;
    }

    if (evaluated_candidates.empty()) {
        return true;
    }

    const auto lowest = TheoreticalLowestDefinedStatus(resolved_polarity);
    if (!lowest) {
        return tl::unexpected(lowest.error());
    }
    for (const MoveEvalSummary& cand : evaluated_candidates) {
        if (cand.status != *lowest) {
            return false;
        }
    }
    return true;
}

BitMask361 ExtractArtificialProbeMoves(const FramedProbeSet& framed) noexcept {
    BitMask361 mask;
    const BitMask361 clean_roi = SanitizeMask(framed.roi.roi_mask);
    for (const FramedProbe& probe : framed.probes) {
        mask = mask |
               SanitizeMask(probe.iron_wall_footprint) |
               SanitizeMask(probe.background_anchor_footprint) |
               SanitizeMask(probe.ko_bank.occupied_points);
        for (const KoThreatSlot& slot : probe.ko_bank.slots) {
            if (slot.trigger_move.is_valid()) {
                mask.set(slot.trigger_move);
            }
            if (slot.response_move.is_valid()) {
                mask.set(slot.response_move);
            }
            if (slot.ignore_cashin_move.is_valid()) {
                mask.set(slot.ignore_cashin_move);
            }
        }
        if (probe.ko_bank.sente_dame.dame_coord.has_value() &&
            probe.ko_bank.sente_dame.dame_coord->is_valid()) {
            mask.set(*probe.ko_bank.sente_dame.dame_coord);
        }
        const BitMask361 allow_union =
            SanitizeMask(probe.allow_moves.black_coords) |
            SanitizeMask(probe.allow_moves.white_coords);
        mask = mask | (allow_union & ~clean_roi);
    }
    return SanitizeMask(mask);
}

bool CandidatePriorityHigher(
    const CandidatePriorityItem& lhs,
    const CandidatePriorityItem& rhs) noexcept {
    if (lhs.stage != rhs.stage) {
        return StageIndex(lhs.stage) < StageIndex(rhs.stage);
    }
    if (lhs.priority != rhs.priority) {
        return lhs.priority > rhs.priority;
    }
    if (lhs.focus_score != rhs.focus_score) {
        return lhs.focus_score > rhs.focus_score;
    }
    const double lhs_prior = lhs.max_base_policy_prior();
    const double rhs_prior = rhs.max_base_policy_prior();
    if (lhs_prior != rhs_prior) {
        return lhs_prior > rhs_prior;
    }
    return lhs.move.index < rhs.move.index;
}

Expected<void, BudgetTrackerError> VerifyCandidatePartitionInvariant(
    const BoardHistory& unframed_history,
    std::span<const MoveEvalSummary> best_moves,
    std::span<const MoveEvalSummary> unresolved_moves,
    std::span<const MoveOrPass> unchecked_candidates,
    const BitMask361& artificial_probe_moves,
    std::optional<bool> all_candidates_evaluated_flag) {
    if (HasOutOfRangeBits(artificial_probe_moves)) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidRoiMask,
            "artificial_probe_moves contains out-of-range bits."));
    }

    const std::vector<MoveOrPass> legal_u = unframed_history.legal_moves();
    std::array<bool, QueryBudgetTracker::kCandidateSlots> in_u{};
    for (const MoveOrPass mv : legal_u) {
        if (!mv.is_valid()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidMove,
                "unframed_history returned invalid legal move.",
                mv));
        }
        in_u[mv.index] = true;
    }

    std::array<uint8_t, QueryBudgetTracker::kCandidateSlots> seen_count{};
    auto check_move_common = [&](MoveOrPass mv,
                                 const char* bucket_name,
                                 bool reject_artificial) -> Expected<void, BudgetTrackerError> {
        if (!mv.is_valid()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kPartitionInvariantViolated,
                std::string(bucket_name) + " contains an out-of-range move.",
                mv));
        }
        if (reject_artificial && !mv.is_pass() && artificial_probe_moves.test(mv.to_coord())) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kArtificialProbeMove,
                std::string(bucket_name) + " contains an artificial probe move.",
                mv));
        }
        if (!in_u[mv.index]) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kNotInLegalRootSet,
                std::string(bucket_name) + " contains a move outside legal root set U.",
                mv));
        }
        if (seen_count[mv.index] > 0U) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kPartitionInvariantViolated,
                "Candidate move appears multiple times or across multiple partition buckets.",
                mv));
        }
        ++seen_count[mv.index];
        return {};
    };

    for (const MoveEvalSummary& cand : best_moves) {
        auto ok = check_move_common(cand.move, "best_moves", true);
        if (!ok) {
            return ok;
        }
        if (cand.status == LifeStatus::kUnknown ||
            cand.evidence_level == EvidenceLevel::kUnresolved) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidCandidateSummary,
                "best_moves cannot contain kUnknown or kUnresolved candidates.",
                cand.move));
        }
    }

    for (const MoveEvalSummary& cand : unresolved_moves) {
        auto ok = check_move_common(cand.move, "unresolved_moves", true);
        if (!ok) {
            return ok;
        }
        if (cand.status != LifeStatus::kUnknown ||
            cand.evidence_level != EvidenceLevel::kUnresolved) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidCandidateSummary,
                "unresolved_moves entries must carry kUnknown and kUnresolved.",
                cand.move));
        }
    }

    for (const MoveOrPass mv : unchecked_candidates) {
        // Outer legal moves in U remain in unchecked_candidates even if framing places walls/ko bank there.
        auto ok = check_move_common(mv, "unchecked_candidates", false);
        if (!ok) {
            return ok;
        }
    }

    for (const MoveOrPass mv : legal_u) {
        if (seen_count[mv.index] != 1U) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kPartitionInvariantViolated,
                "Legal root candidate in U is missing from the 3-way partition.",
                mv));
        }
    }

    if (all_candidates_evaluated_flag.has_value()) {
        const bool expected_all_evaluated =
            !legal_u.empty() &&
            unresolved_moves.empty() &&
            unchecked_candidates.empty() &&
            best_moves.size() == legal_u.size();
        if (*all_candidates_evaluated_flag != expected_all_evaluated) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kPartitionInvariantViolated,
                "all_candidates_evaluated flag disagrees with exact 3-way partition state."));
        }
    }

    return {};
}

QueryBudgetTracker::QueryBudgetTracker(const QueryBudgetConfig& config) noexcept
    : config_(config),
      in_root_set_(kCandidateSlots, 0U),
      buckets_(kCandidateSlots, CandidateBucket::kUnchecked),
      eval_origins_(kCandidateSlots),
      eval_summaries_(kCandidateSlots),
      unchecked_reasons_(kCandidateSlots, UncheckedReason::kInitialUnchecked),
      focus_scores_(kCandidateSlots, 0),
      strict_priors_(kCandidateSlots, 0.0),
      lenient_priors_(kCandidateSlots, 0.0) {}

Expected<QueryBudgetTracker, BudgetTrackerError> QueryBudgetTracker::create(
    const QueryBudgetConfig& config) {
    auto valid = ValidateQueryBudgetConfig(config);
    if (!valid) {
        return tl::unexpected(std::move(valid.error()));
    }
    return QueryBudgetTracker(config);
}

uint32_t QueryBudgetTracker::stage_cap(QueryBudgetStage stage) const noexcept {
    switch (stage) {
        case QueryBudgetStage::kRootBaseProbes: return kMaxBaseRootProbeQueries;
        case QueryBudgetStage::kRootEqualProbe: return kMaxEqualRootProbeQueries;
        case QueryBudgetStage::kFocusAndRefill:  return config_.max_focus_queries;
        case QueryBudgetStage::kTier2:          return config_.max_tier2_queries;
        case QueryBudgetStage::kFallbackSweep:  return config_.max_fallback_queries;
    }
    return 0U;
}

uint32_t QueryBudgetTracker::stage_used(QueryBudgetStage stage) const noexcept {
    if (!IsValidStage(stage)) {
        return 0U;
    }
    return stage_used_[StageIndex(stage)];
}

uint32_t QueryBudgetTracker::stage_remaining(QueryBudgetStage stage) const noexcept {
    const uint32_t cap = stage_cap(stage);
    const uint32_t used = stage_used(stage);
    return (used < cap) ? (cap - used) : 0U;
}

Expected<QueryReservation, BudgetTrackerError> QueryBudgetTracker::try_reserve(
    QueryBudgetStage stage,
    uint32_t elapsed_ms) {
    if (!IsValidStage(stage)) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "Invalid QueryBudgetStage."));
    }
    if (elapsed_ms >= config_.timeout_ms) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kTimeoutExceeded,
            "Wall-clock timeout reached before reserving new query."));
    }
    if (stage == QueryBudgetStage::kRootEqualProbe && !ko_flip_observed_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kPreconditionNotMet,
            "Equal ko probe reservation requires ko flip to be observed first."));
    }
    if (used_total_ >= config_.total_query_budget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kTotalQuotaExhausted,
            "Total query budget exhausted."));
    }
    const std::size_t idx = StageIndex(stage);
    if (stage_used_[idx] >= stage_cap(stage)) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kStageQuotaExhausted,
            "Stage query quota exhausted; cross-stage borrowing is forbidden."));
    }

    QueryReservation res;
    res.id = next_reservation_id_++;
    res.stage = stage;
    res.state = ReservationState::kReserved;
    res.framing_generation = framing_generation_;
    reservations_.push_back(res);
    ++stage_used_[idx];
    ++used_total_;
    return res;
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_dispatched(uint64_t reservation_id) {
    for (QueryReservation& res : reservations_) {
        if (res.id != reservation_id) {
            continue;
        }
        if (res.state != ReservationState::kReserved) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kAlreadyDispatched,
                "Reservation is not in kReserved state."));
        }
        if (res.framing_generation != framing_generation_) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kStaleFramingGeneration,
                "Cannot dispatch reservation bound to an obsolete framing generation."));
        }
        res.state = ReservationState::kDispatched;
        return {};
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidReservation,
        "Unknown reservation id."));
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_completed(uint64_t reservation_id) {
    for (QueryReservation& res : reservations_) {
        if (res.id != reservation_id) {
            continue;
        }
        if (res.state != ReservationState::kDispatched) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidReservation,
                "Only dispatched reservations can transition to kCompleted."));
        }
        if (res.framing_generation != framing_generation_) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kStaleFramingGeneration,
                "Cannot complete reservation from an obsolete framing generation."));
        }
        res.state = ReservationState::kCompleted;
        return {};
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidReservation,
        "Unknown reservation id."));
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_cancelled(uint64_t reservation_id) {
    for (QueryReservation& res : reservations_) {
        if (res.id != reservation_id) {
            continue;
        }
        if (res.state != ReservationState::kDispatched) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidReservation,
                "Only dispatched reservations can be marked cancelled; use release_undispatched before dispatch."));
        }
        // Dispatched queries never refund stage or total budget once cancelled.
        res.state = ReservationState::kCancelled;
        return {};
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidReservation,
        "Unknown reservation id."));
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::release_undispatched(uint64_t reservation_id) {
    for (QueryReservation& res : reservations_) {
        if (res.id != reservation_id) {
            continue;
        }
        if (res.state == ReservationState::kDispatched ||
            res.state == ReservationState::kCompleted ||
            res.state == ReservationState::kCancelled) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kAlreadyDispatched,
                "Cannot refund quota after query dispatch or cancellation."));
        }
        if (res.state != ReservationState::kReserved) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidReservation,
                "Reservation already released."));
        }
        const std::size_t idx = StageIndex(res.stage);
        res.state = ReservationState::kReleasedBeforeDispatch;
        if (stage_used_[idx] > 0U) {
            --stage_used_[idx];
        }
        if (used_total_ > 0U) {
            --used_total_;
        }
        return {};
    }
    return tl::unexpected(MakeError(
        BudgetTrackerErrorCode::kInvalidReservation,
        "Unknown reservation id."));
}

std::optional<QueryReservation> QueryBudgetTracker::reservation(
    uint64_t reservation_id) const noexcept {
    for (const QueryReservation& res : reservations_) {
        if (res.id == reservation_id) {
            return res;
        }
    }
    return std::nullopt;
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_ko_flip_observed(
    std::optional<uint64_t> reservation_id) {
    auto gen_ok = check_framed_probe_generation(reservation_id);
    if (!gen_ok) {
        return gen_ok;
    }
    ko_flip_observed_ = true;
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::enumerate_root_candidates(
    const BoardHistory& unframed_history,
    std::optional<BitMask361> roi_mask,
    const BitMask361& artificial_probe_moves) {
    if (entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kAlreadyEnteredMoveSelection,
            "Root legal candidates have already been enumerated."));
    }
    if (HasOutOfRangeBits(artificial_probe_moves)) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidRoiMask,
            "artificial_probe_moves contains out-of-range bits."));
    }
    if (roi_mask.has_value()) {
        if (HasOutOfRangeBits(*roi_mask) || SanitizeMask(*roi_mask).empty()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidRoiMask,
                "roi_mask must be non-empty and within 19x19 bounds."));
        }
        if (!(SanitizeMask(*roi_mask) & SanitizeMask(artificial_probe_moves)).empty()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidRoiMask,
                "roi_mask and artificial_probe_moves must be disjoint."));
        }
    }

    std::vector<MoveOrPass> moves = unframed_history.legal_moves();
    std::sort(moves.begin(), moves.end(), [](MoveOrPass a, MoveOrPass b) {
        return a.index < b.index;
    });
    moves.erase(std::unique(moves.begin(), moves.end()), moves.end());

    for (const MoveOrPass mv : moves) {
        if (!mv.is_valid()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidMove,
                "unframed_history returned invalid legal move.",
                mv));
        }
    }

    root_history_ = unframed_history;
    legal_root_moves_ = std::move(moves);
    std::fill(in_root_set_.begin(), in_root_set_.end(), 0U);
    std::fill(buckets_.begin(), buckets_.end(), CandidateBucket::kUnchecked);
    std::fill(eval_origins_.begin(), eval_origins_.end(), std::nullopt);
    std::fill(eval_summaries_.begin(), eval_summaries_.end(), std::nullopt);
    std::fill(unchecked_reasons_.begin(), unchecked_reasons_.end(), UncheckedReason::kInitialUnchecked);
    std::fill(focus_scores_.begin(), focus_scores_.end(), 0);
    std::fill(strict_priors_.begin(), strict_priors_.end(), 0.0);
    std::fill(lenient_priors_.begin(), lenient_priors_.end(), 0.0);
    queue_.clear();

    artificial_probe_moves_ = SanitizeMask(artificial_probe_moves);
    bound_framing_identity_.reset();
    ko_flip_observed_ = false;
    if (roi_mask.has_value()) {
        roi_bound_ = true;
        roi_mask_ = SanitizeMask(*roi_mask);
        framing_generation_ = 1U;
    } else {
        roi_bound_ = false;
        roi_mask_ = BitMask361{};
        framing_generation_ = 0U;
    }

    for (const MoveOrPass mv : legal_root_moves_) {
        in_root_set_[mv.index] = true;
        buckets_[mv.index] = CandidateBucket::kUnchecked;
        if (roi_bound_ && !mv.is_pass() && !roi_mask_.test(mv.to_coord())) {
            unchecked_reasons_[mv.index] = UncheckedReason::kOutsideRoi;
        } else {
            unchecked_reasons_[mv.index] = UncheckedReason::kInitialUnchecked;
        }
    }

    entered_move_selection_ = true;
    return {};
}

QueryBudgetTracker::FramingIdentity QueryBudgetTracker::CaptureFramingIdentity(
    const FramedProbeSet& framed,
    const BitMask361& clean_roi,
    const BitMask361& clean_art) {
    auto snap_board = [](const BoardState& b) -> BoardSnapshot {
        return BoardSnapshot{
            .board_size = b.board_size,
            .black_stones = SanitizeMask(b.black_stones),
            .white_stones = SanitizeMask(b.white_stones),
            .simple_ko_point = b.simple_ko_point,
        };
    };

    FramingIdentity id;
    id.roi_mask = clean_roi;
    id.artificial_probe_moves = clean_art;
    id.defender_color = framed.defender_color;
    id.attacker_color = framed.attacker_color;
    id.history_assumption = framed.history_assumption;
    id.komi_alpha = framed.effective_config.komi_alpha;
    id.ko_swing_alpha = framed.effective_config.ko_swing_alpha;
    id.sente_dame_enabled = framed.effective_config.sente_dame_enabled;
    id.allow_until_depth = framed.effective_config.allow_until_depth;

    for (std::size_t i = 0; i < 3U; ++i) {
        const FramedProbe& p = framed.probes[i];
        ProbeIdentity& out = id.probes[i];
        out.variant = p.variant;
        out.probe_id = p.probe_id;
        out.framed_board = snap_board(p.framed_board);
        if (p.framed_history_base_board.has_value()) {
            out.framed_history_base_board = snap_board(*p.framed_history_base_board);
        }
        out.pre_moves = p.pre_moves;
        out.allow_black_coords = SanitizeMask(p.allow_moves.black_coords);
        out.allow_white_coords = SanitizeMask(p.allow_moves.white_coords);
        out.allow_pass_black = p.allow_moves.allow_pass_black;
        out.allow_pass_white = p.allow_moves.allow_pass_white;
        out.allow_until_depth = p.allow_moves.allow_until_depth;
        out.sente_dame_enabled = p.sente_dame_enabled;
        out.sente_dame_coord = p.ko_bank.sente_dame.dame_coord;
        out.ko_swing_alpha = p.ko_bank.ko_swing_alpha;
        out.raw_komi = p.komi.raw_komi;
        out.rounded_komi = p.komi.rounded_komi;
        out.clamped_komi = p.komi.clamped_komi;
        out.probe_qualitative_enabled = p.komi.probe_qualitative_enabled;
    }
    return id;
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::bind_framing(
    const FramedProbeSet& framed) {
    if (HasOutOfRangeBits(framed.roi.roi_mask) || SanitizeMask(framed.roi.roi_mask).empty()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidRoiMask,
            "ROI mask must be non-empty and within 19x19 bounds."));
    }
    const BitMask361 clean_roi = SanitizeMask(framed.roi.roi_mask);
    const BitMask361 clean_art = ExtractArtificialProbeMoves(framed);
    return apply_framing_binding(
        clean_roi,
        clean_art,
        CaptureFramingIdentity(framed, clean_roi, clean_art));
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::bind_roi_and_artificial_mask(
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves) {
    return apply_framing_binding(roi_mask, artificial_probe_moves, std::nullopt);
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::apply_framing_binding(
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    std::optional<FramingIdentity> framing_identity) {
    if (!entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Root legal candidates U must be enumerated before binding ROI/framing masks."));
    }
    if (HasOutOfRangeBits(roi_mask) ||
        HasOutOfRangeBits(artificial_probe_moves) ||
        SanitizeMask(roi_mask).empty()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidRoiMask,
            "ROI mask must be non-empty and within 19x19 bounds."));
    }
    const BitMask361 clean_roi = SanitizeMask(roi_mask);
    const BitMask361 clean_art = SanitizeMask(artificial_probe_moves);
    if (!(clean_roi & clean_art).empty()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidRoiMask,
            "ROI mask and artificial_probe_moves must be disjoint."));
    }

    // Preserved independent kOriginalBoardRuleProof candidates must not collide with artificial points.
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] != CandidateBucket::kUnchecked &&
            eval_origins_[mv.index] == CandidateEvalOrigin::kOriginalBoardRuleProof &&
            !mv.is_pass() && clean_art.test(mv.to_coord())) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kArtificialProbeMove,
                "Evaluated root move conflicts with artificial_probe_moves.",
                mv));
        }
    }

    const bool same_binding =
        roi_bound_ &&
        roi_mask_ == clean_roi &&
        artificial_probe_moves_ == clean_art &&
        bound_framing_identity_ == framing_identity;
    if (same_binding) {
        return {};
    }

    const bool had_prior_binding = roi_bound_;
    roi_bound_ = true;
    roi_mask_ = clean_roi;
    artificial_probe_moves_ = clean_art;
    bound_framing_identity_ = std::move(framing_identity);
    ++framing_generation_;

    if (had_prior_binding) {
        invalidate_framed_probe_evidence();
    }

    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] != CandidateBucket::kUnchecked) {
            continue;
        }
        const bool outside_new_roi = !mv.is_pass() && !roi_mask_.test(mv.to_coord());
        if (outside_new_roi) {
            if (unchecked_reasons_[mv.index] == UncheckedReason::kInitialUnchecked) {
                unchecked_reasons_[mv.index] = UncheckedReason::kOutsideRoi;
            }
        } else if (unchecked_reasons_[mv.index] == UncheckedReason::kOutsideRoi) {
            unchecked_reasons_[mv.index] = UncheckedReason::kInitialUnchecked;
        }
    }
    prune_ineligible_queue_items();
    return {};
}

void QueryBudgetTracker::invalidate_framed_probe_evidence() {
    for (const MoveOrPass mv : legal_root_moves_) {
        const uint16_t idx = mv.index;
        if (buckets_[idx] != CandidateBucket::kUnchecked &&
            eval_origins_[idx] == CandidateEvalOrigin::kFramedProbe) {
            buckets_[idx] = CandidateBucket::kUnchecked;
            eval_origins_[idx].reset();
            eval_summaries_[idx].reset();
            unchecked_reasons_[idx] =
                (!mv.is_pass() && !roi_mask_.test(mv.to_coord()))
                    ? UncheckedReason::kOutsideRoi
                    : UncheckedReason::kInitialUnchecked;
        }
    }
    ko_flip_observed_ = false;
    std::fill(strict_priors_.begin(), strict_priors_.end(), 0.0);
    std::fill(lenient_priors_.begin(), lenient_priors_.end(), 0.0);
    for (CandidatePriorityItem& item : queue_) {
        item.strict_policy_prior = 0.0;
        item.lenient_policy_prior = 0.0;
    }
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::check_framed_probe_generation(
    std::optional<uint64_t> reservation_id,
    std::optional<MoveOrPass> move) const {
    if (reservation_id.has_value()) {
        const std::optional<QueryReservation> res = reservation(*reservation_id);
        if (!res.has_value()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidReservation,
                "Unknown reservation id for framed-probe update.",
                move));
        }
        if (res->framing_generation != framing_generation_) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kStaleFramingGeneration,
                "Reservation belongs to an obsolete framing generation.",
                move));
        }
        if (res->state != ReservationState::kDispatched &&
            res->state != ReservationState::kCompleted) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kInvalidReservation,
                "Framed-probe update requires a dispatched or completed reservation.",
                move));
        }
        return {};
    }

    for (const QueryReservation& res : reservations_) {
        if (res.framing_generation != framing_generation_ &&
            res.state != ReservationState::kReleasedBeforeDispatch) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kStaleFramingGeneration,
                "Unattributed framed-probe update rejected after prior-generation queries exist; pass explicit current-generation reservation_id.",
                move));
        }
    }
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::check_move_in_u(MoveOrPass move) const {
    if (!entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Root legal candidates U have not been enumerated yet.",
            move));
    }
    if (!move.is_valid()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidMove,
            "MoveOrPass index is out of valid range [0, 361].",
            move));
    }
    if (!move.is_pass() && artificial_probe_moves_.test(move.to_coord())) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kArtificialProbeMove,
            "Artificial probe coordinate cannot enter U or candidate sets.",
            move));
    }
    if (!in_root_set_[move.index]) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kNotInLegalRootSet,
            "Move does not belong to enumerated unframed legal root set U.",
            move));
    }
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::check_probe_eligibility(MoveOrPass move) const {
    auto in_u = check_move_in_u(move);
    if (!in_u) {
        return in_u;
    }
    if (!roi_bound_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kPreconditionNotMet,
            "ROI/framing must be bound before recording or queueing framed-probe candidates.",
            move));
    }
    if (!move.is_pass() && !roi_mask_.test(move.to_coord())) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kOutsideRoiForProbe,
            "Framed-probe move lies outside ROI (only ROI moves and pass are eligible).",
            move));
    }
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_evaluated(
    const MoveEvalSummary& summary,
    CandidateEvalOrigin origin,
    std::optional<uint64_t> reservation_id) {
    if (origin != CandidateEvalOrigin::kOriginalBoardRuleProof &&
        origin != CandidateEvalOrigin::kFramedProbe) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidEvidenceForOrigin,
            "Unknown CandidateEvalOrigin.",
            summary.move));
    }
    if (summary.status == LifeStatus::kUnknown ||
        summary.evidence_level == EvidenceLevel::kUnresolved) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidCandidateSummary,
            "Evaluated candidate summary cannot carry kUnknown or kUnresolved.",
            summary.move));
    }
    if (origin == CandidateEvalOrigin::kOriginalBoardRuleProof &&
        summary.evidence_level != EvidenceLevel::kRuleProven) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidEvidenceForOrigin,
            "Original-board rule proof origin requires EvidenceLevel::kRuleProven.",
            summary.move));
    }
    if (origin == CandidateEvalOrigin::kFramedProbe &&
        summary.evidence_level != EvidenceLevel::kEngineEstimated) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidEvidenceForOrigin,
            "Framed probe origin requires EvidenceLevel::kEngineEstimated.",
            summary.move));
    }

    auto valid_u = (origin == CandidateEvalOrigin::kFramedProbe)
                       ? check_probe_eligibility(summary.move)
                       : check_move_in_u(summary.move);
    if (!valid_u) {
        return valid_u;
    }
    if (origin == CandidateEvalOrigin::kFramedProbe) {
        auto gen_ok = check_framed_probe_generation(reservation_id, summary.move);
        if (!gen_ok) {
            return gen_ok;
        }
    }

    const uint16_t idx = summary.move.index;
    // Never downgrade an already verified unframed kRuleProven candidate via probe estimate.
    if (buckets_[idx] == CandidateBucket::kEvaluated &&
        eval_summaries_[idx].has_value() &&
        eval_summaries_[idx]->evidence_level == EvidenceLevel::kRuleProven &&
        summary.evidence_level != EvidenceLevel::kRuleProven) {
        remove_from_queue(summary.move);
        return {};
    }

    buckets_[idx] = CandidateBucket::kEvaluated;
    eval_origins_[idx] = origin;
    eval_summaries_[idx] = summary;
    remove_from_queue(summary.move);
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::mark_unresolved(
    const MoveEvalSummary& summary,
    CandidateEvalOrigin origin,
    std::optional<uint64_t> reservation_id) {
    if (origin != CandidateEvalOrigin::kOriginalBoardRuleProof &&
        origin != CandidateEvalOrigin::kFramedProbe) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidEvidenceForOrigin,
            "Unknown CandidateEvalOrigin.",
            summary.move));
    }
    auto valid_u = (origin == CandidateEvalOrigin::kFramedProbe)
                       ? check_probe_eligibility(summary.move)
                       : check_move_in_u(summary.move);
    if (!valid_u) {
        return valid_u;
    }
    if (summary.status != LifeStatus::kUnknown ||
        summary.evidence_level != EvidenceLevel::kUnresolved) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidCandidateSummary,
            "Unresolved candidate summary must have kUnknown and kUnresolved.",
            summary.move));
    }
    if (origin == CandidateEvalOrigin::kFramedProbe) {
        auto gen_ok = check_framed_probe_generation(reservation_id, summary.move);
        if (!gen_ok) {
            return gen_ok;
        }
    }

    const uint16_t idx = summary.move.index;
    // Never overwrite an independently proven unframed root move with an unresolved engine error.
    if (buckets_[idx] == CandidateBucket::kEvaluated &&
        eval_summaries_[idx].has_value() &&
        eval_summaries_[idx]->evidence_level == EvidenceLevel::kRuleProven) {
        remove_from_queue(summary.move);
        return {};
    }

    buckets_[idx] = CandidateBucket::kUnresolved;
    eval_origins_[idx] = origin;
    eval_summaries_[idx] = summary;
    remove_from_queue(summary.move);
    return {};
}

void QueryBudgetTracker::void_engine_estimates_on_engine_error() {
    for (const MoveOrPass mv : legal_root_moves_) {
        const uint16_t idx = mv.index;
        if (buckets_[idx] != CandidateBucket::kEvaluated || !eval_summaries_[idx].has_value()) {
            continue;
        }
        if (eval_summaries_[idx]->evidence_level == EvidenceLevel::kRuleProven) {
            continue;
        }
        MoveEvalSummary demoted;
        demoted.move = mv;
        demoted.status = LifeStatus::kUnknown;
        demoted.evidence_level = EvidenceLevel::kUnresolved;
        demoted.satisfies_target = false;
        buckets_[idx] = CandidateBucket::kUnresolved;
        eval_summaries_[idx] = std::move(demoted);
    }
    queue_.clear();
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::set_unchecked_reason(
    MoveOrPass move,
    UncheckedReason reason) {
    if (!entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Root legal candidates U have not been enumerated yet.",
            move));
    }
    if (!move.is_valid()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidMove,
            "MoveOrPass index is out of valid range [0, 361].",
            move));
    }
    if (!in_root_set_[move.index]) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kNotInLegalRootSet,
            "Move does not belong to enumerated unframed legal root set U.",
            move));
    }
    if (buckets_[move.index] == CandidateBucket::kUnchecked) {
        unchecked_reasons_[move.index] = reason;
    }
    return {};
}

void QueryBudgetTracker::finalize_unchecked_reasons(StopReason stop_reason) noexcept {
    const UncheckedReason terminal = UncheckedReasonFromStopReason(stop_reason);
    for (const MoveOrPass mv : legal_root_moves_) {
        const uint16_t idx = mv.index;
        if (buckets_[idx] == CandidateBucket::kUnchecked &&
            unchecked_reasons_[idx] == UncheckedReason::kInitialUnchecked) {
            unchecked_reasons_[idx] = terminal;
        }
    }
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::register_focus_candidates(
    std::span<const FocusMoveCandidate> focus_candidates) {
    if (!entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Root legal candidates U must be enumerated before registering focus candidates."));
    }
    for (const FocusMoveCandidate& fc : focus_candidates) {
        auto in_u = check_move_in_u(fc.move);
        if (!in_u) {
            return in_u;
        }
    }
    for (const FocusMoveCandidate& fc : focus_candidates) {
        focus_scores_[fc.move.index] = fc.score;
        sync_queue_metadata_for(fc.move.index);
    }
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::record_base_probe_prior(
    MoveOrPass move,
    ProbeVariant base_probe,
    double policy_prior,
    std::optional<uint64_t> reservation_id) {
    if (base_probe != ProbeVariant::kStrict && base_probe != ProbeVariant::kLenient) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "Base probe prior only accepts ProbeVariant::kStrict or ProbeVariant::kLenient.",
            move));
    }
    if (!std::isfinite(policy_prior) || policy_prior < 0.0) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "policy_prior must be finite and non-negative.",
            move));
    }
    auto eligible = check_probe_eligibility(move);
    if (!eligible) {
        return eligible;
    }
    auto gen_ok = check_framed_probe_generation(reservation_id, move);
    if (!gen_ok) {
        return gen_ok;
    }

    if (base_probe == ProbeVariant::kStrict) {
        strict_priors_[move.index] = policy_prior;
    } else {
        lenient_priors_[move.index] = policy_prior;
    }
    sync_queue_metadata_for(move.index);
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::enqueue_candidate(
    QueryBudgetStage stage,
    MoveOrPass move,
    uint8_t priority) {
    if (!IsValidStage(stage)) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kInvalidConfig,
            "Invalid QueryBudgetStage for priority queue.",
            move));
    }
    auto eligible = check_probe_eligibility(move);
    if (!eligible) {
        return eligible;
    }

    const uint16_t idx = move.index;
    for (CandidatePriorityItem& existing : queue_) {
        if (existing.stage == stage && existing.move == move) {
            existing.priority = std::max(existing.priority, priority);
            existing.focus_score = focus_scores_[idx];
            existing.strict_policy_prior = strict_priors_[idx];
            existing.lenient_policy_prior = lenient_priors_[idx];
            return {};
        }
    }

    CandidatePriorityItem item;
    item.move = move;
    item.stage = stage;
    item.priority = priority;
    item.focus_score = focus_scores_[idx];
    item.strict_policy_prior = strict_priors_[idx];
    item.lenient_policy_prior = lenient_priors_[idx];
    queue_.push_back(item);
    return {};
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::populate_fallback_queue(uint8_t priority) {
    if (!entered_move_selection_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Root legal candidates U must be enumerated before populating fallback queue."));
    }
    if (!roi_bound_) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kPreconditionNotMet,
            "ROI/framing must be bound before populating fallback queue."));
    }
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] == CandidateBucket::kEvaluated) {
            continue;
        }
        if (!mv.is_pass() && artificial_probe_moves_.test(mv.to_coord())) {
            continue;
        }
        if (roi_bound_ && !mv.is_pass() && !roi_mask_.test(mv.to_coord())) {
            continue;
        }
        auto enq = enqueue_candidate(QueryBudgetStage::kFallbackSweep, mv, priority);
        if (!enq) {
            return enq;
        }
    }
    return {};
}

std::optional<CandidatePriorityItem> QueryBudgetTracker::peek_next(
    std::optional<QueryBudgetStage> stage) const noexcept {
    const CandidatePriorityItem* best = nullptr;
    for (const CandidatePriorityItem& item : queue_) {
        if (stage.has_value() && item.stage != *stage) {
            continue;
        }
        if (best == nullptr || CandidatePriorityHigher(item, *best)) {
            best = &item;
        }
    }
    if (best == nullptr) {
        return std::nullopt;
    }
    return *best;
}

std::optional<CandidatePriorityItem> QueryBudgetTracker::pop_next(
    std::optional<QueryBudgetStage> stage) {
    std::optional<std::size_t> best_idx;
    for (std::size_t i = 0; i < queue_.size(); ++i) {
        if (stage.has_value() && queue_[i].stage != *stage) {
            continue;
        }
        if (!best_idx.has_value() || CandidatePriorityHigher(queue_[i], queue_[*best_idx])) {
            best_idx = i;
        }
    }
    if (!best_idx.has_value()) {
        return std::nullopt;
    }
    CandidatePriorityItem chosen = queue_[*best_idx];
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(*best_idx));
    return chosen;
}

void QueryBudgetTracker::remove_from_queue(
    MoveOrPass move,
    std::optional<QueryBudgetStage> stage) {
    std::erase_if(queue_, [&](const CandidatePriorityItem& item) {
        return item.move == move && (!stage.has_value() || item.stage == *stage);
    });
}

std::size_t QueryBudgetTracker::queued_count(
    std::optional<QueryBudgetStage> stage) const noexcept {
    if (!stage.has_value()) {
        return queue_.size();
    }
    std::size_t count = 0;
    for (const CandidatePriorityItem& item : queue_) {
        if (item.stage == *stage) {
            ++count;
        }
    }
    return count;
}

Expected<bool, BudgetTrackerError> QueryBudgetTracker::should_trigger_fallback_sweep(
    ProblemPolarity resolved_polarity,
    QueryObjectiveMode objective_mode,
    LifeStatusMask acceptable_statuses) const {
    const std::vector<MoveEvalSummary> evals = evaluated_candidates();
    return ShouldTriggerFallbackSweep(
        resolved_polarity, objective_mode, acceptable_statuses, evals);
}

bool QueryBudgetTracker::is_legal_root_move(MoveOrPass move) const noexcept {
    return entered_move_selection_ && move.is_valid() && in_root_set_[move.index];
}

std::optional<CandidateBucket> QueryBudgetTracker::candidate_bucket(
    MoveOrPass move) const noexcept {
    if (!is_legal_root_move(move)) {
        return std::nullopt;
    }
    return buckets_[move.index];
}

std::vector<MoveEvalSummary> QueryBudgetTracker::evaluated_candidates() const {
    std::vector<MoveEvalSummary> out;
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] == CandidateBucket::kEvaluated &&
            eval_summaries_[mv.index].has_value()) {
            out.push_back(*eval_summaries_[mv.index]);
        }
    }
    return out;
}

std::vector<MoveEvalSummary> QueryBudgetTracker::unresolved_candidates() const {
    std::vector<MoveEvalSummary> out;
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] == CandidateBucket::kUnresolved &&
            eval_summaries_[mv.index].has_value()) {
            out.push_back(*eval_summaries_[mv.index]);
        }
    }
    return out;
}

std::vector<MoveOrPass> QueryBudgetTracker::unchecked_candidates() const {
    std::vector<MoveOrPass> out;
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] == CandidateBucket::kUnchecked) {
            out.push_back(mv);
        }
    }
    return out;
}

std::vector<UncheckedCandidateEntry> QueryBudgetTracker::unchecked_entries() const {
    std::vector<UncheckedCandidateEntry> out;
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] == CandidateBucket::kUnchecked) {
            out.push_back(UncheckedCandidateEntry{
                .move = mv,
                .reason = unchecked_reasons_[mv.index],
            });
        }
    }
    return out;
}

bool QueryBudgetTracker::all_candidates_evaluated() const noexcept {
    if (!entered_move_selection_ || legal_root_moves_.empty()) {
        return false;
    }
    for (const MoveOrPass mv : legal_root_moves_) {
        if (buckets_[mv.index] != CandidateBucket::kEvaluated) {
            return false;
        }
    }
    return true;
}

BudgetUsageStats QueryBudgetTracker::export_budget_stats(uint32_t total_wall_ms) const {
    BudgetUsageStats stats;
    stats.root_probe_queries =
        stage_used(QueryBudgetStage::kRootBaseProbes) +
        stage_used(QueryBudgetStage::kRootEqualProbe);
    stats.focus_and_refill_queries = stage_used(QueryBudgetStage::kFocusAndRefill);
    stats.tier2_queries = stage_used(QueryBudgetStage::kTier2);
    stats.fallback_queries = stage_used(QueryBudgetStage::kFallbackSweep);
    stats.total_wall_ms = total_wall_ms;
    stats.unchecked_candidates = unchecked_candidates();
    return stats;
}

Expected<void, BudgetTrackerError> QueryBudgetTracker::verify_invariants() const {
    auto cfg_ok = ValidateQueryBudgetConfig(config_);
    if (!cfg_ok) {
        return cfg_ok;
    }
    const uint32_t stage_sum =
        stage_used(QueryBudgetStage::kRootBaseProbes) +
        stage_used(QueryBudgetStage::kRootEqualProbe) +
        stage_used(QueryBudgetStage::kFocusAndRefill) +
        stage_used(QueryBudgetStage::kTier2) +
        stage_used(QueryBudgetStage::kFallbackSweep);
    if (stage_sum != used_total_ || used_total_ > config_.total_query_budget) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kPartitionInvariantViolated,
            "Budget ledger sum mismatch or exceeded total_query_budget."));
    }
    for (const QueryBudgetStage st : {
             QueryBudgetStage::kRootBaseProbes,
             QueryBudgetStage::kRootEqualProbe,
             QueryBudgetStage::kFocusAndRefill,
             QueryBudgetStage::kTier2,
             QueryBudgetStage::kFallbackSweep}) {
        if (stage_used(st) > stage_cap(st)) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kStageQuotaExhausted,
                "Stage query counter exceeded stage cap."));
        }
    }

    if (!entered_move_selection_) {
        if (all_candidates_evaluated()) {
            return tl::unexpected(MakeError(
                BudgetTrackerErrorCode::kPartitionInvariantViolated,
                "all_candidates_evaluated must be false before move selection."));
        }
        return {};
    }

    if (!root_history_.has_value()) {
        return tl::unexpected(MakeError(
            BudgetTrackerErrorCode::kMoveSelectionNotEntered,
            "Missing root_history_ after move selection entered."));
    }

    const std::vector<MoveEvalSummary> best = evaluated_candidates();
    const std::vector<MoveEvalSummary> unresolved = unresolved_candidates();
    const std::vector<MoveOrPass> unchecked = unchecked_candidates();
    return VerifyCandidatePartitionInvariant(
        *root_history_,
        best,
        unresolved,
        unchecked,
        artificial_probe_moves_,
        all_candidates_evaluated());
}

void QueryBudgetTracker::sync_queue_metadata_for(uint16_t idx) {
    for (CandidatePriorityItem& item : queue_) {
        if (item.move.index == idx) {
            item.focus_score = focus_scores_[idx];
            item.strict_policy_prior = strict_priors_[idx];
            item.lenient_policy_prior = lenient_priors_[idx];
        }
    }
}

void QueryBudgetTracker::prune_ineligible_queue_items() {
    std::erase_if(queue_, [&](const CandidatePriorityItem& item) {
        return !check_probe_eligibility(item.move).has_value();
    });
}

} // namespace tsumego::v1
