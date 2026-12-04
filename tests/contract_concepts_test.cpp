#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <type_traits>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <gtest/gtest.h>

#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace {

using namespace tsumego::v1;

// Compile-time checks required by T0.2
static_assert(std::is_copy_constructible_v<SolveProgressEvent>);
static_assert(std::is_trivially_copyable_v<SolveProgressEvent>);

static_assert(ToStatusBit(LifeStatus::kUnknown) == 1U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kUnknown)) == 0U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kDead)) != 0U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kDefenderUnfavorableKo)) != 0U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kSeki)) != 0U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kDefenderFavorableKo)) != 0U);
static_assert((kValidDefinedStatusMask & ToStatusBit(LifeStatus::kUnconditionalAlive)) != 0U);
static_assert((kValidDefinedStatusMask & static_cast<LifeStatusMask>(1u << 6U)) == 0U);
static_assert((kValidDefinedStatusMask & static_cast<LifeStatusMask>(1u << 7U)) == 0U);

static_assert(MoveOrPass::from_coord(Coord{0, 0}) < MoveOrPass::from_coord(Coord{0, 18}));
static_assert(MoveOrPass::from_coord(Coord{0, 18}) < MoveOrPass::from_coord(Coord{1, 0}));
static_assert(MoveOrPass::from_coord(Coord{18, 18}) < MoveOrPass::pass());
static_assert(MoveOrPass::pass().is_pass());
static_assert(MoveOrPass::pass().index == 361U);

static_assert(
    StopReasonPriority(StopReason::kInvalidProblemConfig) > StopReasonPriority(StopReason::kInvalidHistory) &&
    StopReasonPriority(StopReason::kInvalidHistory) > StopReasonPriority(StopReason::kAmbiguousGoal) &&
    StopReasonPriority(StopReason::kAmbiguousGoal) > StopReasonPriority(StopReason::kIncompleteHistory) &&
    StopReasonPriority(StopReason::kIncompleteHistory) > StopReasonPriority(StopReason::kRuleTerminated) &&
    StopReasonPriority(StopReason::kRuleTerminated) > StopReasonPriority(StopReason::kCancelled) &&
    StopReasonPriority(StopReason::kCancelled) > StopReasonPriority(StopReason::kFramingUnsupported) &&
    StopReasonPriority(StopReason::kFramingUnsupported) > StopReasonPriority(StopReason::kEngineError) &&
    StopReasonPriority(StopReason::kEngineError) > StopReasonPriority(StopReason::kTimeout) &&
    StopReasonPriority(StopReason::kTimeout) > StopReasonPriority(StopReason::kBudgetExhausted) &&
    StopReasonPriority(StopReason::kBudgetExhausted) > StopReasonPriority(StopReason::kSearchConverged));

