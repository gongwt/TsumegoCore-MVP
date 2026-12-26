#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "common/board_state.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/probe_orchestrator.hpp"
#include "solver/seki_checker.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

struct KoBranchSummary {
    bool valid = false;
    bool favorable_to_defender = false;
    std::vector<MoveOrPass> replay_moves;
    std::string summary;
    std::optional<double> exchange_delta_solver = std::nullopt;
};

struct FramedKoTemplateExchangeWitness {
    std::size_t equal_bank_slot_index = 0;
    std::string template_id;
    MoveOrPass ko_resolve_move = MoveOrPass::pass();
};

struct KoExchangeWitnessInput {
    bool has_single_ko_witness = false;
    uint32_t distinct_ko_count = 0;
    bool eternal_life_or_cycle_detected = false;
    std::optional<Color> first_capture_side;
    std::optional<Color> first_threat_side;
    std::optional<int32_t> approach_extra_plies;
    std::optional<double> exchange_delta_solver;
    KoBranchSummary answered_branch;
    KoBranchSummary ignored_branch;
    bool unframed_ko_replay_valid = false;
    std::vector<MoveOrPass> ko_replay_moves;
    std::optional<FramedKoTemplateExchangeWitness> framed_template_exchange;
    std::string detail;
};

struct StatusClassificationInput {
    const TsumegoProblem* problem = nullptr;
    const ResolvedProblemContext* ctx = nullptr;
    const FramedProbeSet* framed = nullptr;
    ProblemPolarity resolved_polarity = ProblemPolarity::kLive;
    SolverConfig config{};
    QueryBudgetConfig budget_config{};
    MoveOrPass candidate_move = MoveOrPass::pass();

    std::optional<OriginalBoardProof> original_rule_proof;

    bool has_tier2_override = false;
    LifeStatus tier2_status = LifeStatus::kUnknown;
    EvidenceLevel tier2_evidence_level = EvidenceLevel::kUnresolved;
    bool tier2_settled = false;
    bool critical_replies_verified = false;
    bool branch_status_flipped = false;
    Tier2BranchStopReason tier2_stop_reason = Tier2BranchStopReason::kSettled;
    std::vector<MoveOrPass> pv;
    std::optional<double> roi_score_lead_solver;
    std::optional<bool> is_sente_solver;

    ProbeSampleEvidence strict_evidence;
    ProbeSampleEvidence lenient_evidence;
    std::optional<ProbeSampleEvidence> equal_evidence;

    bool stability_deepening_attempted = false;
    bool stability_deepening_budget_exhausted = false;
    std::optional<ProbeSampleEvidence> deepened_strict_evidence;
    std::optional<ProbeSampleEvidence> deepened_lenient_evidence;

    std::optional<BitMask361> strict_witness_stones;
    std::optional<BitMask361> lenient_witness_stones;
    std::optional<BitMask361> equal_witness_stones;
    std::optional<BitMask361> deepened_strict_witness_stones;
    std::optional<BitMask361> deepened_lenient_witness_stones;

    std::optional<KoExchangeWitnessInput> ko_witness;
    bool framing_qualitative_disabled = false;
};

struct StatusClassificationResult {
    MoveOrPass move = MoveOrPass::pass();
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    bool satisfies_target = false;
    std::optional<bool> is_sente_solver;
    std::optional<double> roi_score_lead_solver;
    std::string solver_facing_label;
    std::vector<MoveOrPass> pv;

    std::optional<SekiCheckResult> seki_check_result;
    std::string seki_check_reason;
    bool stability_deepening_required = false;
    bool stability_deepening_resolved = false;
    double strict_target_ownership_mean = 0.0;
    double lenient_target_ownership_mean = 0.0;
    std::optional<double> equal_target_ownership_mean;
    BitMask361 witness_union_mask;
    WitnessMaskSource witness_mask_source = WitnessMaskSource::kEmpty;
    KoDiagnosticRecord ko_diagnostic;
    std::string ko_answered_branch_summary;
    std::string ko_ignored_branch_summary;
    std::string ko_diagnostic_reason;
    std::string classification_reason;

    [[nodiscard]] MoveEvalSummary to_move_eval_summary() const;
};

[[nodiscard]] std::string FormatSolverFacingStatusLabel(
    LifeStatus status,
    ProblemPolarity resolved_polarity);

/// Classifies a single candidate move strictly according to the F5 qualitative decision matrix:
/// Rule 0 (`kRuleProven` 1-visit exempt) -> visits/framing/history gates -> fixed witness union
/// arithmetic mean -> `probe_stability_max_diff` stability deepening -> dame trigger + shared
/// `CheckSekiStructure` -> single-ko exchange witness validation -> both-dead / gray-zone fallback.
[[nodiscard]] StatusClassificationResult ClassifyCandidateStatus(
    const StatusClassificationInput& input);

} // namespace tsumego::v1
