#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/board_history.hpp"
#include "framing/tsumego_framer.hpp"
#include "topology/focus_scanner.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

inline constexpr uint32_t kDefaultTotalQueryBudget = 32U;
inline constexpr uint32_t kHighDanTotalQueryBudget = 64U;
inline constexpr uint32_t kMinTotalQueryBudget = 1U;
inline constexpr uint32_t kMaxTotalQueryBudget = 64U;
inline constexpr uint32_t kMaxStageQueryBudget = 64U;
inline constexpr uint32_t kMinCandidateVisits = 1U;
inline constexpr uint32_t kMaxCandidateVisits = 100000U;
inline constexpr uint32_t kMaxTier2Plies = 256U;
inline constexpr uint32_t kMinTimeoutMs = 1U;
inline constexpr uint32_t kMaxTimeoutMs = 3600000U;
inline constexpr uint32_t kMaxBaseRootProbeQueries = 2U;
inline constexpr uint32_t kMaxEqualRootProbeQueries = 1U;

enum class QueryBudgetStage : uint8_t {
    kRootBaseProbes = 0,
    kRootEqualProbe = 1,
    kFocusAndRefill = 2,
    kTier2          = 3,
    kFallbackSweep  = 4,
};

enum class BudgetTrackerErrorCode : uint8_t {
    kInvalidConfig              = 1,
    kTotalQuotaExhausted        = 2,
    kStageQuotaExhausted        = 3,
    kTimeoutExceeded            = 4,
    kPreconditionNotMet         = 5,
    kInvalidReservation         = 6,
    kAlreadyDispatched          = 7,
    kMoveSelectionNotEntered    = 8,
    kAlreadyEnteredMoveSelection = 9,
    kInvalidMove                = 10,
    kNotInLegalRootSet          = 11,
    kArtificialProbeMove        = 12,
    kOutsideRoiForProbe         = 13,
    kInvalidEvidenceForOrigin   = 14,
    kInvalidCandidateSummary    = 15,
    kInvalidPolarity            = 16,
    kInvalidAcceptableStatuses  = 17,
    kPartitionInvariantViolated = 18,
    kInvalidRoiMask             = 19,
    kStaleFramingGeneration     = 20,
};

struct BudgetTrackerError {
    BudgetTrackerErrorCode code = BudgetTrackerErrorCode::kInvalidConfig;
    std::string message;
    std::optional<MoveOrPass> offending_move;
};

enum class ReservationState : uint8_t {
    kReserved              = 0,
    kDispatched            = 1,
    kCompleted             = 2,
    kCancelled             = 3,
    kReleasedBeforeDispatch = 4,
};

struct QueryReservation {
    uint64_t id = 0;
    QueryBudgetStage stage = QueryBudgetStage::kRootBaseProbes;
    ReservationState state = ReservationState::kReserved;
    uint64_t framing_generation = 0;
};

enum class CandidateBucket : uint8_t {
    kUnchecked  = 0,
    kEvaluated  = 1,
    kUnresolved = 2,
};

enum class CandidateEvalOrigin : uint8_t {
    kOriginalBoardRuleProof = 0,
    kFramedProbe            = 1,
};

enum class UncheckedReason : uint8_t {
    kInitialUnchecked    = 0,
    kOutsideRoi          = 1,
    kNotSelectedInSearch = 2,
    kBudgetExhausted     = 3,
    kTimeout             = 4,
    kLegalShortCircuit   = 5,
    kCancelled           = 6,
    kEngineError         = 7,
    kFramingUnsupported  = 8,
};

struct UncheckedCandidateEntry {
    MoveOrPass move;
    UncheckedReason reason = UncheckedReason::kInitialUnchecked;
};

struct CandidatePriorityItem {
    MoveOrPass move;
    QueryBudgetStage stage = QueryBudgetStage::kFocusAndRefill;
    uint8_t priority = 0;
    int32_t focus_score = 0;
    double strict_policy_prior = 0.0;
    double lenient_policy_prior = 0.0;

    [[nodiscard]] double max_base_policy_prior() const noexcept {
        return (strict_policy_prior >= lenient_policy_prior)
                   ? strict_policy_prior
                   : lenient_policy_prior;
    }
};

/// Returns a copy of `base` with `total_query_budget` set to `kHighDanTotalQueryBudget` (64).
[[nodiscard]] QueryBudgetConfig MakeHighDanBudgetConfig(
    QueryBudgetConfig base = QueryBudgetConfig{}) noexcept;