SolveReport BuildMockSolveReport(bool cancelled) {
    const MoveOrPass best = MoveOrPass::from_coord(Coord{2, 2});
    const MoveOrPass secondary = MoveOrPass::from_coord(Coord{2, 3});
    const MoveOrPass unresolved = MoveOrPass::from_coord(Coord{3, 3});
    const MoveOrPass refutation = MoveOrPass::from_coord(Coord{1, 2});

    SolveReport report;
    report.resolved_polarity = ProblemPolarity::kLive;
    report.history_assumption = HistoryAssumption::kFreshSetup;
    report.budget_stats.root_probe_queries = 2;
    report.budget_stats.focus_and_refill_queries = 1;
    report.budget_stats.tier2_queries = cancelled ? 1U : 3U;
    report.budget_stats.fallback_queries = 0;
    report.budget_stats.total_wall_ms = 5;
    report.budget_stats.unchecked_candidates = {MoveOrPass::pass()};

    report.solution_sgf.board_size = kDefaultBoardSize;
    report.solution_sgf.game_comment = cancelled ? "cancelled_mock_tree" : "solved_mock_tree";
    report.solution_sgf.root.add_black = {Coord{0, 2}, Coord{1, 2}};
    report.solution_sgf.root.add_white = {Coord{0, 4}, Coord{1, 4}};
    report.solution_sgf.root.add_empty = {Coord{0, 0}};
    report.solution_sgf.root.player_to_move = Color::kBlack;
    report.solution_sgf.root.comment = "mock root";
    report.solution_sgf.root.squares = {Coord{0, 2}};
    report.solution_sgf.root.triangles = {best.to_coord()};
    report.solution_sgf.root.marks = {unresolved.to_coord()};
    report.solution_sgf.root.labels = {
        SgfLabel{.coord = best.to_coord(), .text = "1"},
        SgfLabel{.coord = secondary.to_coord(), .text = "2"},
    };

    SgfNode child;
    child.move = ColoredMove{.color = Color::kBlack, .move = best};
    child.comment = "main line";
    SgfNode grandchild;
    grandchild.move = ColoredMove{.color = Color::kWhite, .move = refutation};
    grandchild.comment = "refutation check";
    child.children.push_back(std::move(grandchild));
    report.solution_sgf.root.children.push_back(std::move(child));

    report.flywheel_record.schema_version = 1;
    report.flywheel_record.problem_id = "mock-contract-001";
    report.flywheel_record.input_sha256 = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    report.flywheel_record.manifest_sha256 = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    report.flywheel_record.resolved_polarity = ProblemPolarity::kLive;
    report.flywheel_record.survival_semantics = SurvivalSemantics::kLiveInZone;
    report.flywheel_record.objective_mode = QueryObjectiveMode::kFindBestStatus;
    report.flywheel_record.acceptable_statuses = ToStatusBit(LifeStatus::kUnconditionalAlive);
    report.flywheel_record.history_assumption = HistoryAssumption::kFreshSetup;
    report.flywheel_record.root_candidates_enumerated = true;
    report.flywheel_record.legal_root_candidate_count = 3;
    report.flywheel_record.ko_diagnostic = KoDiagnosticRecord{
        .involved = false,
        .first_capture_side = std::nullopt,
        .first_threat_side = std::nullopt,
        .approach_extra_plies = std::nullopt,
        .exchange_delta_solver = std::nullopt,
    };
    report.flywheel_record.query_diagnostics.push_back(QueryDiagnosticRecord{
        .query_id = "q_strict_0",
        .stage = "root_probe",
        .probe_id = "strict",
        .calibrated_komi = -12.5,
        .visits = 800,
        .elapsed_ms = 3,
        .completion_reason = cancelled ? "cancelled_drain" : "converged",
        .rules_overridden = false,
    });
    report.flywheel_record.tier2_branches.push_back(Tier2BranchRecord{
        .root_candidate = secondary,
        .reached_plies = 2,
        .branch_stop_reason = cancelled ? Tier2BranchStopReason::kCancelled : Tier2BranchStopReason::kDepthLimit,
        .line =
            {
                ColoredMove{.color = Color::kBlack, .move = secondary},
                ColoredMove{.color = Color::kWhite, .move = refutation},
            },
    });

    if (cancelled) {
        report.stop_reason = StopReason::kCancelled;
        report.framing_error = FramingError::kKoBankInfeasible;
        report.error_detail = ErrorDetail{
            .field = "cancellation",
            .reason = "mock drain cancel",
            .query_id = std::string{"q_strict_0"},
            .actual_rules = std::nullopt,
        };
        report.unresolved_moves.push_back(MoveEvalSummary{
            .move = unresolved,
            .status = LifeStatus::kUnknown,
            .evidence_level = EvidenceLevel::kUnresolved,
            .satisfies_target = false,
            .is_sente_solver = std::nullopt,
            .roi_score_lead_solver = std::nullopt,
            .solver_facing_label = "未决",
            .is_suboptimal = false,
            .pv = {unresolved},
        });
        report.flywheel_record.stop_reason = StopReason::kCancelled;
        report.flywheel_record.framing_error = FramingError::kKoBankInfeasible;
        report.flywheel_record.candidates.push_back(CandidateTraceRecord{
            .move = unresolved,
            .status = LifeStatus::kUnknown,
            .evidence_level = EvidenceLevel::kUnresolved,
            .satisfies_target = false,
            .proof_or_probe_source = "cancelled",
            .visits_strict = 12,
            .visits_lenient = 0,
            .visits_equal = std::nullopt,
            .is_sente_solver = std::nullopt,
            .roi_score_strict_solver = std::nullopt,
            .roi_score_lenient_solver = std::nullopt,
            .roi_score_lead_solver = std::nullopt,
            .missing_metric_reason = std::string{"cancelled_before_min_visits"},
            .pv = {unresolved},
        });
    } else {
        report.best_status = LifeStatus::kUnconditionalAlive;
        report.evidence_level = EvidenceLevel::kRuleProven;
        report.goal_proving_move = best;
        report.status_goal_achieved = true;
        report.tiebreak_optimization_completed = true;
        report.all_candidates_evaluated = false;
        report.root_optimality_confirmed = true;
        report.stop_reason = StopReason::kRuleTerminated;
        report.is_sente_solver = true;
        report.roi_score_lead_solver = 3.5;
        report.best_moves.push_back(MoveEvalSummary{
            .move = best,
            .status = LifeStatus::kUnconditionalAlive,
            .evidence_level = EvidenceLevel::kRuleProven,
            .satisfies_target = true,
            .is_sente_solver = true,
            .roi_score_lead_solver = 3.5,
            .solver_facing_label = "守方净活",
            .is_suboptimal = false,
            .pv = {best, refutation},
        });
        report.best_moves.push_back(MoveEvalSummary{
            .move = secondary,
            .status = LifeStatus::kSeki,
            .evidence_level = EvidenceLevel::kEngineEstimated,
            .satisfies_target = false,
            .is_sente_solver = false,
            .roi_score_lead_solver = 0.0,
            .solver_facing_label = "双活",
            .is_suboptimal = true,
            .pv = {secondary},
        });
        report.unresolved_moves.push_back(MoveEvalSummary{
            .move = unresolved,
            .status = LifeStatus::kUnknown,
            .evidence_level = EvidenceLevel::kUnresolved,
            .satisfies_target = false,
            .is_sente_solver = std::nullopt,
            .roi_score_lead_solver = std::nullopt,
            .solver_facing_label = "未决（低访问未补查）",
            .is_suboptimal = false,
            .pv = {},
        });

        report.flywheel_record.goal_proving_move = best;
        report.flywheel_record.status_goal_achieved = true;
        report.flywheel_record.tiebreak_optimization_completed = true;
        report.flywheel_record.all_candidates_evaluated = false;
        report.flywheel_record.root_optimality_confirmed = true;
        report.flywheel_record.stop_reason = StopReason::kRuleTerminated;
        report.flywheel_record.candidates.push_back(CandidateTraceRecord{
            .move = best,
            .status = LifeStatus::kUnconditionalAlive,
            .evidence_level = EvidenceLevel::kRuleProven,
            .satisfies_target = true,
            .proof_or_probe_source = "benson_original_board",
            .visits_strict = 800,
            .visits_lenient = 800,
            .visits_equal = std::nullopt,
            .is_sente_solver = true,
            .roi_score_strict_solver = 3.0,
            .roi_score_lenient_solver = 4.0,
            .roi_score_lead_solver = 3.5,
            .missing_metric_reason = std::nullopt,
            .pv = {best, refutation},
        });
        report.flywheel_record.candidates.push_back(CandidateTraceRecord{
            .move = unresolved,
            .status = LifeStatus::kUnknown,
            .evidence_level = EvidenceLevel::kUnresolved,
            .satisfies_target = false,
            .proof_or_probe_source = "low_visits_gate",
            .visits_strict = 40,
            .visits_lenient = 1,
            .visits_equal = std::nullopt,
            .is_sente_solver = std::nullopt,
            .roi_score_strict_solver = 1.0,
            .roi_score_lenient_solver = std::nullopt,
            .roi_score_lead_solver = std::nullopt,
            .missing_metric_reason = std::string{"lenient_below_min_visits"},
            .pv = {},
        });
    }

    return report;
}

