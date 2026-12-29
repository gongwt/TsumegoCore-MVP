#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/board_state.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
#include "solver/ranker.hpp"
#include "solver/seki_checker.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Computes the canonical UTF-8 text backing `input_sha256` identically to
/// `bench/scripts/bench_common.py:canonical_input_text`.
[[nodiscard]] Expected<std::string, ErrorDetail> ComputeCanonicalInputText(
    const TsumegoProblem& problem);

/// Computes the 64-char lowercase hex SHA-256 of `ComputeCanonicalInputText(problem)`.
[[nodiscard]] Expected<std::string, ErrorDetail> ComputeProblemInputSha256(
    const TsumegoProblem& problem);

struct TreeDistillerInput {
    const TsumegoProblem* problem = nullptr;
    const ResolvedProblemContext* ctx = nullptr;
    std::optional<ProblemPolarity> resolved_polarity;
    LifeStatus best_status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    std::optional<MoveOrPass> goal_proving_move;
    bool status_goal_achieved = false;
    bool root_optimality_confirmed = false;
    StopReason stop_reason = StopReason::kBudgetExhausted;
    BitMask361 artificial_probe_moves;
    std::span<const MoveEvalSummary> best_moves;
    std::span<const MoveEvalSummary> unresolved_moves;
    std::span<const Tier2BranchRecord> tier2_branches;
};

/// Distills an unframed, rule-replayable FF[4] teaching `SgfTree` with visual annotations
/// (`SQ/TR/LB/MA`), main variation, and up to 3 alternative/refutation branches.
/// Truncates cleanly at the last unframed legal node when any engine PV touches artificial stones
/// or fails unframed legality/PSK checks. Never outputs branches on root-terminal positions.
[[nodiscard]] SgfTree DistillSolutionSgf(const TreeDistillerInput& input);

struct QueryExportMetadata {
    QueryDiagnosticRecord diagnostic;
    std::vector<ColoredMove> history_path;
    bool has_reference_state = false;
    std::string template_set_version;
    std::optional<Coord> sente_dame_coord;
    std::vector<std::string> instance_template_ids;
    std::vector<Coord> instance_anchors;
    std::vector<uint8_t> instance_orientations;
    std::vector<bool> instance_color_swapped;
    bool color_swapped = false;
    std::string reference_state_reason;
    uint32_t max_visits_requested = 1;
    std::optional<uint32_t> queue_ms;
    std::optional<std::string> queue_ms_reason;
    std::optional<double> cancel_dispatch_ms;
    std::optional<double> stop_confirm_ms;
};

struct SolverTrajectoryExportContext {
    std::string input_sha256;
    std::string manifest_sha256;
    std::string bound_report_sha256;
    bool entered_move_selection = false;
    std::optional<uint32_t> report_total_wall_ms;
    std::optional<StopReason> report_stop_reason;
    std::optional<LifeStatus> report_best_status;
    std::string target_zone_reason;
    std::string target_chains_reason;
    std::optional<SekiCheckResult> seki_check_result;
    std::string seki_check_reason;
    std::optional<std::string> ko_reason;
    std::optional<std::string> ko_answered_branch_id;
    std::optional<uint32_t> ko_answered_settled_points;
    std::optional<std::string> ko_ignored_branch_id;
    std::optional<uint32_t> ko_ignored_settled_points;
    std::vector<UncheckedCandidateEntry> unchecked_entries;
    std::vector<QueryExportMetadata> query_exports;
};

class KataGoFramedSolver;
class SolveWithExportResult;

[[nodiscard]] Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const SolveWithExportResult& solve_result,
    std::string problem_id = {},
    std::string manifest_sha256 = {});

[[nodiscard]] Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const SolveWithExportResult& solve_result,
    std::string problem_id = {},
    std::string manifest_sha256 = {});

/// Indivisible single-solve bundle coupling a `SolveReport` with its immutable export context
/// so callers cannot pair one run's report with another run's metadata.
class SolveWithExportResult {
public:
    SolveWithExportResult() = default;

