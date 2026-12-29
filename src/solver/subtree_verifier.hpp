#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "common/board_history.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
#include "solver/probe_orchestrator.hpp"
#include "topology/benson.hpp"
#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Solver-perspective rank for defined `LifeStatus` values (`kUnknown` -> 0).
/// Under `kKill`, strictly reverses the defender sequence obtained after applying `preference_order`.
[[nodiscard]] uint8_t StatusRank(
    LifeStatus status,
    ProblemPolarity resolved_polarity,
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki) noexcept;

/// Evaluates whether `status` satisfies `problem`'s configured objective under `resolved_polarity`.
[[nodiscard]] bool DoesStatusSatisfyGoal(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    LifeStatus status) noexcept;

struct RootShortCircuitDecision {
    bool status_goal_achieved = false;
    bool tiebreak_optimization_completed = false;
    bool can_short_circuit = false;
    std::optional<MoveOrPass> goal_proving_move;
};

/// Enforces the unique legal OR-node short-circuit contract:
/// `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`.
/// Only `EvidenceLevel::kRuleProven` candidates may set `status_goal_achieved = true`;
/// `kEngineEstimated` NEVER enables short-circuiting.
[[nodiscard]] RootShortCircuitDecision EvaluateRootShortCircuit(
    const TsumegoProblem& problem,
    ProblemPolarity resolved_polarity,
    std::span<const MoveEvalSummary> evaluated_candidates,
    bool tiebreak_optimization_completed,
    bool all_higher_statuses_strictly_excluded = false) noexcept;

/// Exact composite transposition-table key separating stone layout, side to play,
/// simple ko, PSK set/history semantics, probe parameters, target semantics, and solver thresholds.
struct Tier2TTKey {
    uint64_t tt_hash = 0ULL;

    BitMask361 black_stones;
    BitMask361 white_stones;
    Color to_play = Color::kBlack;
    std::optional<Coord> simple_ko_point;
    uint64_t psk_set_hash = 0ULL;
    BitMask361 superko_banned_mask;
    std::size_t unique_layout_count = 0;

    BitMask361 surviving_original_stones;
    BitMask361 active_witness_stones;
    BitMask361 original_target_stones;
    BitMask361 target_zone;

    ProbeVariant probe_variant = ProbeVariant::kStrict;
    std::array<double, 3> probe_calibrated_komis{};
    std::array<bool, 3> probe_qualitative_enabled{true, true, true};
    uint64_t framing_generation = 0;

    ProblemPolarity resolved_polarity = ProblemPolarity::kLive;
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki;
    QueryObjectiveMode objective_mode = QueryObjectiveMode::kFindBestStatus;
    LifeStatusMask acceptable_statuses = 0;

    uint32_t max_visits = 0;
    uint32_t min_candidate_visits = 0;
    uint32_t max_replies_per_ply = 0;
    uint32_t min_reply_visits = 0;
    double theta_unconditional_alive = 0.0;
    double theta_unconditional_dead = 0.0;
    double theta_ko_alive = 0.0;
    double theta_ko_dead = 0.0;
    double probe_stability_max_diff = 0.0;

    double wide_root_noise = 0.08;
    std::optional<double> root_policy_temperature;
    std::optional<double> root_fpu_reduction_max;
    std::optional<uint32_t> root_num_symmetries_to_sample;

    [[nodiscard]] bool operator==(const Tier2TTKey& rhs) const noexcept = default;
};

struct Tier2TTKeyHasher {
    [[nodiscard]] std::size_t operator()(const Tier2TTKey& key) const noexcept {
        return static_cast<std::size_t>(key.tt_hash);
    }
};