void ExpectErrorDetailEqual(const std::optional<ErrorDetail>& a, const std::optional<ErrorDetail>& b) {
    ASSERT_EQ(a.has_value(), b.has_value());
    if (!a.has_value()) {
        return;
    }
    EXPECT_EQ(a->field, b->field);
    EXPECT_EQ(a->reason, b->reason);
    EXPECT_EQ(a->query_id, b->query_id);
    EXPECT_EQ(a->actual_rules, b->actual_rules);
}

void ExpectMoveEvalSummaryEqual(const MoveEvalSummary& a, const MoveEvalSummary& b) {
    EXPECT_EQ(a.move, b.move);
    EXPECT_EQ(a.status, b.status);
    EXPECT_EQ(a.evidence_level, b.evidence_level);
    EXPECT_EQ(a.satisfies_target, b.satisfies_target);
    EXPECT_EQ(a.is_sente_solver, b.is_sente_solver);
    EXPECT_EQ(a.roi_score_lead_solver, b.roi_score_lead_solver);
    EXPECT_EQ(a.solver_facing_label, b.solver_facing_label);
    EXPECT_EQ(a.is_suboptimal, b.is_suboptimal);
    EXPECT_EQ(a.pv, b.pv);
}

void ExpectBudgetUsageStatsEqual(const BudgetUsageStats& a, const BudgetUsageStats& b) {
    EXPECT_EQ(a.root_probe_queries, b.root_probe_queries);
    EXPECT_EQ(a.focus_and_refill_queries, b.focus_and_refill_queries);
    EXPECT_EQ(a.tier2_queries, b.tier2_queries);
    EXPECT_EQ(a.fallback_queries, b.fallback_queries);
    EXPECT_EQ(a.total_wall_ms, b.total_wall_ms);
    EXPECT_EQ(a.unchecked_candidates, b.unchecked_candidates);
}