/// Validates `QueryBudgetConfig` field ranges before solver execution.
[[nodiscard]] Expected<void, BudgetTrackerError> ValidateQueryBudgetConfig(
    const QueryBudgetConfig& config);

/// Returns the theoretical highest defined `LifeStatus` for a resolved polarity (`kLive`/`kKill`).
[[nodiscard]] Expected<LifeStatus, BudgetTrackerError> TheoreticalBestDefinedStatus(
    ProblemPolarity resolved_polarity) noexcept;

/// Returns the theoretical lowest defined `LifeStatus` for a resolved polarity (`kLive`/`kKill`).
[[nodiscard]] Expected<LifeStatus, BudgetTrackerError> TheoreticalLowestDefinedStatus(
    ProblemPolarity resolved_polarity) noexcept;

/// Validates `(resolved_polarity, objective_mode, acceptable_statuses)`.
[[nodiscard]] Expected<void, BudgetTrackerError> ValidateObjectiveSettings(
    ProblemPolarity resolved_polarity,
    QueryObjectiveMode objective_mode,
    LifeStatusMask acceptable_statuses);

/// Determines whether fallback sweep should trigger given the currently evaluated candidates:
/// - `kFindSatisfyingMove`: true iff zero evaluated candidates satisfy `acceptable_statuses`;
/// - `kFindBestStatus`: true iff no evaluated candidates exist OR every evaluated candidate equals
///   the theoretical lowest defined status for `resolved_polarity`.
[[nodiscard]] Expected<bool, BudgetTrackerError> ShouldTriggerFallbackSweep(
    ProblemPolarity resolved_polarity,
    QueryObjectiveMode objective_mode,
    LifeStatusMask acceptable_statuses,
    std::span<const MoveEvalSummary> evaluated_candidates);

/// Collects all artificial coordinates introduced by framing across the 3-state probes
/// (iron walls, background anchors, ko threat bank points, active sente dame, and outside-ROI allowMoves).
[[nodiscard]] BitMask361 ExtractArtificialProbeMoves(const FramedProbeSet& framed) noexcept;

/// Deterministic total order for candidate priority items:
/// stage order -> `priority` desc -> `focus_score` desc -> `max_base_policy_prior()` desc -> `move.index` asc.
[[nodiscard]] bool CandidatePriorityHigher(
    const CandidatePriorityItem& lhs,
    const CandidatePriorityItem& rhs) noexcept;

/// Independently verifies the 3-set root candidate partition invariant:
/// `best_moves ∪ unresolved_moves ∪ unchecked_candidates == U` (pairwise disjoint, zero duplicates,
/// zero artificial coordinates, and consistent `all_candidates_evaluated` flag when supplied).
[[nodiscard]] Expected<void, BudgetTrackerError> VerifyCandidatePartitionInvariant(
    const BoardHistory& unframed_history,
    std::span<const MoveEvalSummary> best_moves,
    std::span<const MoveEvalSummary> unresolved_moves,
    std::span<const MoveOrPass> unchecked_candidates,
    const BitMask361& artificial_probe_moves = BitMask361{},
    std::optional<bool> all_candidates_evaluated_flag = std::nullopt);

/// Unified query budget ledger, global legal root move partition (`U`), and deterministic priority queue.
class QueryBudgetTracker {
public:
    static constexpr std::size_t kCandidateSlots = kBoardIntersections + 1U;

    [[nodiscard]] static Expected<QueryBudgetTracker, BudgetTrackerError> create(
        const QueryBudgetConfig& config = QueryBudgetConfig{});

    [[nodiscard]] const QueryBudgetConfig& config() const noexcept { return config_; }

    // -------- Quota Ledger & Dual Reservation --------

    [[nodiscard]] Expected<QueryReservation, BudgetTrackerError> try_reserve(
        QueryBudgetStage stage,
        uint32_t elapsed_ms = 0);

    [[nodiscard]] Expected<void, BudgetTrackerError> mark_dispatched(uint64_t reservation_id);
    [[nodiscard]] Expected<void, BudgetTrackerError> mark_completed(uint64_t reservation_id);
    [[nodiscard]] Expected<void, BudgetTrackerError> mark_cancelled(uint64_t reservation_id);
    [[nodiscard]] Expected<void, BudgetTrackerError> release_undispatched(uint64_t reservation_id);

    [[nodiscard]] std::optional<QueryReservation> reservation(uint64_t reservation_id) const noexcept;

    [[nodiscard]] Expected<void, BudgetTrackerError> mark_ko_flip_observed(
        std::optional<uint64_t> reservation_id = std::nullopt);
    [[nodiscard]] bool ko_flip_observed() const noexcept { return ko_flip_observed_; }
    [[nodiscard]] uint64_t framing_generation() const noexcept { return framing_generation_; }