struct Tier2TTEntry {
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel max_evidence_level = EvidenceLevel::kUnresolved;
    bool settled = false;
    bool refuted = false;
    bool is_upper_bound_only = false;
    std::optional<LifeStatus> upper_bound_status;
    bool deep_rule_witness_seen = false;
    bool is_direct_rule_proof = false;
    bool ko_flip_observed = false;
    bool is_exact_terminal = false;
    bool width_truncated = false;
    uint32_t searched_remaining_plies = 0;
    uint32_t searched_max_replies_per_ply = 0;
    uint32_t max_relative_plies = 0;
    BitMask361 verified_replies_mask;
    bool verified_pass_reply = false;
    Tier2BranchStopReason branch_stop_reason = Tier2BranchStopReason::kDepthLimit;
    std::vector<ColoredMove> best_line;
    std::vector<ColoredMove> best_line_suffix;
    std::optional<double> strict_ownership_mean;
    std::optional<double> lenient_ownership_mean;
    std::optional<double> equal_ownership_mean;
    bool strict_from_caller_input = false;
    bool lenient_from_caller_input = false;
    bool equal_from_caller_input = false;
    WitnessMaskSource strict_witness_source = WitnessMaskSource::kEmpty;
    WitnessMaskSource lenient_witness_source = WitnessMaskSource::kEmpty;
    WitnessMaskSource equal_witness_source = WitnessMaskSource::kEmpty;
    BitMask361 strict_witness_mask;
    BitMask361 lenient_witness_mask;
    BitMask361 equal_witness_mask;
};

enum class Tier2CallerPvKind : uint8_t {
    kNone                 = 0,
    kLegalInRoi           = 1,
    kIllegalOrPsk         = 2,
    kExternalOrArtificial = 3,
};

struct Tier2TTLookupConstraint {
    std::optional<double> supplied_strict_mean;
    std::optional<double> supplied_lenient_mean;
    std::optional<double> supplied_equal_mean;
    Tier2CallerPvKind supplied_equal_pv_kind = Tier2CallerPvKind::kNone;
    std::optional<MoveOrPass> supplied_equal_pv_reply;
    bool supplied_observes_ko_flip = false;
    bool node_has_simple_ko_point = false;
    bool supplied_strict_sufficient = false;
    bool supplied_lenient_sufficient = false;
    bool supplied_equal_sufficient = false;
    WitnessMaskSource supplied_strict_witness_source = WitnessMaskSource::kEmpty;
    WitnessMaskSource supplied_lenient_witness_source = WitnessMaskSource::kEmpty;
    WitnessMaskSource supplied_equal_witness_source = WitnessMaskSource::kEmpty;
    BitMask361 supplied_strict_witness_mask;
    BitMask361 supplied_lenient_witness_mask;
    BitMask361 supplied_equal_witness_mask;
    bool caller_pv_blocks_tt_hit = false;
    bool allow_upper_bound = false;
};

/// Depth-aware Zobrist transposition table for bounded Tier-2 verification.
/// Depth-truncated entries (`!is_exact_terminal`) are NEVER reused when a lookup requests more remaining plies.
class Tier2TranspositionTable {
public:
    [[nodiscard]] std::optional<Tier2TTEntry> lookup(
        const Tier2TTKey& key,
        uint32_t required_remaining_plies,
        uint32_t required_max_replies_per_ply = 0U,
        std::span<const MoveOrPass> required_replies = {},
        const Tier2TTLookupConstraint& constraint = {}) noexcept;

    void store(Tier2TTKey key, Tier2TTEntry entry);

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] uint64_t hits() const noexcept { return hits_; }
    [[nodiscard]] uint64_t misses() const noexcept { return misses_; }

private:
    std::unordered_map<Tier2TTKey, Tier2TTEntry, Tier2TTKeyHasher> entries_;
    uint64_t hits_ = 0;
    uint64_t misses_ = 0;
};

/// Computes a `Tier2TTKey` from current unframed state (`tracker`), framing probes, and solver config.
[[nodiscard]] Tier2TTKey ComputeTier2TTKey(
    const TsumegoProblem& problem,
    const SurvivalTracker& tracker,
    const FramedProbeSet& framed,
    ProbeVariant probe_variant,
    uint64_t framing_generation,
    uint32_t max_visits,
    uint32_t min_candidate_visits,
    const SolverConfig& solver_config,
    uint32_t max_replies_per_ply = 0U,
    uint32_t min_reply_visits = 0U,
    const KataGoOverrideSettings& override_settings = {});