    [[nodiscard]] const SolveReport& report() const noexcept { return report_; }
    [[nodiscard]] bool has_export_context() const noexcept { return export_context_ != nullptr; }

private:
    friend class KataGoFramedSolver;
    friend Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
        const TsumegoProblem& problem,
        const SolveWithExportResult& solve_result,
        std::string problem_id,
        std::string manifest_sha256);
    friend Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
        const TsumegoProblem& problem,
        const ResolvedProblemContext& ctx,
        const SolveWithExportResult& solve_result,
        std::string problem_id,
        std::string manifest_sha256);

    SolveWithExportResult(
        SolveReport report,
        std::shared_ptr<const SolverTrajectoryExportContext> export_context) noexcept
        : report_(std::move(report)), export_context_(std::move(export_context)) {}

    SolveReport report_;
    std::shared_ptr<const SolverTrajectoryExportContext> export_context_;
};

struct KoThreatTemplatePlacement {
    std::string template_id;
    Coord anchor{0, 0};
    uint8_t orientation = 0; // D4 transform index 0..7
    bool color_swapped = false;
};

[[nodiscard]] std::optional<KoThreatTemplatePlacement> InferKoThreatSlotPlacement(
    const KoThreatSlot& slot);

[[nodiscard]] std::optional<KoThreatSlot> ReconstructKoThreatSlot(
    const KoThreatTemplatePlacement& placement);

[[nodiscard]] std::string FormatQueryBindingSuffix(
    uint32_t max_visits,
    std::span<const ColoredMove> history_path);

[[nodiscard]] Expected<std::string, ErrorDetail> ComputeSolveReportDigest(
    const SolveReport& report);

struct CandidateTraceSource {
    RankedCandidateMetadata metadata;
    std::string proof_or_probe_source;
    uint32_t visits_strict = 0;
    uint32_t visits_lenient = 0;
    std::optional<uint32_t> visits_equal;
};

struct FlywheelRecordInput {
    const TsumegoProblem* problem = nullptr;
    std::string problem_id;
    std::string input_sha256;
    std::string manifest_sha256;
    std::optional<ProblemPolarity> resolved_polarity;
    std::optional<MoveOrPass> goal_proving_move;
    bool status_goal_achieved = false;
    bool tiebreak_optimization_completed = false;
    bool all_candidates_evaluated = false;
    bool root_optimality_confirmed = false;
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    std::optional<FramingError> framing_error;
    bool entered_move_selection = false;
    bool root_candidates_enumerated = false;
    uint32_t legal_root_candidate_count = 0;
    std::vector<CandidateTraceSource> candidate_sources;
    std::vector<Tier2BranchRecord> tier2_branches;
    std::vector<QueryDiagnosticRecord> query_diagnostics;
    KoDiagnosticRecord ko_diagnostic;
};

/// Populates the frozen `SolveReport::flywheel_record` contract with complete Phase-2 isolation labels.
[[nodiscard]] TrajectoryRecord BuildFlywheelTrajectoryRecord(const FlywheelRecordInput& input);

struct TrajectoryExportInput {
    const TsumegoProblem* problem = nullptr;
    const ResolvedProblemContext* ctx = nullptr;
    const SolveReport* report = nullptr;
    const FramedProbeSet* framed = nullptr;
    std::shared_ptr<const SolverTrajectoryExportContext> export_context;
    std::string problem_id;
    std::string input_sha256;
    std::string manifest_sha256;
    std::optional<bool> entered_move_selection;
    std::string target_zone_reason;
    std::string target_chains_reason;
    std::optional<SekiCheckResult> seki_check_result;
    std::string seki_check_reason;
    std::optional<std::string> ko_reason;
    std::optional<std::string> ko_answered_branch_id;
    std::optional<uint32_t> ko_answered_settled_points;
    std::optional<std::string> ko_ignored_branch_id;
    std::optional<uint32_t> ko_ignored_settled_points;
    std::vector<CandidateTraceSource> candidate_sources;
    std::vector<UncheckedCandidateEntry> unchecked_entries;
    std::vector<QueryExportMetadata> query_exports;
};

/// Serializes a full T0.3 `trajectory_record.schema.json`-compliant UTF-8 JSON object line
/// (excluding trailing newline), normalizing stage labels and enforcing complementary null reasons.
[[nodiscard]] Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TrajectoryExportInput& input);

/// Bundled production export overload consuming an indivisible `SolveWithExportResult` directly.
[[nodiscard]] Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const SolveWithExportResult& solve_result,
    std::string problem_id,
    std::string manifest_sha256);

/// Bundled export overload consuming a `SolveWithExportResult` alongside a verified F1 `ctx`.
[[nodiscard]] Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const SolveWithExportResult& solve_result,
    std::string problem_id,
    std::string manifest_sha256);

} // namespace tsumego::v1