void ExpectSgfNodeEqual(const SgfNode& a, const SgfNode& b) {
    EXPECT_EQ(a.move, b.move);
    EXPECT_EQ(a.add_black, b.add_black);
    EXPECT_EQ(a.add_white, b.add_white);
    EXPECT_EQ(a.add_empty, b.add_empty);
    EXPECT_EQ(a.player_to_move, b.player_to_move);
    EXPECT_EQ(a.comment, b.comment);
    EXPECT_EQ(a.squares, b.squares);
    EXPECT_EQ(a.triangles, b.triangles);
    EXPECT_EQ(a.marks, b.marks);
    ASSERT_EQ(a.labels.size(), b.labels.size());
    for (std::size_t i = 0; i < a.labels.size(); ++i) {
        EXPECT_EQ(a.labels[i].coord, b.labels[i].coord);
        EXPECT_EQ(a.labels[i].text, b.labels[i].text);
    }
    ASSERT_EQ(a.children.size(), b.children.size());
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        ExpectSgfNodeEqual(a.children[i], b.children[i]);
    }
}

void ExpectTrajectoryRecordEqual(const TrajectoryRecord& a, const TrajectoryRecord& b) {
    EXPECT_EQ(a.schema_version, b.schema_version);
    EXPECT_EQ(a.problem_id, b.problem_id);
    EXPECT_EQ(a.input_sha256, b.input_sha256);
    EXPECT_EQ(a.manifest_sha256, b.manifest_sha256);
    EXPECT_EQ(a.resolved_polarity, b.resolved_polarity);
    EXPECT_EQ(a.survival_semantics, b.survival_semantics);
    EXPECT_EQ(a.objective_mode, b.objective_mode);
    EXPECT_EQ(a.acceptable_statuses, b.acceptable_statuses);
    EXPECT_EQ(a.goal_proving_move, b.goal_proving_move);
    EXPECT_EQ(a.status_goal_achieved, b.status_goal_achieved);
    EXPECT_EQ(a.tiebreak_optimization_completed, b.tiebreak_optimization_completed);
    EXPECT_EQ(a.all_candidates_evaluated, b.all_candidates_evaluated);
    EXPECT_EQ(a.root_optimality_confirmed, b.root_optimality_confirmed);
    EXPECT_EQ(a.stop_reason, b.stop_reason);
    EXPECT_EQ(a.history_assumption, b.history_assumption);
    EXPECT_EQ(a.framing_error, b.framing_error);
    EXPECT_EQ(a.root_candidates_enumerated, b.root_candidates_enumerated);
    EXPECT_EQ(a.legal_root_candidate_count, b.legal_root_candidate_count);

    ASSERT_EQ(a.candidates.size(), b.candidates.size());
    for (std::size_t i = 0; i < a.candidates.size(); ++i) {
        const auto& ca = a.candidates[i];
        const auto& cb = b.candidates[i];
        EXPECT_EQ(ca.move, cb.move);
        EXPECT_EQ(ca.status, cb.status);
        EXPECT_EQ(ca.evidence_level, cb.evidence_level);
        EXPECT_EQ(ca.satisfies_target, cb.satisfies_target);
        EXPECT_EQ(ca.proof_or_probe_source, cb.proof_or_probe_source);
        EXPECT_EQ(ca.visits_strict, cb.visits_strict);
        EXPECT_EQ(ca.visits_lenient, cb.visits_lenient);
        EXPECT_EQ(ca.visits_equal, cb.visits_equal);
        EXPECT_EQ(ca.is_sente_solver, cb.is_sente_solver);
        EXPECT_EQ(ca.roi_score_strict_solver, cb.roi_score_strict_solver);
        EXPECT_EQ(ca.roi_score_lenient_solver, cb.roi_score_lenient_solver);
        EXPECT_EQ(ca.roi_score_lead_solver, cb.roi_score_lead_solver);
        EXPECT_EQ(ca.missing_metric_reason, cb.missing_metric_reason);
        EXPECT_EQ(ca.pv, cb.pv);
    }

    ASSERT_EQ(a.tier2_branches.size(), b.tier2_branches.size());
    for (std::size_t i = 0; i < a.tier2_branches.size(); ++i) {
        EXPECT_EQ(a.tier2_branches[i].root_candidate, b.tier2_branches[i].root_candidate);
        EXPECT_EQ(a.tier2_branches[i].reached_plies, b.tier2_branches[i].reached_plies);
        EXPECT_EQ(a.tier2_branches[i].branch_stop_reason, b.tier2_branches[i].branch_stop_reason);
        EXPECT_EQ(a.tier2_branches[i].line, b.tier2_branches[i].line);
    }

    ASSERT_EQ(a.query_diagnostics.size(), b.query_diagnostics.size());
    for (std::size_t i = 0; i < a.query_diagnostics.size(); ++i) {
        const auto& qa = a.query_diagnostics[i];
        const auto& qb = b.query_diagnostics[i];
        EXPECT_EQ(qa.query_id, qb.query_id);
        EXPECT_EQ(qa.stage, qb.stage);
        EXPECT_EQ(qa.probe_id, qb.probe_id);
        EXPECT_EQ(qa.calibrated_komi, qb.calibrated_komi);
        EXPECT_EQ(qa.visits, qb.visits);
        EXPECT_EQ(qa.elapsed_ms, qb.elapsed_ms);
        EXPECT_EQ(qa.completion_reason, qb.completion_reason);
        EXPECT_EQ(qa.rules_overridden, qb.rules_overridden);
    }

    EXPECT_EQ(a.ko_diagnostic.involved, b.ko_diagnostic.involved);
    EXPECT_EQ(a.ko_diagnostic.first_capture_side, b.ko_diagnostic.first_capture_side);
    EXPECT_EQ(a.ko_diagnostic.first_threat_side, b.ko_diagnostic.first_threat_side);
    EXPECT_EQ(a.ko_diagnostic.approach_extra_plies, b.ko_diagnostic.approach_extra_plies);
    EXPECT_EQ(a.ko_diagnostic.exchange_delta_solver, b.ko_diagnostic.exchange_delta_solver);
}