/// Builds a multi-ply Tier-2 `KataGoQuery` by validating `branch_moves` on an unframed copy of `ctx.history`
/// and anchoring onto `framed_history_base_board` (`pre_moves + branch_moves`) or `probe.framed_board`.
[[nodiscard]] Expected<KataGoQuery, EngineError> BuildTier2ProbeKataGoQuery(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbe& probe,
    std::string query_id,
    uint32_t max_visits,
    const KataGoOverrideSettings& override_settings,
    std::span<const ColoredMove> branch_moves);

/// Orders legal unframed ROI (+ pass) replies by Tier-2 priority:
/// 1) PV first reply -> 2) target capture / atari / eye destruction / ko tactical replies -> 3) remaining engine replies.
[[nodiscard]] std::vector<MoveOrPass> OrderTier2Replies(
    const SurvivalTracker& node_tracker,
    const BitMask361& roi_mask,
    const BitMask361& artificial_probe_moves,
    std::span<const MoveEvalInfo> engine_move_infos,
    std::optional<MoveOrPass> pv_first_reply = std::nullopt,
    std::size_t max_replies = 8U);

struct Tier2CandidateInput {
    MoveOrPass root_candidate;
    bool needs_verification = true;
    std::optional<MoveEvalSummary> prior_summary;
    std::optional<ProbeSampleEvidence> strict_evidence;
    std::optional<ProbeSampleEvidence> lenient_evidence;
    std::optional<ProbeSampleEvidence> equal_evidence;
    std::vector<MoveEvalInfo> extra_root_reply_infos;
    std::vector<MoveOrPass> extra_required_replies;
};

struct Tier2CandidateOutcome {
    MoveOrPass root_candidate;
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    bool satisfies_target = false;
    bool settled = false;
    bool refuted = false;
    bool is_upper_bound_only = false;
    std::optional<LifeStatus> upper_bound_status;
    bool deep_rule_witness_seen = false;
    bool cancelled_by_short_circuit = false;
    uint32_t max_reached_plies = 0;
    Tier2BranchStopReason branch_stop_reason = Tier2BranchStopReason::kSettled;
    std::vector<ColoredMove> principal_line;
    std::string unresolved_reason;
};

struct Tier2VerificationOptions {
    SolverConfig solver_config;
    KataGoOverrideSettings override_settings;
    bool tiebreak_optimization_completed = false;
    bool check_root_unframed_rule_proof = true;
    uint32_t max_replies_per_ply = 2U;
    uint32_t max_concurrent_or_candidates = 1U;
    uint32_t max_concurrent_and_replies = 1U;
    uint32_t min_reply_visits = 1U;
    std::function<uint32_t()> elapsed_ms_clock;
};

struct Tier2VerificationResult {
    StopReason stop_reason = StopReason::kSearchConverged;
    std::vector<StopReason> observed_stop_reasons;
    std::optional<ErrorDetail> error_detail;
    bool engine_path_aborted = false;
    bool rules_overridden = false;
    bool status_goal_achieved = false;
    bool tiebreak_optimization_completed = false;
    bool short_circuit_triggered = false;
    std::optional<MoveOrPass> goal_proving_move;
    uint64_t tt_hits = 0;
    uint64_t tt_misses = 0;
    std::vector<Tier2CandidateOutcome> candidates;
    std::vector<Tier2BranchRecord> tier2_branches;
    std::vector<QueryDiagnosticRecord> query_diagnostics;
};

/// Executes bounded Tier-2 explicit subtree verification with depth-aware Zobrist TT caching and
/// strict proof OR/AND short-circuit cancellation.
[[nodiscard]] boost::asio::awaitable<Expected<Tier2VerificationResult, BudgetTrackerError>>
RunTier2SubtreeVerification(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbeSet& framed,
    QueryBudgetTracker& tracker,
    IKataGoClient& engine_client,
    std::span<const Tier2CandidateInput> candidates,
    const Tier2VerificationOptions& options,
    std::stop_token stop_token,
    Tier2TranspositionTable* shared_tt = nullptr);

} // namespace tsumego::v1
