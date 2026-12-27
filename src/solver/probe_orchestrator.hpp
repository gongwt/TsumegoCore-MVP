#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
#include "topology/benson.hpp"
#include "topology/focus_scanner.hpp"
#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class CandidateGateStatus : uint8_t {
    kUnchecked                    = 0,
    kRuleProven                   = 1,
    kPassedEngineGate             = 2,
    kUnresolvedInsufficientEvidence = 3,
    kUnresolvedEngineError        = 4,
};

enum class WitnessMaskSource : uint8_t {
    kOriginalTargetStones        = 0,
    kLiveInZoneSingleStepWitness = 1,
    kLiveInZoneNodeWitness       = 2,
    kLiveInZoneUnionPvWitness    = 3,
    kTargetZoneDeathFallback     = 4,
    kEmpty                       = 5,
};

struct TargetOwnershipEvaluation {
    std::optional<double> mean;
    BitMask361 mask;
    WitnessMaskSource source = WitnessMaskSource::kEmpty;
};

struct ProbeSampleEvidence {
    ProbeVariant probe = ProbeVariant::kStrict;
    bool from_single_step_refill = false;
    uint32_t visits = 0;
    uint32_t requested_max_visits = 0;
    double winrate_defender = 0.0;
    double score_lead_defender = 0.0;
    double policy_prior = 0.0;
    std::optional<std::array<float, kBoardIntersections>> ownership_defender;
    std::optional<double> target_ownership_mean;
    WitnessMaskSource witness_mask_source = WitnessMaskSource::kEmpty;
    std::vector<MoveOrPass> pv;
    uint64_t reservation_id = 0;
    std::string query_id;
    // R5 (R4-P1-1 / R4-P1-2): Separate THIS query's own raw first reply from any inherited effective PV.
    std::optional<MoveOrPass> raw_first_reply;
    bool raw_first_reply_known = false;
    bool pv_inherited = false;
    std::optional<std::string> inherited_from_query_id;
    std::optional<std::string> inherited_from_response_location;
    bool saw_secondary_artificial = false;
};

struct CandidateProbeBundle {
    MoveOrPass move;
    CandidateGateStatus gate_status = CandidateGateStatus::kUnchecked;
    bool attempted_by_engine = false;
    bool ko_flip_observed = false;
    bool needs_equal_probe = false;
    std::optional<OriginalBoardProof> rule_proof;
    std::optional<ProbeSampleEvidence> strict_evidence;
    std::optional<ProbeSampleEvidence> lenient_evidence;
    std::optional<ProbeSampleEvidence> equal_evidence;
    std::string unresolved_reason;
};

struct ProbeQueryTrace {
    QueryDiagnosticRecord diagnostic;
    uint64_t reservation_id = 0;
    ProbeVariant probe_variant = ProbeVariant::kStrict;
    std::optional<MoveOrPass> target_candidate;
    std::vector<ColoredMove> move_path;
    int32_t template_non_roi_black_points = 0;
    int32_t template_non_roi_white_points = 0;
    uint32_t template_black_threats = 0;
    uint32_t template_white_threats = 0;
    uint32_t requested_max_visits = 0;
    uint32_t actual_visits = 0;
    bool has_ownership = false;
    bool no_results = false;
    bool was_cancelled = false;
    std::optional<EngineError> engine_error;
};

struct ProbeOrchestrationOptions {
    SolverConfig solver_config;
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> explicit_candidates;
    bool include_focus_candidates = true;
    std::function<uint32_t()> elapsed_ms_clock;
};

struct ProbeOrchestrationResult {
    StopReason stop_reason = StopReason::kSearchConverged;
    std::vector<StopReason> observed_stop_reasons;
    std::optional<ErrorDetail> error_detail;
    bool engine_path_aborted = false;
    bool rules_overridden = false;
    bool equal_root_probe_dispatched = false;
    std::vector<CandidateProbeBundle> candidates;
    std::vector<MoveOrPass> rule_proven_candidates;
    std::vector<MoveOrPass> gate_passed_candidates;
    std::vector<MoveOrPass> unresolved_candidates;
    std::vector<ProbeQueryTrace> query_traces;
    std::vector<QueryDiagnosticRecord> query_diagnostics;
};

/// Resolves the deterministic primary `StopReason` using `StopReasonPriority`.
[[nodiscard]] StopReason ResolvePrimaryStopReason(
    std::span<const StopReason> observed_reasons,
    StopReason default_reason = StopReason::kSearchConverged) noexcept;

/// Builds a `KataGoQuery` for a root probe (`single_step_candidate == std::nullopt`) or
/// an incremental single-step refill query (`moves = pre_moves + [m]`).
[[nodiscard]] Expected<KataGoQuery, EngineError> BuildProbeKataGoQuery(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbe& probe,
    std::string query_id,
    uint32_t max_visits,
    const KataGoOverrideSettings& override_settings,
    std::optional<MoveOrPass> single_step_candidate = std::nullopt);

/// Computes the arithmetic mean of `ownership_defender` over the fixed witness mask for `candidate_move`
/// (`original_target_stones` under `kKeepOriginalChain`, attributed zone witnesses under `kLiveInZone`).
[[nodiscard]] std::optional<double> ComputeTargetOwnershipMean(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const std::array<float, kBoardIntersections>& ownership_defender);

/// Evaluates `ownership_defender` together with the exact witness mask and its provenance source.
[[nodiscard]] TargetOwnershipEvaluation EvaluateTargetOwnership(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const std::array<float, kBoardIntersections>& ownership_defender);

/// Evaluates whether `(strict_ev, lenient_ev)` exhibits a strict one-way ko flip
/// (`strict <= theta_ko_dead && lenient >= theta_ko_alive`) on a single shared comparable mask W.
[[nodiscard]] bool CheckSharedMaskKoFlip(
    const ResolvedProblemContext& ctx,
    MoveOrPass candidate_move,
    const ProbeSampleEvidence& strict_ev,
    const ProbeSampleEvidence& lenient_ev,
    const SolverConfig& solver_config,
    const BitMask361& roi_mask,
    const BitMask361& artificial_mask);

/// Executes concurrent `strict` + `lenient` root probes, conditional `equal` ko probe, unframed 1-ply
/// F1 independent verification (`kRuleProven` exempt from visits gate), and per-`(candidate x probe)`
/// visits + ownership gate with single-step incremental refills (`root_visits` & `root_ownership_defender`).
[[nodiscard]] boost::asio::awaitable<Expected<ProbeOrchestrationResult, BudgetTrackerError>>
RunTier1ProbeOrchestration(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramedProbeSet& framed,
    QueryBudgetTracker& tracker,
    IKataGoClient& engine_client,
    const ProbeOrchestrationOptions& options,
    std::stop_token stop_token);

} // namespace tsumego::v1