void ExpectSolveReportEqual(const SolveReport& a, const SolveReport& b) {
    EXPECT_EQ(a.resolved_polarity, b.resolved_polarity);
    EXPECT_EQ(a.best_status, b.best_status);
    EXPECT_EQ(a.evidence_level, b.evidence_level);
    EXPECT_EQ(a.goal_proving_move, b.goal_proving_move);
    EXPECT_EQ(a.all_candidates_evaluated, b.all_candidates_evaluated);
    EXPECT_EQ(a.root_optimality_confirmed, b.root_optimality_confirmed);
    EXPECT_EQ(a.stop_reason, b.stop_reason);
    EXPECT_EQ(a.history_assumption, b.history_assumption);
    EXPECT_EQ(a.status_goal_achieved, b.status_goal_achieved);
    EXPECT_EQ(a.tiebreak_optimization_completed, b.tiebreak_optimization_completed);
    EXPECT_EQ(a.framing_error, b.framing_error);
    ExpectErrorDetailEqual(a.error_detail, b.error_detail);
    EXPECT_EQ(a.is_sente_solver, b.is_sente_solver);
    EXPECT_EQ(a.roi_score_lead_solver, b.roi_score_lead_solver);

    ASSERT_EQ(a.best_moves.size(), b.best_moves.size());
    for (std::size_t i = 0; i < a.best_moves.size(); ++i) {
        ExpectMoveEvalSummaryEqual(a.best_moves[i], b.best_moves[i]);
    }

    ASSERT_EQ(a.unresolved_moves.size(), b.unresolved_moves.size());
    for (std::size_t i = 0; i < a.unresolved_moves.size(); ++i) {
        ExpectMoveEvalSummaryEqual(a.unresolved_moves[i], b.unresolved_moves[i]);
    }

    ExpectBudgetUsageStatsEqual(a.budget_stats, b.budget_stats);

    EXPECT_EQ(a.solution_sgf.board_size, b.solution_sgf.board_size);
    EXPECT_EQ(a.solution_sgf.game_comment, b.solution_sgf.game_comment);
    ExpectSgfNodeEqual(a.solution_sgf.root, b.solution_sgf.root);

    ExpectTrajectoryRecordEqual(a.flywheel_record, b.flywheel_record);
}

class MockSolver {
public:
    explicit MockSolver(boost::asio::io_context& io) : io_(io) {}

    boost::asio::awaitable<SolveReport> async_solve(const TsumegoProblem& problem, std::stop_token st) {
        return async_solve(problem, st, nullptr);
    }