    [[nodiscard]] uint32_t used_total() const noexcept { return used_total_; }
    [[nodiscard]] uint32_t remaining_total() const noexcept {
        return (used_total_ < config_.total_query_budget)
                   ? (config_.total_query_budget - used_total_)
                   : 0U;
    }
    [[nodiscard]] uint32_t stage_cap(QueryBudgetStage stage) const noexcept;
    [[nodiscard]] uint32_t stage_used(QueryBudgetStage stage) const noexcept;
    [[nodiscard]] uint32_t stage_remaining(QueryBudgetStage stage) const noexcept;

    // -------- Global Legal Root Set U & 3-Way Partition --------

    [[nodiscard]] bool entered_move_selection() const noexcept { return entered_move_selection_; }

    [[nodiscard]] Expected<void, BudgetTrackerError> enumerate_root_candidates(
        const BoardHistory& unframed_history,
        std::optional<BitMask361> roi_mask = std::nullopt,
        const BitMask361& artificial_probe_moves = BitMask361{});

    [[nodiscard]] Expected<void, BudgetTrackerError> bind_framing(
        const FramedProbeSet& framed);

    [[nodiscard]] Expected<void, BudgetTrackerError> bind_roi_and_artificial_mask(
        const BitMask361& roi_mask,
        const BitMask361& artificial_probe_moves = BitMask361{});

    [[nodiscard]] Expected<void, BudgetTrackerError> mark_evaluated(
        const MoveEvalSummary& summary,
        CandidateEvalOrigin origin,
        std::optional<uint64_t> reservation_id = std::nullopt);

    [[nodiscard]] Expected<void, BudgetTrackerError> mark_unresolved(
        const MoveEvalSummary& summary,
        CandidateEvalOrigin origin,
        std::optional<uint64_t> reservation_id = std::nullopt);

    /// On fatal engine error, demotes all `kEngineEstimated` candidates from `best_moves` into
    /// `unresolved_moves` while preserving independently verified `kRuleProven` candidates and `unchecked`.
    void void_engine_estimates_on_engine_error();

    [[nodiscard]] Expected<void, BudgetTrackerError> set_unchecked_reason(
        MoveOrPass move,
        UncheckedReason reason);

    void finalize_unchecked_reasons(StopReason stop_reason) noexcept;

    // -------- Priority Queue (focus_score -> max_base_prior -> canonical index) --------

    [[nodiscard]] Expected<void, BudgetTrackerError> register_focus_candidates(
        std::span<const FocusMoveCandidate> focus_candidates);

    [[nodiscard]] Expected<void, BudgetTrackerError> record_base_probe_prior(
        MoveOrPass move,
        ProbeVariant base_probe,
        double policy_prior,
        std::optional<uint64_t> reservation_id = std::nullopt);

    [[nodiscard]] Expected<void, BudgetTrackerError> enqueue_candidate(
        QueryBudgetStage stage,
        MoveOrPass move,
        uint8_t priority = 0);

    [[nodiscard]] Expected<void, BudgetTrackerError> populate_fallback_queue(
        uint8_t priority = 0);

    [[nodiscard]] std::optional<CandidatePriorityItem> peek_next(
        std::optional<QueryBudgetStage> stage = std::nullopt) const noexcept;

    [[nodiscard]] std::optional<CandidatePriorityItem> pop_next(
        std::optional<QueryBudgetStage> stage = std::nullopt);

    void remove_from_queue(
        MoveOrPass move,
        std::optional<QueryBudgetStage> stage = std::nullopt);

    [[nodiscard]] std::size_t queued_count(
        std::optional<QueryBudgetStage> stage = std::nullopt) const noexcept;

    // -------- Inspection, Fallback Check & Invariants --------

    [[nodiscard]] Expected<bool, BudgetTrackerError> should_trigger_fallback_sweep(
        ProblemPolarity resolved_polarity,
        QueryObjectiveMode objective_mode,
        LifeStatusMask acceptable_statuses) const;

    [[nodiscard]] const std::vector<MoveOrPass>& legal_root_moves() const noexcept {
        return legal_root_moves_;
    }
    [[nodiscard]] bool is_legal_root_move(MoveOrPass move) const noexcept;
    [[nodiscard]] std::optional<CandidateBucket> candidate_bucket(MoveOrPass move) const noexcept;