    boost::asio::awaitable<SolveReport> async_solve(
        const TsumegoProblem& problem, std::stop_token st, ISolveProgressSink* sink) {
        if (sink != nullptr) {
            sink->on_progress(SolveProgressEvent{
                .stage = SolveStage::kProblemParsed,
                .queries_used = 0,
                .total_query_budget = problem.budget.total_query_budget,
                .elapsed_ms = 0,
                .tentative_best_move = std::nullopt,
                .tentative_status = LifeStatus::kUnknown,
                .tentative_evidence = EvidenceLevel::kUnresolved,
            });
        }

        const bool cancelled = st.stop_requested();
        if (cancelled) {
            boost::asio::steady_timer drain_timer(io_);
            drain_timer.expires_after(std::chrono::milliseconds(5));
            co_await drain_timer.async_wait(boost::asio::use_awaitable);
        }

        SolveReport report = BuildMockSolveReport(cancelled);

        if (sink != nullptr) {
            sink->on_progress(SolveProgressEvent{
                .stage = SolveStage::kCompleted,
                .queries_used = 3,
                .total_query_budget = problem.budget.total_query_budget,
                .elapsed_ms = 5,
                .tentative_best_move = report.best_moves.empty()
                                           ? std::nullopt
                                           : std::optional<MoveOrPass>{report.best_moves[0].move},
                .tentative_status = report.best_status,
                .tentative_evidence = report.evidence_level,
            });
        }

        co_return report;
    }

private:
    boost::asio::io_context& io_;
};

// Negative regression double: posts kCompleted onto the executor instead of invoking it synchronously before co_return.
class BuggyDeferredCompletedSolver {
public:
    explicit BuggyDeferredCompletedSolver(boost::asio::io_context& io) : io_(io) {}

    boost::asio::awaitable<SolveReport> async_solve(const TsumegoProblem& problem, std::stop_token st) {
        return async_solve(problem, st, nullptr);
    }

    boost::asio::awaitable<SolveReport> async_solve(
        const TsumegoProblem& problem, std::stop_token st, ISolveProgressSink* sink) {
        if (sink != nullptr) {
            sink->on_progress(SolveProgressEvent{
                .stage = SolveStage::kProblemParsed,
                .queries_used = 0,
                .total_query_budget = problem.budget.total_query_budget,
                .elapsed_ms = 0,
                .tentative_best_move = std::nullopt,
                .tentative_status = LifeStatus::kUnknown,
                .tentative_evidence = EvidenceLevel::kUnresolved,
            });
        }

        const bool cancelled = st.stop_requested();
        if (cancelled) {
            boost::asio::steady_timer drain_timer(io_);
            drain_timer.expires_after(std::chrono::milliseconds(5));
            co_await drain_timer.async_wait(boost::asio::use_awaitable);
        }

        SolveReport report = BuildMockSolveReport(cancelled);

        if (sink != nullptr) {
            const SolveProgressEvent deferred_event{
                .stage = SolveStage::kCompleted,
                .queries_used = 3,
                .total_query_budget = problem.budget.total_query_budget,
                .elapsed_ms = 5,
                .tentative_best_move = report.best_moves.empty()
                                           ? std::nullopt
                                           : std::optional<MoveOrPass>{report.best_moves[0].move},
                .tentative_status = report.best_status,
                .tentative_evidence = report.evidence_level,
            };
            boost::asio::post(io_, [sink, deferred_event]() {
                sink->on_progress(deferred_event);
            });
        }

        co_return report;
    }

private:
    boost::asio::io_context& io_;
};

struct MissingThreeArgSolver {
    boost::asio::awaitable<SolveReport> async_solve(const TsumegoProblem&, std::stop_token);
};

struct MissingTwoArgSolver {
    boost::asio::awaitable<SolveReport> async_solve(const TsumegoProblem&, std::stop_token, ISolveProgressSink*);
};

struct WrongReturnSolver {
    SolveReport async_solve(const TsumegoProblem&, std::stop_token);
    SolveReport async_solve(const TsumegoProblem&, std::stop_token, ISolveProgressSink*);
};

static_assert(TsumegoSolverBackend<MockSolver>);
static_assert(TsumegoSolverBackend<BuggyDeferredCompletedSolver>);
static_assert(!TsumegoSolverBackend<MissingThreeArgSolver>);
static_assert(!TsumegoSolverBackend<MissingTwoArgSolver>);
static_assert(!TsumegoSolverBackend<WrongReturnSolver>);

class MockKataGoClient final : public IKataGoClient {
public:
    boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query, std::stop_token st) override {
        if (st.stop_requested()) {
            KataGoResult res;
            res.no_results = true;
            res.was_cancelled = true;
            co_return res;
        }
        if (query.rules != "chinese-ogs") {
            co_return tl::unexpected(EngineError{
                .code = EngineErrorCode::kRulesOverridden,
                .message = "rules overridden",
                .query_id = query.query_id,
                .actual_rules = query.rules,
            });
        }
        KataGoResult ok;
        ok.root_visits = query.max_visits;
        co_return ok;
    }
};

class RecordingSink final : public ISolveProgressSink {
public:
    explicit RecordingSink(std::atomic<bool>& destroyed_flag) : destroyed_(destroyed_flag) {}
    ~RecordingSink() override {
        destroyed_.store(true, std::memory_order_release);
    }

    void on_progress(const SolveProgressEvent& event) noexcept override {
        if (destroyed_.load(std::memory_order_acquire)) {
            callback_after_destroy.store(true, std::memory_order_release);
            return;
        }
        // Value-copy synchronously inside on_progress before passing out of strand
        copied_events.push_back(event);
        if (event.stage == SolveStage::kCompleted) {
            ++completed_count;
        }
    }

    std::vector<SolveProgressEvent> copied_events;
    int completed_count = 0;
    std::atomic<bool> callback_after_destroy{false};

private:
    std::atomic<bool>& destroyed_;
};

struct LifecycleObservation {
    SolveReport report;
    std::size_t events_at_resume = 0;
    int completed_at_resume = 0;
    std::optional<SolveStage> last_stage_at_resume;
    std::size_t events_after_drain = 0;
    int completed_after_drain = 0;
};

template <TsumegoSolverBackend Solver>
boost::asio::awaitable<LifecycleObservation> ObserveSolveLifecycle(
    boost::asio::io_context& io,
    Solver& solver,
    const TsumegoProblem& problem,
    std::stop_token st,
    RecordingSink& sink) {
    LifecycleObservation obs;
    obs.report = co_await solver.async_solve(problem, st, &sink);

    // Inspect immediately when co_await resumes (before draining any posted queue items)
    obs.events_at_resume = sink.copied_events.size();
    obs.completed_at_resume = sink.completed_count;
    if (!sink.copied_events.empty()) {
        obs.last_stage_at_resume = sink.copied_events.back().stage;
    }

    // Keep sink alive while draining remaining queued handlers to catch delayed post-return callbacks
    co_await boost::asio::post(io, boost::asio::use_awaitable);
    boost::asio::steady_timer settle_timer(io);
    settle_timer.expires_after(std::chrono::milliseconds(10));
    co_await settle_timer.async_wait(boost::asio::use_awaitable);
    co_await boost::asio::post(io, boost::asio::use_awaitable);

    obs.events_after_drain = sink.copied_events.size();
    obs.completed_after_drain = sink.completed_count;
    co_return obs;
}

bool SatisfiesLifecycleContract(
    const LifecycleObservation& obs, std::size_t final_events_after_io_run) {
    return obs.completed_at_resume == 1 &&
           obs.last_stage_at_resume == std::optional<SolveStage>{SolveStage::kCompleted} &&
           obs.events_after_drain == obs.events_at_resume &&
           obs.completed_after_drain == 1 &&
           final_events_after_io_run == obs.events_at_resume;
}

TEST(ContractConceptsTest, BitMask361WordBoundariesAndOperations) {
    BitMask361 mask;
    EXPECT_TRUE(mask.empty());
    mask.set(0);
    mask.set(63);
    mask.set(64);
    mask.set(127);
    mask.set(128);
    mask.set(360);
    mask.set(361); // out of bounds, ignored
    EXPECT_EQ(mask.count(), 6U);
    EXPECT_TRUE(mask.test(Coord{0, 0}));
    EXPECT_TRUE(mask.test(Coord{18, 18}));
    EXPECT_FALSE(mask.test(361));

    const BitMask361 full = ~BitMask361{};
    EXPECT_EQ(full.count(), 361U);
    EXPECT_EQ((full & mask), mask);
    EXPECT_EQ((mask ^ mask).count(), 0U);
}

TEST(ContractConceptsTest, SinkNullVsNonNullFullReportEquivalenceAndNormalLifecycle) {
    boost::asio::io_context io;
    MockSolver solver(io);
    TsumegoProblem problem;
    problem.to_play = Color::kBlack;

    std::stop_source ss_null;
    auto fut_null = boost::asio::co_spawn(
        io, solver.async_solve(problem, ss_null.get_token()), boost::asio::use_future);

    std::atomic<bool> sink_destroyed{false};
    auto sink = std::make_unique<RecordingSink>(sink_destroyed);
    std::stop_source ss_obs;
    auto fut_obs = boost::asio::co_spawn(
        io,
        ObserveSolveLifecycle(io, solver, problem, ss_obs.get_token(), *sink),
        boost::asio::use_future);

    io.run();

    const SolveReport r_null = fut_null.get();
    const LifecycleObservation obs = fut_obs.get();

    ExpectSolveReportEqual(r_null, obs.report);

    EXPECT_EQ(obs.completed_at_resume, 1);
    EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
    EXPECT_EQ(obs.events_after_drain, obs.events_at_resume);
    EXPECT_EQ(obs.completed_after_drain, 1);
    EXPECT_TRUE(SatisfiesLifecycleContract(obs, sink->copied_events.size()));
    EXPECT_FALSE(sink->callback_after_destroy.load(std::memory_order_acquire));

    sink.reset();
    EXPECT_TRUE(sink_destroyed.load(std::memory_order_acquire));
}