    [[nodiscard]] std::vector<MoveEvalSummary> evaluated_candidates() const;
    [[nodiscard]] std::vector<MoveEvalSummary> unresolved_candidates() const;
    [[nodiscard]] std::vector<MoveOrPass> unchecked_candidates() const;
    [[nodiscard]] std::vector<UncheckedCandidateEntry> unchecked_entries() const;

    [[nodiscard]] bool all_candidates_evaluated() const noexcept;
    [[nodiscard]] BudgetUsageStats export_budget_stats(uint32_t total_wall_ms = 0) const;

    [[nodiscard]] Expected<void, BudgetTrackerError> verify_invariants() const;

private:
    struct BoardSnapshot {
        uint8_t board_size = kDefaultBoardSize;
        BitMask361 black_stones;
        BitMask361 white_stones;
        std::optional<Coord> simple_ko_point;

        bool operator==(const BoardSnapshot&) const = default;
    };

    struct ProbeIdentity {
        ProbeVariant variant = ProbeVariant::kStrict;
        std::string probe_id;
        BoardSnapshot framed_board;
        std::optional<BoardSnapshot> framed_history_base_board;
        std::vector<ColoredMove> pre_moves;
        BitMask361 allow_black_coords;
        BitMask361 allow_white_coords;
        bool allow_pass_black = true;
        bool allow_pass_white = true;
        uint32_t allow_until_depth = 0;
        bool sente_dame_enabled = false;
        std::optional<Coord> sente_dame_coord;
        double ko_swing_alpha = 0.0;
        double raw_komi = 0.0;
        double rounded_komi = 0.0;
        double clamped_komi = 0.0;
        bool probe_qualitative_enabled = true;

        bool operator==(const ProbeIdentity&) const = default;
    };

    struct FramingIdentity {
        BitMask361 roi_mask;
        BitMask361 artificial_probe_moves;
        Color defender_color = Color::kBlack;
        Color attacker_color = Color::kWhite;
        HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
        double komi_alpha = 0.0;
        double ko_swing_alpha = 0.0;
        bool sente_dame_enabled = false;
        uint32_t allow_until_depth = 0;
        std::array<ProbeIdentity, 3> probes{};

        bool operator==(const FramingIdentity&) const = default;
    };

    explicit QueryBudgetTracker(const QueryBudgetConfig& config) noexcept;

    [[nodiscard]] static FramingIdentity CaptureFramingIdentity(
        const FramedProbeSet& framed,
        const BitMask361& clean_roi,
        const BitMask361& clean_art);
    [[nodiscard]] Expected<void, BudgetTrackerError> apply_framing_binding(
        const BitMask361& roi_mask,
        const BitMask361& artificial_probe_moves,
        std::optional<FramingIdentity> framing_identity);
    [[nodiscard]] Expected<void, BudgetTrackerError> check_framed_probe_generation(
        std::optional<uint64_t> reservation_id,
        std::optional<MoveOrPass> move = std::nullopt) const;
    [[nodiscard]] Expected<void, BudgetTrackerError> check_probe_eligibility(MoveOrPass move) const;
    [[nodiscard]] Expected<void, BudgetTrackerError> check_move_in_u(MoveOrPass move) const;
    void invalidate_framed_probe_evidence();
    void sync_queue_metadata_for(uint16_t idx);
    void prune_ineligible_queue_items();

    QueryBudgetConfig config_{};
    std::array<uint32_t, 5> stage_used_{};
    uint32_t used_total_ = 0;
    bool ko_flip_observed_ = false;
    uint64_t framing_generation_ = 0;
    uint64_t next_reservation_id_ = 1;
    std::vector<QueryReservation> reservations_;

    bool entered_move_selection_ = false;
    std::optional<BoardHistory> root_history_;
    std::vector<MoveOrPass> legal_root_moves_;
    std::array<bool, kCandidateSlots> in_root_set_{};

    bool roi_bound_ = false;
    BitMask361 roi_mask_;
    BitMask361 artificial_probe_moves_;
    std::optional<FramingIdentity> bound_framing_identity_;

    std::array<CandidateBucket, kCandidateSlots> buckets_{};
    std::array<std::optional<CandidateEvalOrigin>, kCandidateSlots> eval_origins_{};
    std::array<std::optional<MoveEvalSummary>, kCandidateSlots> eval_summaries_;
    std::array<UncheckedReason, kCandidateSlots> unchecked_reasons_{};
    std::array<int32_t, kCandidateSlots> focus_scores_{};
    std::array<double, kCandidateSlots> strict_priors_{};
    std::array<double, kCandidateSlots> lenient_priors_{};

    std::vector<CandidatePriorityItem> queue_;
};

} // namespace tsumego::v1