TEST(ContractConceptsTest, CancellationEmitsCompletedBeforeCoroutineResumeAndZeroAfterDrain) {
    boost::asio::io_context io;
    MockSolver solver(io);
    TsumegoProblem problem;

    std::stop_source ss_null;
    ss_null.request_stop();
    auto fut_null = boost::asio::co_spawn(
        io, solver.async_solve(problem, ss_null.get_token()), boost::asio::use_future);

    std::atomic<bool> sink_destroyed{false};
    auto sink = std::make_unique<RecordingSink>(sink_destroyed);
    std::stop_source ss_obs;
    ss_obs.request_stop();
    auto fut_obs = boost::asio::co_spawn(
        io,
        ObserveSolveLifecycle(io, solver, problem, ss_obs.get_token(), *sink),
        boost::asio::use_future);

    io.run();

    const SolveReport r_null = fut_null.get();
    const LifecycleObservation obs = fut_obs.get();

    ExpectSolveReportEqual(r_null, obs.report);
    EXPECT_EQ(obs.report.stop_reason, StopReason::kCancelled);
    EXPECT_EQ(obs.completed_at_resume, 1);
    EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
    EXPECT_EQ(obs.events_after_drain, obs.events_at_resume);
    EXPECT_EQ(obs.completed_after_drain, 1);
    EXPECT_TRUE(SatisfiesLifecycleContract(obs, sink->copied_events.size()));
    EXPECT_FALSE(sink->callback_after_destroy.load(std::memory_order_acquire));

    sink.reset();
    EXPECT_TRUE(sink_destroyed.load(std::memory_order_acquire));
}

TEST(ContractConceptsTest, DeferredCompletedRegressionDoubleIsDetectedOnNormalAndCancelPaths) {
    TsumegoProblem problem;

    for (const bool request_cancel : {false, true}) {
        boost::asio::io_context io;
        BuggyDeferredCompletedSolver buggy_solver(io);
        std::atomic<bool> sink_destroyed{false};
        auto sink = std::make_unique<RecordingSink>(sink_destroyed);

        std::stop_source ss;
        if (request_cancel) {
            ss.request_stop();
        }

        auto fut = boost::asio::co_spawn(
            io,
            ObserveSolveLifecycle(io, buggy_solver, problem, ss.get_token(), *sink),
            boost::asio::use_future);
        io.run();

        const LifecycleObservation obs = fut.get();
        EXPECT_EQ(obs.completed_at_resume, 0);
        EXPECT_NE(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
        EXPECT_EQ(obs.events_after_drain, obs.events_at_resume + 1U);
        EXPECT_EQ(obs.completed_after_drain, 1);
        EXPECT_FALSE(SatisfiesLifecycleContract(obs, sink->copied_events.size()));

        sink.reset();
        EXPECT_TRUE(sink_destroyed.load(std::memory_order_acquire));
    }
}

TEST(ContractConceptsTest, EngineClientExpectedAndRulesErrorWork) {
    boost::asio::io_context io;
    MockKataGoClient client;
    KataGoQuery query;
    query.query_id = "q_ok";

    std::stop_source ss;
    auto fut_ok = boost::asio::co_spawn(
        io, client.async_analyze(query, ss.get_token()), boost::asio::use_future);

    KataGoQuery bad_query = query;
    bad_query.query_id = "q_bad";
    bad_query.rules = "chinese";
    auto fut_err = boost::asio::co_spawn(
        io, client.async_analyze(bad_query, ss.get_token()), boost::asio::use_future);

    io.run();

    auto res_ok = fut_ok.get();
    ASSERT_TRUE(res_ok.has_value());
    EXPECT_EQ(res_ok->root_visits, 800U);

    auto res_err = fut_err.get();
    ASSERT_FALSE(res_err.has_value());
    EXPECT_EQ(res_err.error().code, EngineErrorCode::kRulesOverridden);
    EXPECT_EQ(res_err.error().actual_rules, std::optional<std::string>{"chinese"});
}

} // namespace
