#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#if !defined(_WIN32)
#include <pthread.h>
#endif
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/katago_framed_solver.hpp"
#include "solver/status_classifier.hpp"
#include "solver/tree_distiller.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {
namespace {

constexpr Coord Pt(uint8_t row, uint8_t col) noexcept {
    return Coord{row, col};
}

constexpr MoveOrPass Mv(uint8_t row, uint8_t col) noexcept {
    return MoveOrPass::from_coord(Pt(row, col));
}

// Small enclosed corner problem:
// Black target at (0,1),(1,0),(1,1) surrounded cleanly by White at (0,2),(1,2),(2,0),(2,1),(2,2)
// (ca,cb,ac,bc,cc). Closed exterior frames in ~10ms; not rule-settled at root.
TsumegoProblem BuildEnclosedCornerProblem(bool with_one_ply_kill = false) {
    TsumegoProblem p;
    p.budget.total_query_budget = 16U;
    p.budget.max_focus_queries = 4U;
    p.budget.max_tier2_queries = 6U;
    p.budget.max_fallback_queries = 4U;
    p.budget.min_candidate_visits = 30U;
    p.budget.tier2_max_plies = 2U;
    p.budget.timeout_ms = 5000U;

    if (with_one_ply_kill) {
        // Enclosed 1-liberty Black target chain at ba (0,1); White aa (0,0) captures cleanly in 1 ply.
        p.to_play = Color::kWhite;
        p.polarity = ProblemPolarity::kKill;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.optimize_sente_and_score = false;
        p.target_coord = Pt(0, 1);
        p.initial_board.black_stones.set(Pt(0, 1));
        for (const Coord c : {Pt(0, 2), Pt(1, 1), Pt(0, 3), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
            p.initial_board.white_stones.set(c);
        }
        return p;
    }

    p.to_play = Color::kBlack;
    p.polarity = ProblemPolarity::kLive;
    p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    p.target_coord = Pt(0, 1);
    for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
        p.initial_board.black_stones.set(c);
    }
    for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
        p.initial_board.white_stones.set(c);
    }
    return p;
}

class DeterministicScriptedEngine final : public IKataGoClient {
public:
    using Handler = std::function<boost::asio::awaitable<Expected<KataGoResult, EngineError>>(
        const KataGoQuery&, std::stop_token)>;

    explicit DeterministicScriptedEngine(Handler handler) : handler_(std::move(handler)) {}

    boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query, std::stop_token st) override {
        ++query_count;
        co_return co_await handler_(query, st);
    }

    std::atomic<uint32_t> query_count{0};

private:
    Handler handler_;
};

class LifecycleRecordingSink final : public ISolveProgressSink {
public:
    explicit LifecycleRecordingSink(std::atomic<bool>& destroyed_flag) : destroyed_(destroyed_flag) {}
    ~LifecycleRecordingSink() override {
        destroyed_.store(true, std::memory_order_release);
    }

    void on_progress(const SolveProgressEvent& event) noexcept override {
        if (destroyed_.load(std::memory_order_acquire)) {
            callback_after_destroy.store(true, std::memory_order_release);
            return;
        }
        // Perform synchronous value copy immediately during on_progress
        events.push_back(event);
        if (event.stage == SolveStage::kCompleted) {
            ++completed_count;
        }
    }

    std::vector<SolveProgressEvent> events;
    int completed_count = 0;
    std::atomic<bool> callback_after_destroy{false};

private:
    std::atomic<bool>& destroyed_;
};

struct ObservedLifecycle {
    SolveReport report;
    std::size_t count_at_resume = 0;
    int completed_at_resume = 0;
    std::optional<SolveStage> last_stage_at_resume;
    std::size_t count_after_drain = 0;
    int completed_after_drain = 0;
};

boost::asio::awaitable<ObservedLifecycle> RunWithLifecycleObservation(
    boost::asio::io_context& io,
    KataGoFramedSolver& solver,
    const TsumegoProblem& problem,
    std::stop_token st,
    LifecycleRecordingSink& sink) {
    ObservedLifecycle obs;
    obs.report = co_await solver.async_solve(problem, st, &sink);

    obs.count_at_resume = sink.events.size();
    obs.completed_at_resume = sink.completed_count;
    if (!sink.events.empty()) {
        obs.last_stage_at_resume = sink.events.back().stage;
    }

    // Drain any stray posted handlers while sink is still alive
    co_await boost::asio::post(io, boost::asio::use_awaitable);
    boost::asio::steady_timer settle(io);
    settle.expires_after(std::chrono::milliseconds(5));
    co_await settle.async_wait(boost::asio::use_awaitable);
    co_await boost::asio::post(io, boost::asio::use_awaitable);

    obs.count_after_drain = sink.events.size();
    obs.completed_after_drain = sink.completed_count;
    co_return obs;
}

void ExpectSgfNodeExactEqual(const SgfNode& a, const SgfNode& b) {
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
        ExpectSgfNodeExactEqual(a.children[i], b.children[i]);
    }
}

void ExpectMoveSummaryExactEqual(const MoveEvalSummary& a, const MoveEvalSummary& b) {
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

void AssertSolveReportExactEqual(const SolveReport& a, const SolveReport& b) {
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
    ASSERT_EQ(a.error_detail.has_value(), b.error_detail.has_value());
    if (a.error_detail.has_value()) {
        EXPECT_EQ(a.error_detail->field, b.error_detail->field);
        EXPECT_EQ(a.error_detail->reason, b.error_detail->reason);
        EXPECT_EQ(a.error_detail->query_id, b.error_detail->query_id);
        EXPECT_EQ(a.error_detail->actual_rules, b.error_detail->actual_rules);
    }
    EXPECT_EQ(a.is_sente_solver, b.is_sente_solver);
    EXPECT_EQ(a.roi_score_lead_solver, b.roi_score_lead_solver);

    ASSERT_EQ(a.best_moves.size(), b.best_moves.size());
    for (std::size_t i = 0; i < a.best_moves.size(); ++i) {
        ExpectMoveSummaryExactEqual(a.best_moves[i], b.best_moves[i]);
    }
    ASSERT_EQ(a.unresolved_moves.size(), b.unresolved_moves.size());
    for (std::size_t i = 0; i < a.unresolved_moves.size(); ++i) {
        ExpectMoveSummaryExactEqual(a.unresolved_moves[i], b.unresolved_moves[i]);
    }

    EXPECT_EQ(a.budget_stats.root_probe_queries, b.budget_stats.root_probe_queries);
    EXPECT_EQ(a.budget_stats.focus_and_refill_queries, b.budget_stats.focus_and_refill_queries);
    EXPECT_EQ(a.budget_stats.tier2_queries, b.budget_stats.tier2_queries);
    EXPECT_EQ(a.budget_stats.fallback_queries, b.budget_stats.fallback_queries);
    EXPECT_EQ(a.budget_stats.total_wall_ms, b.budget_stats.total_wall_ms);
    EXPECT_EQ(a.budget_stats.unchecked_candidates, b.budget_stats.unchecked_candidates);

    EXPECT_EQ(a.solution_sgf.board_size, b.solution_sgf.board_size);
    EXPECT_EQ(a.solution_sgf.game_comment, b.solution_sgf.game_comment);
    ExpectSgfNodeExactEqual(a.solution_sgf.root, b.solution_sgf.root);

    const TrajectoryRecord& fa = a.flywheel_record;
    const TrajectoryRecord& fb = b.flywheel_record;
    EXPECT_EQ(fa.schema_version, fb.schema_version);
    EXPECT_EQ(fa.problem_id, fb.problem_id);
    EXPECT_EQ(fa.input_sha256, fb.input_sha256);
    EXPECT_EQ(fa.manifest_sha256, fb.manifest_sha256);
    EXPECT_EQ(fa.resolved_polarity, fb.resolved_polarity);
    EXPECT_EQ(fa.survival_semantics, fb.survival_semantics);
    EXPECT_EQ(fa.objective_mode, fb.objective_mode);
    EXPECT_EQ(fa.acceptable_statuses, fb.acceptable_statuses);
    EXPECT_EQ(fa.goal_proving_move, fb.goal_proving_move);
    EXPECT_EQ(fa.status_goal_achieved, fb.status_goal_achieved);
    EXPECT_EQ(fa.tiebreak_optimization_completed, fb.tiebreak_optimization_completed);
    EXPECT_EQ(fa.all_candidates_evaluated, fb.all_candidates_evaluated);
    EXPECT_EQ(fa.root_optimality_confirmed, fb.root_optimality_confirmed);
    EXPECT_EQ(fa.stop_reason, fb.stop_reason);
    EXPECT_EQ(fa.history_assumption, fb.history_assumption);
    EXPECT_EQ(fa.framing_error, fb.framing_error);
    EXPECT_EQ(fa.root_candidates_enumerated, fb.root_candidates_enumerated);
    EXPECT_EQ(fa.legal_root_candidate_count, fb.legal_root_candidate_count);
    ASSERT_EQ(fa.candidates.size(), fb.candidates.size());
    for (std::size_t i = 0; i < fa.candidates.size(); ++i) {
        const auto& ca = fa.candidates[i];
        const auto& cb = fb.candidates[i];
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
    ASSERT_EQ(fa.tier2_branches.size(), fb.tier2_branches.size());
    for (std::size_t i = 0; i < fa.tier2_branches.size(); ++i) {
        EXPECT_EQ(fa.tier2_branches[i].root_candidate, fb.tier2_branches[i].root_candidate);
        EXPECT_EQ(fa.tier2_branches[i].reached_plies, fb.tier2_branches[i].reached_plies);
        EXPECT_EQ(fa.tier2_branches[i].branch_stop_reason, fb.tier2_branches[i].branch_stop_reason);
        EXPECT_EQ(fa.tier2_branches[i].line, fb.tier2_branches[i].line);
    }
    ASSERT_EQ(fa.query_diagnostics.size(), fb.query_diagnostics.size());
    for (std::size_t i = 0; i < fa.query_diagnostics.size(); ++i) {
        const auto& qa = fa.query_diagnostics[i];
        const auto& qb = fb.query_diagnostics[i];
        EXPECT_EQ(qa.query_id, qb.query_id);
        EXPECT_EQ(qa.stage, qb.stage);
        EXPECT_EQ(qa.probe_id, qb.probe_id);
        EXPECT_EQ(qa.calibrated_komi, qb.calibrated_komi);
        EXPECT_EQ(qa.visits, qb.visits);
        EXPECT_EQ(qa.elapsed_ms, qb.elapsed_ms);
        EXPECT_EQ(qa.completion_reason, qb.completion_reason);
        EXPECT_EQ(qa.rules_overridden, qb.rules_overridden);
    }
    EXPECT_EQ(fa.ko_diagnostic.involved, fb.ko_diagnostic.involved);
    EXPECT_EQ(fa.ko_diagnostic.first_capture_side, fb.ko_diagnostic.first_capture_side);
    EXPECT_EQ(fa.ko_diagnostic.first_threat_side, fb.ko_diagnostic.first_threat_side);
    EXPECT_EQ(fa.ko_diagnostic.approach_extra_plies, fb.ko_diagnostic.approach_extra_plies);
    EXPECT_EQ(fa.ko_diagnostic.exchange_delta_solver, fb.ko_diagnostic.exchange_delta_solver);
}

KataGoResult MakeAliveRootResponse(const KataGoQuery& q, MoveOrPass root_move = Mv(0, 3)) {
    KataGoResult kr;
    kr.root_visits = 400U;
    kr.root_winrate_defender = 0.98;
    kr.root_score_lead_defender = 12.0;
    std::array<float, kBoardIntersections> own{};
    own.fill(0.90f);
    kr.root_ownership_defender = own;
    if (q.moves.empty()) {
        MoveEvalInfo info;
        info.move = root_move;
        info.visits = 200U;
        info.winrate_defender = 0.98;
        info.score_lead_defender = 12.0;
        info.policy_prior = 0.70;
        info.pv = {root_move};
        info.ownership_defender = own;
        kr.move_infos.push_back(std::move(info));
    }
    return kr;
}

TEST(ProgressSinkTest, NullVsNonNullReportEquivalenceAndSlowLatestWinsConsumer) {
    const TsumegoProblem problem = BuildEnclosedCornerProblem();
    const auto ctx = AnalyzeProblemF1(problem);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(problem, *ctx, FramingConfig{});
    ASSERT_TRUE(framed.has_value());
    const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);

    // 1) Deterministic mock clock + fixed engine responses -> exact SolveReport equivalence
    auto run_solve = [&](ISolveProgressSink* sink_ptr) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q);
            });
        std::atomic<uint32_t> clock_ms{10U};
        KataGoFramedSolverOptions opts;
        opts.problem_id = "equiv-001";
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = [&clock_ms]() { return clock_ms.load(std::memory_order_relaxed); };
        KataGoFramedSolver solver(engine, opts);

        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve(problem, ss.get_token(), sink_ptr), boost::asio::use_future);
        io.run();
        return fut.get();
    };

    const SolveReport r_null = run_solve(nullptr);

    std::atomic<bool> destroyed{false};
    auto rec_sink = std::make_unique<LifecycleRecordingSink>(destroyed);
    const SolveReport r_sink = run_solve(rec_sink.get());

    AssertSolveReportExactEqual(r_null, r_sink);
    // The mock suggests da, leaving W[aa] to capture the one-liberty chain in Tier-2.
    EXPECT_EQ(r_null.best_status, LifeStatus::kDead);
    EXPECT_EQ(r_sink.best_status, LifeStatus::kDead);
    EXPECT_EQ(rec_sink->completed_count, 1);
    ASSERT_FALSE(rec_sink->events.empty());
    EXPECT_EQ(rec_sink->events.back().stage, SolveStage::kCompleted);
    EXPECT_EQ(rec_sink->events.back().tentative_status, r_sink.best_status);
    EXPECT_EQ(rec_sink->events.back().tentative_evidence, r_sink.evidence_level);

    // Zero artificial probe moves ever appear in tentative_best_move, and estimated != kRuleProven
    for (const SolveProgressEvent& ev : rec_sink->events) {
        if (ev.tentative_best_move.has_value() && !ev.tentative_best_move->is_pass()) {
            EXPECT_FALSE(art_mask.test(ev.tentative_best_move->index));
        }
        if (ev.tentative_status != LifeStatus::kUnknown) {
            EXPECT_NE(ev.tentative_evidence, EvidenceLevel::kUnresolved);
        }
    }
    rec_sink.reset();
    EXPECT_TRUE(destroyed.load(std::memory_order_acquire));

    // 2) Slow consumer off-strand using LatestWinsProgressSinkAdapter never blocks solver and receives kCompleted
    {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&io](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_await boost::asio::post(io, boost::asio::use_awaitable);
                co_return MakeAliveRootResponse(q);
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "slow-consumer-001";
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = []() { return 15U; };
        KataGoFramedSolver solver(engine, opts);

        LatestWinsProgressSinkAdapter adapter;
        std::vector<SolveProgressEvent> consumed;
        std::jthread consumer([&](std::stop_token st) {
            while (!st.stop_requested()) {
                SolveProgressEvent ev;
                if (adapter.wait_consume_latest(ev, std::chrono::milliseconds(5))) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(8)); // Slow I/O outside solver strand
                    consumed.push_back(ev);
                    if (ev.stage == SolveStage::kCompleted) {
                        break;
                    }
                } else if (adapter.completed_delivered()) {
                    break;
                }
            }
        });

        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve(problem, ss.get_token(), &adapter), boost::asio::use_future);
        io.run();
        const SolveReport rep = fut.get();
        EXPECT_EQ(rep.best_status, LifeStatus::kDead);
        consumer.join();

        EXPECT_EQ(adapter.completed_callbacks(), 1U);
        EXPECT_TRUE(adapter.completed_delivered());
        ASSERT_FALSE(consumed.empty());
        EXPECT_EQ(consumed.back().stage, SolveStage::kCompleted);
        EXPECT_LE(consumed.size(), adapter.total_callbacks());
    }
}

TEST(ProgressSinkTest, LifecycleContractAcrossRootTerminalShortCircuitCancelTimeoutAndEngineFailure) {
    // A) Root-terminal position: best_moves=[] + kRuleTerminated + 1 synchronous kCompleted
    {
        TsumegoProblem root_alive;
        root_alive.to_play = Color::kBlack;
        root_alive.polarity = ProblemPolarity::kLive;
        root_alive.target_coord = Pt(1, 2);
        for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(0, 2), Pt(0, 3), Pt(0, 4),
                              Pt(1, 0), Pt(1, 2), Pt(1, 4),
                              Pt(2, 0), Pt(2, 1), Pt(2, 2), Pt(2, 3), Pt(2, 4)}) {
            root_alive.initial_board.black_stones.set(c);
        }

        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery&, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return KataGoResult{};
            });
        KataGoFramedSolver solver(engine, KataGoFramedSolverOptions{.elapsed_ms_clock = []() { return 1U; }});

        std::atomic<bool> destroyed{false};
        auto sink = std::make_unique<LifecycleRecordingSink>(destroyed);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io,
            RunWithLifecycleObservation(io, solver, root_alive, ss.get_token(), *sink),
            boost::asio::use_future);
        io.run();
        const ObservedLifecycle obs = fut.get();

        EXPECT_EQ(engine.query_count.load(), 0U);
        EXPECT_EQ(obs.report.stop_reason, StopReason::kRuleTerminated);
        EXPECT_EQ(obs.report.best_status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(obs.report.evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_TRUE(obs.report.best_moves.empty());
        EXPECT_EQ(obs.completed_at_resume, 1);
        EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
        EXPECT_EQ(obs.count_after_drain, obs.count_at_resume);
        EXPECT_EQ(obs.completed_after_drain, 1);
        sink.reset();
        EXPECT_TRUE(destroyed.load(std::memory_order_acquire));
        EXPECT_EQ(obs.completed_after_drain, obs.completed_at_resume);
    }

    // B) Candidate rule short-circuit (1-ply kill): best_moves[0] == goal_proving_move, kRuleTerminated
    {
        const TsumegoProblem kill_1ply = BuildEnclosedCornerProblem(/*with_one_ply_kill=*/true);
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q, Mv(0, 0));
            });
        KataGoFramedSolverOptions opts;
        opts.run_tier2_verification = false;
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = []() { return 2U; };
        KataGoFramedSolver solver(engine, opts);

        std::atomic<bool> destroyed{false};
        auto sink = std::make_unique<LifecycleRecordingSink>(destroyed);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io,
            RunWithLifecycleObservation(io, solver, kill_1ply, ss.get_token(), *sink),
            boost::asio::use_future);
        io.run();
        const ObservedLifecycle obs = fut.get();

        EXPECT_EQ(obs.report.stop_reason, StopReason::kRuleTerminated);
        EXPECT_EQ(obs.report.best_status, LifeStatus::kDead);
        EXPECT_EQ(obs.report.evidence_level, EvidenceLevel::kRuleProven);
        ASSERT_FALSE(obs.report.best_moves.empty());
        EXPECT_EQ(obs.report.goal_proving_move, std::optional<MoveOrPass>{obs.report.best_moves[0].move});
        EXPECT_EQ(obs.completed_at_resume, 1);
        EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
        EXPECT_EQ(obs.count_after_drain, obs.count_at_resume);
        sink.reset();
        EXPECT_TRUE(destroyed.load());
    }

    // C) Timeout: returns kTimeout and exact 1 synchronous kCompleted
    {
        TsumegoProblem p = BuildEnclosedCornerProblem();
        p.budget.timeout_ms = 5U;

        boost::asio::io_context io;
        std::atomic<uint32_t> mock_ms{0U};
        DeterministicScriptedEngine engine(
            [&mock_ms, &io](const KataGoQuery&, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                mock_ms.store(20U, std::memory_order_release);
                co_await boost::asio::post(io, boost::asio::use_awaitable);
                KataGoResult late;
                late.no_results = true;
                late.was_cancelled = true;
                co_return late;
            });
        KataGoFramedSolverOptions opts;
        opts.elapsed_ms_clock = [&mock_ms]() { return mock_ms.load(std::memory_order_acquire); };
        KataGoFramedSolver solver(engine, opts);

        std::atomic<bool> destroyed{false};
        auto sink = std::make_unique<LifecycleRecordingSink>(destroyed);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io,
            RunWithLifecycleObservation(io, solver, p, ss.get_token(), *sink),
            boost::asio::use_future);
        io.run();
        const ObservedLifecycle obs = fut.get();

        EXPECT_EQ(obs.report.stop_reason, StopReason::kTimeout);
        EXPECT_EQ(obs.report.best_status, LifeStatus::kUnknown);
        EXPECT_EQ(obs.report.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(obs.completed_at_resume, 1);
        EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
        EXPECT_EQ(obs.count_after_drain, obs.count_at_resume);
        sink.reset();
        EXPECT_TRUE(destroyed.load());
    }

    // D) Engine failure (kRulesOverridden): voids engine path, preserves error_detail + 1 kCompleted
    {
        const TsumegoProblem p = BuildEnclosedCornerProblem();
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return tl::unexpected(EngineError{
                    .code = EngineErrorCode::kRulesOverridden,
                    .message = "KataGo overrode rules to tromp-taylor",
                    .query_id = q.query_id,
                    .actual_rules = std::string{"tromp-taylor"},
                });
            });
        KataGoFramedSolver solver(engine, KataGoFramedSolverOptions{.elapsed_ms_clock = []() { return 4U; }});

        std::atomic<bool> destroyed{false};
        auto sink = std::make_unique<LifecycleRecordingSink>(destroyed);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io,
            RunWithLifecycleObservation(io, solver, p, ss.get_token(), *sink),
            boost::asio::use_future);
        io.run();
        const ObservedLifecycle obs = fut.get();

        EXPECT_EQ(obs.report.stop_reason, StopReason::kEngineError);
        ASSERT_TRUE(obs.report.error_detail.has_value());
        EXPECT_EQ(obs.report.error_detail->actual_rules, std::optional<std::string>{"tromp-taylor"});
        EXPECT_EQ(obs.completed_at_resume, 1);
        EXPECT_EQ(obs.last_stage_at_resume, std::optional<SolveStage>{SolveStage::kCompleted});
        EXPECT_EQ(obs.count_after_drain, obs.count_at_resume);
        sink.reset();
        EXPECT_TRUE(destroyed.load());
    }

    // E) Concurrent cancellation + secondary engine error:
    // Priority arbiter selects StopReason::kCancelled over kEngineError while preserving secondary error_detail,
    // and equivalence holds between sink == nullptr and sink != nullptr!
    {
        const TsumegoProblem p = BuildEnclosedCornerProblem();
        auto run_cancel_with_engine_err = [&](ISolveProgressSink* s_ptr) {
            boost::asio::io_context io;
            std::stop_source ss;
            DeterministicScriptedEngine engine(
                [&ss, &io](const KataGoQuery& q, std::stop_token)
                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                    ss.request_stop(); // Concurrent cancel during in-flight query
                    co_await boost::asio::post(io, boost::asio::use_awaitable);
                    co_return tl::unexpected(EngineError{
                        .code = EngineErrorCode::kRulesOverridden,
                        .message = "secondary rules warning during cancel drain",
                        .query_id = q.query_id,
                        .actual_rules = std::string{"chinese"},
                    });
                });
            KataGoFramedSolver solver(
                engine, KataGoFramedSolverOptions{.elapsed_ms_clock = []() { return 9U; }});
            if (s_ptr != nullptr) {
                auto* rec = static_cast<LifecycleRecordingSink*>(s_ptr);
                auto fut = boost::asio::co_spawn(
                    io,
                    RunWithLifecycleObservation(io, solver, p, ss.get_token(), *rec),
                    boost::asio::use_future);
                io.run();
                return fut.get().report;
            }
            auto fut = boost::asio::co_spawn(
                io, solver.async_solve(p, ss.get_token()), boost::asio::use_future);
            io.run();
            return fut.get();
        };

        const SolveReport null_rep = run_cancel_with_engine_err(nullptr);

        std::atomic<bool> destroyed{false};
        auto sink = std::make_unique<LifecycleRecordingSink>(destroyed);
        const SolveReport sink_rep = run_cancel_with_engine_err(sink.get());

        AssertSolveReportExactEqual(null_rep, sink_rep);
        EXPECT_EQ(sink_rep.stop_reason, StopReason::kCancelled);
        ASSERT_TRUE(sink_rep.error_detail.has_value());
        EXPECT_EQ(sink_rep.error_detail->actual_rules, std::optional<std::string>{"chinese"});
        EXPECT_EQ(sink->completed_count, 1);
        ASSERT_FALSE(sink->events.empty());
        EXPECT_EQ(sink->events.back().stage, SolveStage::kCompleted);
        sink.reset();
        EXPECT_TRUE(destroyed.load());
    }
}

TsumegoProblem BuildTwoLibertyCornerProblem() {
    // 2-liberty enclosed corner B at (0,0),(0,1) with W wall at (0,2),(1,2),(2,0)-(2,2).
    // Frames in ~0.39s with default FramingConfig (sente_dame_enabled=true, roi=12).
    // Candidate Mv(0,3) has no 1-ply White capture; Tier-2 explores W(1,0)/W(1,1) cleanly.
    TsumegoProblem p;
    p.to_play = Color::kBlack;
    p.polarity = ProblemPolarity::kLive;
    p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    p.target_coord = Pt(0, 1);
    for (const Coord c : {Pt(0, 0), Pt(0, 1)}) {
        p.initial_board.black_stones.set(c);
    }
    for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
        p.initial_board.white_stones.set(c);
    }
    p.budget.total_query_budget = 24U;
    p.budget.max_focus_queries = 4U;
    p.budget.max_tier2_queries = 10U;
    p.budget.max_fallback_queries = 4U;
    p.budget.min_candidate_visits = 30U;
    p.budget.tier2_max_plies = 2U;
    p.budget.timeout_ms = 5000U;
    return p;
}

TEST(ProgressSinkTest, Tier2ConstraintsNeverBypassedByZeroBudgetOrFallback) {
    // 1) DepthLimit (tier2_max_plies=0) stays unresolved under both fallback=false and fallback=true.
    for (const bool enable_fb : {false, true}) {
        TsumegoProblem p = BuildEnclosedCornerProblem();
        p.budget.tier2_max_plies = 0U;
        p.budget.max_focus_queries = 0U;

        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q);
                if (q.moves.empty() && !kr.move_infos.empty()) {
                    kr.move_infos[0].pv = {Mv(0, 3), Mv(1, 3)};
                }
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = enable_fb;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);

        auto fut = boost::asio::co_spawn(
            io, solver.async_solve(p, std::stop_token{}, nullptr), boost::asio::use_future);
        io.run();
        const SolveReport rep = fut.get();

        // Candidate da (Mv(0,3)) MUST remain unresolved regardless of fallback!
        for (const MoveEvalSummary& bm : rep.best_moves) {
            EXPECT_NE(bm.move, Mv(0, 3));
        }
        const bool da_in_unresolved = std::any_of(
            rep.unresolved_moves.begin(),
            rep.unresolved_moves.end(),
            [](const MoveEvalSummary& u) { return u.move == Mv(0, 3); });
        EXPECT_TRUE(da_in_unresolved);
        EXPECT_FALSE(rep.flywheel_record.tier2_branches.empty());
        EXPECT_EQ(rep.flywheel_record.tier2_branches[0].root_candidate, Mv(0, 3));
        EXPECT_EQ(
            rep.flywheel_record.tier2_branches[0].branch_stop_reason,
            Tier2BranchStopReason::kDepthLimit);
    }

    // 2) Zero Tier-2 budget on 2-liberty corner cannot falsely promote candidate to kUnconditionalAlive.
    {
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.max_tier2_queries = 0U;
        p.budget.max_focus_queries = 0U;
        p.optimize_sente_and_score = false;

        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                if (q.moves.empty() && !kr.move_infos.empty()) {
                    kr.move_infos[0].pv = {Mv(0, 3), Mv(1, 3)};
                }
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);

        auto fut = boost::asio::co_spawn(
            io, solver.async_solve(p, std::stop_token{}, nullptr), boost::asio::use_future);
        io.run();
        const SolveReport rep = fut.get();

        EXPECT_TRUE(rep.best_moves.empty());
        ASSERT_EQ(rep.unresolved_moves.size(), 1U);
        EXPECT_EQ(rep.unresolved_moves[0].move, Mv(0, 3));
        EXPECT_EQ(rep.stop_reason, StopReason::kBudgetExhausted);
    }
}

TEST(ProgressSinkTest, FallbackBudgetExhaustionIsolatesUndispatchedMovesAndReportsBudgetExhausted) {
    TsumegoProblem p = BuildEnclosedCornerProblem();
    p.budget.max_focus_queries = 0U;
    p.budget.max_fallback_queries = 1U;

    boost::asio::io_context io;
    DeterministicScriptedEngine engine(
        [](const KataGoQuery& q, std::stop_token)
            -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult kr = MakeAliveRootResponse(q);
            kr.move_infos.clear();
            co_return kr;
        });
    KataGoFramedSolverOptions opts;
    opts.run_tier2_verification = false;
    opts.run_fallback_sweep = true;
    opts.elapsed_ms_clock = []() { return 5U; };
    KataGoFramedSolver solver(engine, opts);

    auto fut = boost::asio::co_spawn(
        io, solver.async_solve(p, std::stop_token{}, nullptr), boost::asio::use_future);
    io.run();
    const SolveReport rep = fut.get();

    EXPECT_EQ(rep.budget_stats.root_probe_queries, 2U);
    EXPECT_EQ(rep.budget_stats.fallback_queries, 1U);
    EXPECT_TRUE(rep.best_moves.empty());
    EXPECT_EQ(rep.unresolved_moves.size(), 1U);
    EXPECT_EQ(rep.stop_reason, StopReason::kBudgetExhausted);
    EXPECT_EQ(
        rep.best_moves.size() + rep.unresolved_moves.size() + rep.budget_stats.unchecked_candidates.size(),
        rep.flywheel_record.legal_root_candidate_count);
}

TEST(ProgressSinkTest, RefillEmitsProgressStageAndExportPreservesRealEvidence) {
    const TsumegoProblem p = BuildEnclosedCornerProblem();
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());

    std::atomic<bool> destroyed{false};
    LifecycleRecordingSink sink(destroyed);
    int refill_stage_seen = 0;

    boost::asio::io_context io;
    DeterministicScriptedEngine engine(
        [&](const KataGoQuery& q, std::stop_token)
            -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            if (!q.moves.empty()) {
                EXPECT_FALSE(sink.events.empty());
                if (!sink.events.empty() && sink.events.back().stage == SolveStage::kRefillAndFocus) {
                    ++refill_stage_seen;
                }
            }
            KataGoResult kr = MakeAliveRootResponse(q);
            if (q.moves.empty() && !kr.move_infos.empty()) {
                kr.move_infos[0].visits = 1U; // Trigger dual single-step refills
            }
            co_return kr;
        });
    KataGoFramedSolverOptions opts;
    opts.problem_id = "refill-export-001";
    opts.manifest_sha256 = std::string(64U, 'b');
    opts.run_tier2_verification = true;
    opts.run_fallback_sweep = false;
    opts.elapsed_ms_clock = []() { return 5U; };
    KataGoFramedSolver solver(engine, opts);

    auto fut = boost::asio::co_spawn(
        io, solver.async_solve_with_export(p, std::stop_token{}, &sink), boost::asio::use_future);
    io.run();
    const SolveWithExportResult res = fut.get();
    const SolveReport& rep = res.report();

    EXPECT_EQ(refill_stage_seen, 2);
    EXPECT_EQ(rep.budget_stats.root_probe_queries, 2U);
    EXPECT_EQ(rep.budget_stats.focus_and_refill_queries, 2U);
    ASSERT_EQ(rep.best_moves.size(), 1U);
    EXPECT_EQ(rep.best_moves[0].status, LifeStatus::kDead);
    EXPECT_EQ(rep.best_moves[0].evidence_level, EvidenceLevel::kEngineEstimated);

    // Export using indivisible SolveWithExportResult (both 4-arg and 5-arg overloads).
    const auto json_res = SerializeTrajectoryRecordJson(p, *ctx, res, "refill-export-001", std::string(64U, 'b'));
    const auto json_4arg = SerializeTrajectoryRecordJson(p, res, "refill-export-001", std::string(64U, 'b'));
    ASSERT_TRUE(json_4arg.has_value()) << json_4arg.error().reason;
    EXPECT_EQ(*json_4arg, *json_res);
    ASSERT_TRUE(json_res.has_value()) << json_res.error().reason;
    const nlohmann::json parsed = nlohmann::json::parse(*json_res);
    ASSERT_EQ(parsed.at("best_moves").size(), 1U);
    const auto& top = parsed.at("best_moves").at(0);
    EXPECT_EQ(top.at("visits_strict"), 400U);
    EXPECT_EQ(top.at("visits_lenient"), 400U);
    EXPECT_TRUE(top.at("roi_score_strict_solver").is_number());
    EXPECT_TRUE(top.at("roi_score_lenient_solver").is_number());
    EXPECT_TRUE(top.at("roi_score_lead_solver").is_number());

    ASSERT_EQ(parsed.at("query_diagnostics").size(), 4U);
    EXPECT_EQ(parsed.at("query_diagnostics").at(2).at("stage"), "focus_refill");
    EXPECT_EQ(parsed.at("query_diagnostics").at(2).at("probe_id"), "strict");
    EXPECT_EQ(parsed.at("query_diagnostics").at(2).at("max_visits_requested"), 800U);
    EXPECT_EQ(parsed.at("query_diagnostics").at(2).at("history_path").size(), 1U);
    EXPECT_FALSE(parsed.at("query_diagnostics").at(2).at("reference_state").is_null());
    EXPECT_EQ(parsed.at("query_diagnostics").at(3).at("stage"), "focus_refill");
    EXPECT_EQ(parsed.at("query_diagnostics").at(3).at("probe_id"), "lenient");
    EXPECT_EQ(parsed.at("query_diagnostics").at(3).at("history_path").size(), 1U);

    bool found_outside_roi = false;
    for (const auto& u : parsed.at("unchecked_candidates")) {
        if (u.at("move") == "ss" && u.at("reason") == "outside_roi") {
            found_outside_roi = true;
            break;
        }
    }
    EXPECT_TRUE(found_outside_roi);
}

namespace {

struct CapturedRawExchange {
    std::string query_id;
    std::string probe_id;
    std::size_t root_pre_moves_len = 0;
    std::size_t continuation_depth = 0;
    std::vector<std::string> moves;
    uint32_t root_visits = 0;
    std::optional<uint32_t> queue_ms;
    nlohmann::json move_infos = nlohmann::json::array();
};

std::string FormatMoveLabel(MoveOrPass mv) {
    if (mv.is_pass()) {
        return "pass";
    }
    const auto formatted = FormatSgfCoord(mv.to_coord());
    return formatted.has_value() ? *formatted : "invalid";
}

std::string InferProbeIdFromQueryId(const std::string& qid) {
    if (qid.find("_lenient_") != std::string::npos) return "lenient";
    if (qid.find("_equal_") != std::string::npos) return "equal";
    return "strict";
}

// A-P1-1 / R4-P1-2: Determine raw first reply relative to the actual root pre-moves length
// (never assume q.moves.empty() for kGameHistory problems).
// For child queries (!is_root_query), mi.move IS the child reply move even when mi.pv is empty
// or omits mi.move at front.
std::optional<std::string> ExtractRawFirstReply(
    bool is_root_query,
    const MoveEvalInfo& mi,
    const BitMask361* artificial_mask,
    bool* out_is_artificial) {
    if (out_is_artificial != nullptr) {
        *out_is_artificial = false;
    }
    std::optional<MoveOrPass> rep;
    if (!is_root_query) {
        if (mi.move.is_valid()) {
            rep = mi.move;
        } else if (!mi.pv.empty() && mi.pv.front().is_valid()) {
            rep = mi.pv.front();
        }
    } else {
        if (mi.pv.empty()) {
            return std::nullopt;
        }
        const std::size_t idx = (mi.pv.front() == mi.move) ? 1U : 0U;
        if (idx >= mi.pv.size() || !mi.pv[idx].is_valid()) {
            return std::nullopt;
        }
        rep = mi.pv[idx];
    }
    if (!rep.has_value()) {
        return std::nullopt;
    }
    if (out_is_artificial != nullptr && artificial_mask != nullptr && !rep->is_pass() &&
        rep->is_valid()) {
        *out_is_artificial = artificial_mask->test(rep->to_coord());
    }
    return FormatMoveLabel(*rep);
}

std::size_t RootPreMovesLen(const TsumegoProblem& p) noexcept {
    return (p.history_origin == HistoryOrigin::kGameHistory) ? p.pre_moves.size() : 0U;
}

void RecordRawExchange(
    std::vector<CapturedRawExchange>* out,
    const KataGoQuery& q,
    const KataGoResult& kr,
    std::size_t root_pre_moves_len = 0U,
    const BitMask361* artificial_mask = nullptr) {
    if (out == nullptr) {
        return;
    }
    CapturedRawExchange ex;
    ex.query_id = q.query_id;
    ex.probe_id = InferProbeIdFromQueryId(q.query_id);
    ex.root_pre_moves_len = root_pre_moves_len;
    ex.continuation_depth =
        (q.moves.size() >= root_pre_moves_len) ? (q.moves.size() - root_pre_moves_len) : 0U;
    const bool is_root_query = (q.moves.size() == root_pre_moves_len);
    for (const ColoredMove& cm : q.moves) {
        ex.moves.push_back(std::string(cm.color == Color::kBlack ? "B:" : "W:") +
                           FormatMoveLabel(cm.move));
    }
    ex.root_visits = kr.root_visits;
    ex.queue_ms = kr.queue_ms;
    for (const MoveEvalInfo& mi : kr.move_infos) {
        std::vector<std::string> pv_strs;
        for (const MoveOrPass& pm : mi.pv) {
            pv_strs.push_back(FormatMoveLabel(pm));
        }
        bool is_art_reply = false;
        const std::optional<std::string> raw_first_reply =
            ExtractRawFirstReply(is_root_query, mi, artificial_mask, &is_art_reply);
        ex.move_infos.push_back(nlohmann::json{
            {"move", FormatMoveLabel(mi.move)},
            {"visits", mi.visits},
            {"pv", pv_strs},
            {"raw_first_reply", raw_first_reply.has_value() ? nlohmann::json(*raw_first_reply)
                                                            : nlohmann::json(nullptr)},
            {"is_artificial_reply", is_art_reply},
        });
    }
    out->push_back(std::move(ex));
}

// I2: "" when the variable is not set (std::getenv itself is a C4996 deprecation error under MSVC /WX).
std::string ReadOptionalEnvVar(const char* name) {
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string text(value);
    std::free(value);
    return text;
#else
    const char* env = std::getenv(name);
    return env != nullptr ? env : "";
#endif
}

std::string QueueMsStateLabel(const std::optional<uint32_t>& qms) {
    if (!qms.has_value()) {
        return "not_recorded";
    }
    return (*qms == 0U) ? "zero_queued" : "positive_queued";
}

std::string SerializeBoardToSgfSetup(const BoardState& board, Color to_play) {
    std::string sgf = "(;FF[4]GM[1]SZ[19]PL[";
    sgf += (to_play == Color::kBlack) ? "B" : "W";
    sgf += "]";
    if (!board.black_stones.empty()) {
        sgf += "AB";
        ForEachPoint(board.black_stones, [&](uint16_t idx) {
            sgf += "[" + FormatMoveLabel(MoveOrPass{idx}) + "]";
        });
    }
    if (!board.white_stones.empty()) {
        sgf += "AW";
        ForEachPoint(board.white_stones, [&](uint16_t idx) {
            sgf += "[" + FormatMoveLabel(MoveOrPass{idx}) + "]";
        });
    }
    sgf += ")";
    return sgf;
}

nlohmann::json BuildProblemInputJson(
    const TsumegoProblem& p,
    const std::string& problem_id,
    const nlohmann::json& trace_json) {
    const std::string hist_origin =
        (p.history_origin == HistoryOrigin::kGameHistory)
            ? "kGameHistory"
            : ((p.history_origin == HistoryOrigin::kKoOnlyWithoutHistory) ? "kKoOnlyWithoutHistory"
                                                                         : "kSetupPosition");
    const std::string polarity =
        (p.polarity == ProblemPolarity::kLive)
            ? "kLive"
            : ((p.polarity == ProblemPolarity::kKill) ? "kKill" : "kAuto");
    const std::string surv =
        (p.survival_semantics == SurvivalSemantics::kLiveInZone) ? "kLiveInZone"
                                                                 : "kKeepOriginalChain";
    const std::string pref =
        (p.preference_order == LifePreferenceOrder::kSekiOverKo) ? "kSekiOverKo"
                                                                 : "kFavorableKoOverSeki";
    const std::string obj =
        (p.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) ? "kFindSatisfyingMove"
                                                                      : "kFindBestStatus";
    nlohmann::json rec{
        {"problem_id", problem_id},
        {"sgf", SerializeBoardToSgfSetup(p.initial_board, p.to_play)},
        {"history_origin", hist_origin},
        {"polarity", polarity},
        {"survival_semantics", surv},
        {"preference_order", pref},
        {"objective_mode", obj},
        {"optimize_sente_and_score", p.optimize_sente_and_score},
        {"budget", trace_json.at("effective_budget")},
    };
    if (p.target_coord.has_value()) {
        rec["target_coord"] = FormatMoveLabel(MoveOrPass::from_coord(*p.target_coord));
    }
    if (p.history_origin == HistoryOrigin::kGameHistory && p.history_base_board.has_value()) {
        rec["history_base_board"] = SerializeBoardToSgfSetup(*p.history_base_board, Color::kBlack);
        nlohmann::json pre = nlohmann::json::array();
        for (const ColoredMove& cm : p.pre_moves) {
            pre.push_back(nlohmann::json::array({cm.color == Color::kBlack ? "B" : "W",
                                                 FormatMoveLabel(cm.move)}));
        }
        rec["pre_moves"] = std::move(pre);
    }
    return rec;
}

nlohmann::json ProbeAdoptionToJson(const CandidateProbeAdoptionRecord& pa) {
    return nlohmann::json{
        {"query_id", pa.query_id},
        {"visits_source", pa.visits_source},
        {"response_location", pa.response_location},
        {"visits", pa.visits},
        {"raw_first_reply", pa.raw_first_reply.has_value() ? nlohmann::json(*pa.raw_first_reply)
                                                           : nlohmann::json(nullptr)},
        {"top_reply_is_artificial", pa.top_reply_is_artificial},
        {"secondary_artificial_ignored", pa.secondary_artificial_ignored},
        {"first_reply_source", pa.first_reply_source},
        {"effective_pv", pa.effective_pv},
        {"effective_first_reply", pa.effective_first_reply.has_value()
                                      ? nlohmann::json(*pa.effective_first_reply)
                                      : nlohmann::json(nullptr)},
        {"effective_top_reply_is_artificial", pa.effective_top_reply_is_artificial},
        {"pv_inherited", pa.pv_inherited},
        {"inherited_from_query_id", pa.inherited_from_query_id.has_value()
                                        ? nlohmann::json(*pa.inherited_from_query_id)
                                        : nlohmann::json(nullptr)},
        {"inherited_from_response_location",
         pa.inherited_from_response_location.has_value()
             ? nlohmann::json(*pa.inherited_from_response_location)
             : nlohmann::json(nullptr)},
    };
}

void MaybeAppendR4ExtraTraceAndSidecar(
    const std::string& problem_id,
    const std::string& json_line,
    const SolverStagePerfStats& perf) {
    const std::string extra_sample = ReadOptionalEnvVar("TSUMEGO_T81_R4_EXTRA_SAMPLE_OUT");
    if (!extra_sample.empty()) {
        std::ofstream ofs(extra_sample, std::ios::app | std::ios::binary);
        if (ofs) {
            ofs << json_line << "\n";
        }
    }
    const std::string extra_sidecar = ReadOptionalEnvVar("TSUMEGO_T81_R4_EXTRA_SIDECAR_OUT");
    if (!extra_sidecar.empty()) {
        std::ofstream ofs(extra_sidecar, std::ios::app | std::ios::binary);
        if (ofs) {
            for (const QueryPerfRecord& qr : perf.query_records) {
                nlohmann::json sj{
                    {"problem_id", problem_id},
                    {"query_id", qr.query_id},
                    {"budget_stage", qr.budget_stage},
                    {"exec_stage", qr.exec_stage},
                    {"probe_id", qr.probe_id},
                    {"visits", qr.visits},
                    {"elapsed_ms", qr.elapsed_ms},
                    {"queue_ms", qr.queue_ms.has_value() ? nlohmann::json(*qr.queue_ms)
                                                         : nlohmann::json(nullptr)},
                    {"queue_ms_reason", qr.queue_ms_reason},
                };
                ofs << sj.dump() << "\n";
            }
        }
    }
}

void MaybeAppendR3HandoffRecord(
    const TsumegoProblem& p,
    const nlohmann::json& trace_json,
    const KataGoFramedSolverOptions& opts,
    const SolverStagePerfStats& perf,
    const std::vector<CapturedRawExchange>& raw_exchanges) {
    const nlohmann::json problem_input = BuildProblemInputJson(p, opts.problem_id, trace_json);
    const std::string inputs_path = ReadOptionalEnvVar("TSUMEGO_T81_R4_INPUTS_OUT");
    if (!inputs_path.empty()) {
        std::ofstream ofs(inputs_path, std::ios::app | std::ios::binary);
        if (ofs) {
            ofs << problem_input.dump() << "\n";
        }
    }
    const std::string handoff_path = ReadOptionalEnvVar("TSUMEGO_T81_R3_HANDOFF_OUT");
    if (handoff_path.empty()) {
        return;
    }
    std::string run_id = ReadOptionalEnvVar("TSUMEGO_T81_RUN_ID");
    if (run_id.empty()) {
        run_id = "t81-r4-local";
    }
    nlohmann::json exchanges = nlohmann::json::array();
    for (const CapturedRawExchange& ex : raw_exchanges) {
        std::string budget_stage;
        std::string exec_stage;
        std::string qms_reason = ex.queue_ms.has_value()
                                     ? "measured_submit_to_dispatch_ms"
                                     : "not_reported_by_engine_client";
        for (const QueryPerfRecord& qr : perf.query_records) {
            if (qr.query_id == ex.query_id) {
                budget_stage = qr.budget_stage;
                exec_stage = qr.exec_stage;
                qms_reason = qr.queue_ms_reason;
                break;
            }
        }
        exchanges.push_back(nlohmann::json{
            {"query_id", ex.query_id},
            {"probe_id", ex.probe_id},
            {"budget_stage", budget_stage},
            {"exec_stage", exec_stage},
            {"root_pre_moves_len", ex.root_pre_moves_len},
            {"continuation_depth", ex.continuation_depth},
            {"moves", ex.moves},
            {"root_visits", ex.root_visits},
            {"queue_ms", ex.queue_ms.has_value() ? nlohmann::json(*ex.queue_ms)
                                                 : nlohmann::json(nullptr)},
            {"queue_ms_state", QueueMsStateLabel(ex.queue_ms)},
            {"queue_ms_reason", qms_reason},
            {"move_infos", ex.move_infos},
        });
    }
    // A-P1-2: Never broadcast a problem-level expectation label to candidates.
    // Bind each candidate strictly to runtime-observed perf.candidate_evidence records.
    std::map<std::string, const CandidateEvidenceRecord*> ev_by_move;
    for (const CandidateEvidenceRecord& crec : perf.candidate_evidence) {
        ev_by_move[FormatMoveLabel(crec.move)] = &crec;
    }
    nlohmann::json candidates = nlohmann::json::array();
    const auto ko_plies = trace_json.at("ko_diagnostic").at("approach_extra_plies");
    for (const char* section : {"best_moves", "unresolved_moves", "unchecked_candidates"}) {
        const bool is_unchecked = (std::string(section) == "unchecked_candidates");
        for (const auto& entry : trace_json.at(section)) {
            const std::string mv = entry.at("move").get<std::string>();
            nlohmann::json adopted_probes = nlohmann::json::object();
            std::string art_disp = "none";
            bool evaluated = false;
            if (!is_unchecked) {
                const auto it = ev_by_move.find(mv);
                if (it != ev_by_move.end()) {
                    const CandidateEvidenceRecord* crec = it->second;
                    evaluated = crec->evaluated;
                    art_disp = crec->artificial_dependency_disposition;
                    if (crec->strict_probe.has_value()) {
                        adopted_probes["strict"] = ProbeAdoptionToJson(*crec->strict_probe);
                    }
                    if (crec->lenient_probe.has_value()) {
                        adopted_probes["lenient"] = ProbeAdoptionToJson(*crec->lenient_probe);
                    }
                    if (crec->equal_probe.has_value()) {
                        adopted_probes["equal"] = ProbeAdoptionToJson(*crec->equal_probe);
                    }
                }
            }
            candidates.push_back(nlohmann::json{
                {"move", mv},
                {"section", section},
                {"evaluated", evaluated},
                {"status", entry.contains("status") ? entry.at("status") : nlohmann::json(nullptr)},
                {"evidence_level",
                 entry.contains("evidence_level") ? entry.at("evidence_level") : nlohmann::json(nullptr)},
                {"visits_strict",
                 entry.contains("visits_strict") ? entry.at("visits_strict") : nlohmann::json(nullptr)},
                {"visits_lenient",
                 entry.contains("visits_lenient") ? entry.at("visits_lenient") : nlohmann::json(nullptr)},
                {"visits_equal",
                 entry.contains("visits_equal") ? entry.at("visits_equal") : nlohmann::json(nullptr)},
                {"adopted_probes", std::move(adopted_probes)},
                {"artificial_dependency_disposition", art_disp},
                {"approach_extra_plies", ko_plies},
            });
        }
    }
    nlohmann::json rec{
        {"run_id", run_id},
        {"problem_id", opts.problem_id},
        {"input_sha256", trace_json.at("input_sha256")},
        {"manifest_sha256", opts.manifest_sha256},
        {"problem_input", problem_input},
        {"history_origin", static_cast<int>(p.history_origin)},
        {"to_play", p.to_play == Color::kBlack ? "B" : "W"},
        {"config",
         {
             {"total_query_budget", p.budget.total_query_budget},
             {"max_focus_queries", p.budget.max_focus_queries},
             {"max_tier2_queries", p.budget.max_tier2_queries},
             {"max_fallback_queries", p.budget.max_fallback_queries},
             {"min_candidate_visits", p.budget.min_candidate_visits},
             {"tier2_max_plies", p.budget.tier2_max_plies},
             {"timeout_ms", p.budget.timeout_ms},
             {"run_tier2_verification", opts.run_tier2_verification},
             {"run_fallback_sweep", opts.run_fallback_sweep},
             {"ko_swing_alpha", opts.framing_config.ko_swing_alpha},
             {"sente_dame_enabled", opts.framing_config.sente_dame_enabled},
         }},
        {"stop_reason", trace_json.at("stop_reason")},
        {"best_status", trace_json.at("best_status")},
        {"evidence_level", trace_json.at("evidence_level")},
        {"approach_extra_plies", ko_plies},
        {"raw_exchanges", exchanges},
        {"candidates", candidates},
    };
    std::ofstream ofs(handoff_path, std::ios::app | std::ios::binary);
    if (ofs) {
        ofs << rec.dump() << "\n";
    }
}

} // namespace

TEST(ProgressSinkTest, F5StabilityDeepeningKoWitnessAndSenteEndToEnd) {
    auto BuildSafeTenukiCornerProblem = []() {
        // Fast (~0.37s framing) enclosed 3x3 kill corner: B(0,0),(0,1) surrounded by W wall
        // at (0,2),(1,2),(2,0),(2,1),(2,2). Candidate W(0,3) settles cleanly at depth 2 with
        // principal line [W(0,3), B(1,3), W(1,0)]. Testing solver tenuki on the solver-to-move
        // prefix [W(0,3), B(1,3)] leaves critical replies B(1,0) and B(1,1) with zero 1-ply
        // Benson refutations, exercising _sente_ and _sente_ref_ end-to-end.
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.to_play = Color::kWhite;
        p.polarity = ProblemPolarity::kKill;
        p.target_coord = Pt(0, 1);
        p.optimize_sente_and_score = true;
        p.budget.total_query_budget = 40U;
        p.budget.max_focus_queries = 0U;
        p.budget.max_tier2_queries = 28U;
        p.budget.max_fallback_queries = 0U;
        p.budget.min_candidate_visits = 30U;
        p.budget.tier2_max_plies = 2U;
        p.budget.timeout_ms = 5000U;
        return p;
    };

    // A) Stability deepening + Sente determination via KataGoFramedSolver::async_solve_with_export
    auto run_stability = [&](const TsumegoProblem& p,
                             MoveOrPass cand_mv,
                             std::vector<MoveOrPass> root_pv,
                             bool converge_deep,
                             bool enable_solver_dame,
                             bool enable_framing_dame,
                             double strict_dame,
                             double lenient_dame,
                             std::optional<double> sente_ref_val,
                             uint32_t deep_visits_returned,
                             bool clear_sente_move_infos,
                             std::string problem_id,
                             std::vector<std::string>* out_query_ids = nullptr) {
        const float sign = (p.polarity == ProblemPolarity::kKill) ? -1.0f : 1.0f;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                if (out_query_ids != nullptr) {
                    out_query_ids->push_back(q.query_id);
                }
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                const bool is_sente_ref = (q.query_id.find("_sente_ref_") != std::string::npos);
                const bool is_sente =
                    !is_sente_ref && (q.query_id.find("_sente_") != std::string::npos);
                KataGoResult kr = MakeAliveRootResponse(q, cand_mv);
                if (is_sente_ref) {
                    const double v = sente_ref_val.value_or(is_len ? lenient_dame : strict_dame);
                    kr.root_ownership_defender->fill(static_cast<float>(v));
                } else if (is_sente) {
                    kr.root_ownership_defender->fill(
                        static_cast<float>(is_len ? lenient_dame : strict_dame));
                    if (clear_sente_move_infos) {
                        kr.move_infos.clear();
                    }
                } else if (is_stab || !q.moves.empty()) {
                    kr.root_visits = deep_visits_returned;
                    const float mag = converge_deep ? (is_len ? 0.85f : 0.86f) : (is_len ? 0.82f : 0.69f);
                    kr.root_ownership_defender->fill(sign * mag);
                } else {
                    const float mag =
                        (p.polarity == ProblemPolarity::kKill) ? (is_len ? 0.85f : 0.86f)
                                                               : (is_len ? 0.82f : 0.69f);
                    kr.root_ownership_defender->fill(sign * mag);
                    if (!kr.move_infos.empty()) {
                        kr.move_infos[0].visits = 200U;
                        kr.move_infos[0].ownership_defender->fill(sign * mag);
                        kr.move_infos[0].pv = root_pv;
                    }
                }
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = std::move(problem_id);
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        if (p.polarity == ProblemPolarity::kKill) {
            opts.tier2_max_replies_per_ply = 3U;
        }
        opts.framing_config.sente_dame_enabled = enable_framing_dame;
        opts.solver_config.enable_neutral_sente_dame_test = enable_solver_dame;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);

        auto fut = boost::asio::co_spawn(
            io,
            solver.async_solve_with_export(p, std::stop_token{}, nullptr),
            boost::asio::use_future);
        io.run();
        return fut.get();
    };

    auto make_stab_problem = [&](uint32_t max_t2) {
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.max_tier2_queries = max_t2;
        p.budget.max_focus_queries = 0U;
        p.budget.tier2_max_plies = 1U;
        p.optimize_sente_and_score = true;
        return p;
    };

    // 1) P1-1 negative control + P2-1 visits binding on BuildTwoLibertyCornerProblem:
    // After [B da, W ab, B tenuki], W(1,1) captures the original Black target in 1 ply,
    // so deterministic rule refutation overrides high ownership (0.90) -> is_sente_solver == false.
    // Also base=200 vs deepened=70 visits -> adopted visits_strict/visits_lenient must equal 70U (not 200U).
    const TsumegoProblem p_deep_2lib = make_stab_problem(16U);
    const SolveWithExportResult deep_2lib_res = run_stability(
        p_deep_2lib,
        Mv(0, 3),
        {Mv(0, 3)},
        true,
        true,
        true,
        0.90,
        0.90,
        std::nullopt,
        70U,
        false,
        "f5-stab-2lib-neg-001");
    const SolveReport& deep_2lib = deep_2lib_res.report();
    ASSERT_EQ(deep_2lib.best_moves.size(), 1U);
    EXPECT_EQ(deep_2lib.best_status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(deep_2lib.is_sente_solver, std::optional<bool>{false});
    ASSERT_EQ(deep_2lib.flywheel_record.candidates.size(), 1U);
    EXPECT_EQ(deep_2lib.flywheel_record.candidates[0].visits_strict, 70U);
    EXPECT_EQ(deep_2lib.flywheel_record.candidates[0].visits_lenient, 70U);
    EXPECT_FALSE(deep_2lib.flywheel_record.candidates[0].missing_metric_reason.has_value());

    // 2) Safe-tenuki positive control -> kDead + is_sente_solver == true
    const TsumegoProblem p_safe_ok = BuildSafeTenukiCornerProblem();
    const SolveWithExportResult safe_ok_res = run_stability(
        p_safe_ok,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        true,
        true,
        -0.90,
        -0.90,
        -0.90,
        400U,
        false,
        "f5-safe-sente-001");
    const SolveReport& safe_ok = safe_ok_res.report();
    ASSERT_EQ(safe_ok.best_moves.size(), 1U)
        << "stop=" << static_cast<int>(safe_ok.stop_reason)
        << " err=" << (safe_ok.error_detail ? safe_ok.error_detail->reason : "none");
    EXPECT_EQ(safe_ok.best_status, LifeStatus::kDead);
    EXPECT_EQ(safe_ok.is_sente_solver, std::optional<bool>{true});
    ASSERT_EQ(safe_ok.flywheel_record.candidates.size(), 1U);
    EXPECT_FALSE(safe_ok.flywheel_record.candidates[0].missing_metric_reason.has_value());

    const auto stab_ctx = AnalyzeProblemF1(p_safe_ok);
    ASSERT_TRUE(stab_ctx.has_value());
    const auto stab_json_res = SerializeTrajectoryRecordJson(
        p_safe_ok, *stab_ctx, safe_ok_res, "f5-safe-sente-001", std::string(64U, 'b'));
    ASSERT_TRUE(stab_json_res.has_value()) << stab_json_res.error().reason;
    const nlohmann::json stab_json = nlohmann::json::parse(*stab_json_res);
    EXPECT_EQ(stab_json.at("is_sente_solver"), true);
    EXPECT_EQ(stab_json.at("best_moves").at(0).at("visits_strict"), 200U);
    uint32_t tier2_diag_count = 0U;
    for (const auto& qd : stab_json.at("query_diagnostics")) {
        if (qd.at("stage") == "tier2") {
            ++tier2_diag_count;
        }
    }
    EXPECT_EQ(tier2_diag_count, safe_ok.budget_stats.tier2_queries);

    // 2b) Missing critical reply in root _sente_ move_infos refuted via _sente_ref_ -> gote (false)
    std::vector<std::string> sente_ref_qids;
    const SolveWithExportResult safe_ref_res = run_stability(
        p_safe_ok,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        true,
        true,
        -0.90,
        -0.90,
        -0.10,
        400U,
        true,
        "f5-sente-ref-001b",
        &sente_ref_qids);
    ASSERT_EQ(safe_ref_res.report().best_moves.size(), 1U);
    EXPECT_EQ(safe_ref_res.report().is_sente_solver, std::optional<bool>{false});
    EXPECT_TRUE(std::any_of(
        sente_ref_qids.begin(), sente_ref_qids.end(), [](const std::string& id) {
            return id.find("_sente_ref_") != std::string::npos;
        }));

    // 2c) Unverified critical reply under tight Tier-2 budget -> std::nullopt (never grants true)
    TsumegoProblem p_safe_tight = p_safe_ok;
    ASSERT_GT(safe_ok.budget_stats.tier2_queries, 2U);
    p_safe_tight.budget.max_tier2_queries = safe_ok.budget_stats.tier2_queries - 2U;
    const SolveWithExportResult safe_tight_res = run_stability(
        p_safe_tight,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        true,
        true,
        -0.90,
        -0.90,
        -0.90,
        400U,
        true,
        "f5-sente-ref-tight-001c");
    ASSERT_EQ(safe_tight_res.report().best_moves.size(), 1U);
    EXPECT_FALSE(safe_tight_res.report().is_sente_solver.has_value());

    // 2d) Gote negative control on safe tenuki -> is_sente_solver == false
    const SolveWithExportResult safe_gote_res = run_stability(
        p_safe_ok,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        true,
        true,
        -0.10,
        -0.10,
        -0.10,
        400U,
        false,
        "f5-stab-gote-002");
    ASSERT_EQ(safe_gote_res.report().best_moves.size(), 1U);
    EXPECT_EQ(safe_gote_res.report().best_status, LifeStatus::kDead);
    EXPECT_EQ(safe_gote_res.report().is_sente_solver, std::optional<bool>{false});

    // 3) Deepening fails to converge (0.69 / 0.82) -> unresolved
    const SolveWithExportResult deep_div_res = run_stability(
        p_deep_2lib,
        Mv(0, 3),
        {Mv(0, 3)},
        false,
        true,
        true,
        0.90,
        0.90,
        std::nullopt,
        400U,
        false,
        "f5-stab-div-003");
    EXPECT_TRUE(deep_div_res.report().best_moves.empty());
    EXPECT_EQ(deep_div_res.report().best_status, LifeStatus::kUnknown);

    // 4) Zero Tier-2 budget during deepening -> unresolved + kBudgetExhausted
    const TsumegoProblem p_deep_zero = make_stab_problem(0U);
    const SolveWithExportResult deep_zero_res = run_stability(
        p_deep_zero,
        Mv(0, 3),
        {Mv(0, 3)},
        true,
        true,
        true,
        0.90,
        0.90,
        std::nullopt,
        400U,
        false,
        "f5-stab-zero-004");
    EXPECT_TRUE(deep_zero_res.report().best_moves.empty());
    ASSERT_EQ(deep_zero_res.report().unresolved_moves.size(), 1U);
    EXPECT_EQ(deep_zero_res.report().stop_reason, StopReason::kBudgetExhausted);

    // 5) Strict/lenient sente dame disagreement or SolverConfig disablement (with framing dame ON)
    const SolveWithExportResult sente_disagree_res = run_stability(
        p_safe_ok,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        true,
        true,
        -0.90,
        -0.10,
        -0.90,
        400U,
        false,
        "f5-sente-disagree-005");
    ASSERT_EQ(sente_disagree_res.report().best_moves.size(), 1U);
    EXPECT_FALSE(sente_disagree_res.report().is_sente_solver.has_value());

    std::vector<std::string> disabled_qids;
    const SolveWithExportResult sente_off_res = run_stability(
        p_safe_ok,
        Mv(0, 3),
        {Mv(0, 3), Mv(1, 3)},
        true,
        false, // solver_config.enable_neutral_sente_dame_test == false
        true,  // framing_config.sente_dame_enabled == true
        -0.90,
        -0.90,
        -0.90,
        400U,
        false,
        "f5-sente-off-006",
        &disabled_qids);
    ASSERT_EQ(sente_off_res.report().best_moves.size(), 1U);
    EXPECT_FALSE(sente_off_res.report().is_sente_solver.has_value());
    EXPECT_TRUE(std::none_of(
        disabled_qids.begin(), disabled_qids.end(), [](const std::string& id) {
            return id.find("_sente_") != std::string::npos;
        }));

    // B) Genuine single-ko exchange witness via KataGoFramedSolver::async_solve_with_export
    auto build_single_ko_problem = [&](uint32_t max_t2) {
        // Compact single-ko corner (~0.38s/solve): B target {(0,1),(1,0),(1,1),(1,2)} + ko stone B(0,3).
        // Candidate Mv(0,2) captures B(0,3) leaving active simple ko at (0,3).
        TsumegoProblem p;
        p.to_play = Color::kWhite;
        p.polarity = ProblemPolarity::kKill;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.optimize_sente_and_score = false;
        p.target_coord = Pt(0, 1);
        for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2), Pt(0, 3)}) {
            p.initial_board.black_stones.set(c);
        }
        for (const Coord c : {Pt(0, 4), Pt(0, 5), Pt(1, 3), Pt(1, 4),
                              Pt(2, 0), Pt(2, 1), Pt(2, 2), Pt(2, 3)}) {
            p.initial_board.white_stones.set(c);
        }
        p.budget.total_query_budget = 24U;
        p.budget.max_focus_queries = 0U;
        p.budget.max_tier2_queries = max_t2;
        p.budget.max_fallback_queries = 0U;
        p.budget.min_candidate_visits = 30U;
        p.budget.tier2_max_plies = 1U;
        p.budget.timeout_ms = 5000U;
        return p;
    };

    auto run_ko_solve = [&](const TsumegoProblem& ko_p,
                            float ans_bg_val,
                            float base_non_target_val,
                            std::string problem_id,
                            std::vector<KataGoQuery>* captured_ko_queries = nullptr,
                            std::vector<CapturedRawExchange>* raw_out = nullptr,
                            SolverStagePerfStats* perf_out = nullptr,
                            KataGoFramedSolverOptions* opts_out = nullptr) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&, ko_p, ans_bg_val, base_non_target_val, raw_out](
                const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                if (captured_ko_queries != nullptr &&
                    (q.query_id.find("_ko_ans_") != std::string::npos ||
                     q.query_id.find("_ko_ign_") != std::string::npos)) {
                    captured_ko_queries->push_back(q);
                }
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_eq = (q.query_id.find("_equal_") != std::string::npos);
                const bool is_ans = (q.query_id.find("_ko_ans_") != std::string::npos);
                const float target_val = is_ans ? ans_bg_val : (is_eq ? -0.78f : (is_len ? 0.85f : -0.85f));
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 2));
                kr.root_ownership_defender->fill(base_non_target_val);
                for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(0, 2), Pt(0, 3),
                                      Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                    (*kr.root_ownership_defender)[MoveOrPass::from_coord(c).index] = target_val;
                }
                if (!kr.move_infos.empty()) {
                    *kr.move_infos[0].ownership_defender = *kr.root_ownership_defender;
                    kr.move_infos[0].pv = {Mv(0, 2)};
                }
                RecordRawExchange(raw_out, q, kr, RootPreMovesLen(ko_p));
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = std::move(problem_id);
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.framing_config.ko_swing_alpha = 1.0;
        opts.framing_config.sente_dame_enabled = false;
        opts.elapsed_ms_clock = []() { return 5U; };
        opts.perf_stats_out = perf_out;
        if (opts_out != nullptr) {
            *opts_out = opts;
        }
        KataGoFramedSolver solver(engine, opts);

        auto fut = boost::asio::co_spawn(
            io,
            solver.async_solve_with_export(ko_p, std::stop_token{}, nullptr),
            boost::asio::use_future);
        io.run();
        return fut.get();
    };

    // Include non-zero asymmetric surrounding wall (-0.90 on non-target ROI) to verify
    // R_ref midpoint subtraction cancels fixed surrounding territory (~5.46 instead of ~23+).
    const TsumegoProblem p_ko_ok = build_single_ko_problem(16U);
    std::vector<KataGoQuery> ko_wire_queries;
    std::vector<CapturedRawExchange> ko_raw_exchanges;
    SolverStagePerfStats ko_perf;
    KataGoFramedSolverOptions ko_opts;
    const SolveWithExportResult ko_ok_res = run_ko_solve(
        p_ko_ok, -0.78f, -0.90f, "f5-ko-ok-007", &ko_wire_queries, &ko_raw_exchanges, &ko_perf, &ko_opts);
    const SolveReport& ko_ok = ko_ok_res.report();
    ASSERT_EQ(ko_ok.best_moves.size(), 1U);
    EXPECT_EQ(ko_ok.best_status, LifeStatus::kDefenderUnfavorableKo);
    EXPECT_EQ(ko_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_TRUE(ko_ok.flywheel_record.ko_diagnostic.involved);
    EXPECT_FALSE(ko_ok.flywheel_record.ko_diagnostic.approach_extra_plies.has_value());
    ASSERT_TRUE(ko_ok.flywheel_record.ko_diagnostic.exchange_delta_solver.has_value());
    EXPECT_LT(*ko_ok.flywheel_record.ko_diagnostic.exchange_delta_solver, 10.0);

    const auto ko_ctx = AnalyzeProblemF1(p_ko_ok);
    ASSERT_TRUE(ko_ctx.has_value());
    const auto framed_ko = FrameTsumegoProblem(
        p_ko_ok, *ko_ctx, FramingConfig{.ko_swing_alpha = 1.0, .sente_dame_enabled = false});
    ASSERT_TRUE(framed_ko.has_value());
    std::set<std::string> valid_eq_tpls;
    std::set<uint32_t> valid_ans_pts;
    std::set<uint32_t> valid_ign_pts;
    const auto& eq_bank = framed_ko->probe(ProbeVariant::kEqual).ko_bank;
    for (const auto& s : eq_bank.slots) {
        if (!s.template_id.empty()) {
            valid_eq_tpls.insert(s.template_id);
        }
    }
    for (const auto& rec : eq_bank.verification_records) {
        if (rec.passed) {
            valid_ans_pts.insert(static_cast<uint32_t>(std::max(0, rec.response_branch.owner_local_points)));
            valid_ign_pts.insert(static_cast<uint32_t>(std::max(0, rec.ignore_branch.owner_local_points)));
        }
    }

    // P1-3 wire-vs-F3 template verification: _ko_ans_ and _ko_ign_ queries must replay
    // {Mv(0,2), trigger, response, actual_ko} and {Mv(0,2), trigger, resolve_ko, cashin}
    // from the same F3-verified slot (no disjoint ROI-only synthetic threats/answers).
    ASSERT_EQ(ko_wire_queries.size(), 2U);
    const KataGoQuery* wire_ans_q = nullptr;
    const KataGoQuery* wire_ign_q = nullptr;
    for (const KataGoQuery& q : ko_wire_queries) {
        if (q.query_id.find("_ko_ans_") != std::string::npos) {
            wire_ans_q = &q;
        } else if (q.query_id.find("_ko_ign_") != std::string::npos) {
            wire_ign_q = &q;
        }
    }
    ASSERT_TRUE(wire_ans_q != nullptr);
    ASSERT_TRUE(wire_ign_q != nullptr);
    ASSERT_EQ(wire_ans_q->moves.size(), 4U);
    ASSERT_EQ(wire_ign_q->moves.size(), 4U);
    EXPECT_EQ(wire_ans_q->moves[0].move, Mv(0, 2));
    EXPECT_EQ(wire_ign_q->moves[0].move, Mv(0, 2));
    EXPECT_EQ(wire_ans_q->moves[1].move, wire_ign_q->moves[1].move);
    EXPECT_EQ(wire_ans_q->moves[3].move, Mv(0, 3));
    const KoThreatSlot* matched_slot = nullptr;
    for (const auto& s : eq_bank.slots) {
        if (s.owner == Color::kBlack && MoveOrPass::from_coord(s.trigger_move) == wire_ans_q->moves[1].move &&
            MoveOrPass::from_coord(s.response_move) == wire_ans_q->moves[2].move &&
            MoveOrPass::from_coord(s.ignore_cashin_move) == wire_ign_q->moves[3].move) {
            matched_slot = &s;
            break;
        }
    }
    ASSERT_TRUE(matched_slot != nullptr);

    // P1-3 negative control: StatusClassifier rejects a mismatched framed_template_exchange slot.
    {
        StatusClassificationInput mismatch_in;
        mismatch_in.problem = &p_ko_ok;
        mismatch_in.ctx = &(*ko_ctx);
        mismatch_in.framed = &(*framed_ko);
        mismatch_in.resolved_polarity = ProblemPolarity::kKill;
        mismatch_in.candidate_move = Mv(0, 2);
        mismatch_in.tier2_settled = true;
        mismatch_in.critical_replies_verified = true;
        mismatch_in.tier2_stop_reason = Tier2BranchStopReason::kSettled;
        mismatch_in.pv = {Mv(0, 2)};
        auto make_sample = [&](ProbeVariant pv, float own_val) {
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 800U;
            ev.ownership_defender = std::array<float, kBoardIntersections>{};
            ev.ownership_defender->fill(-0.90f);
            for (const Coord c : {Pt(0, 0), Pt(0, 1), Pt(0, 2), Pt(0, 3), Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                (*ev.ownership_defender)[MoveOrPass::from_coord(c).index] = own_val;
            }
            ev.target_ownership_mean = static_cast<double>(own_val);
            ev.pv = {Mv(0, 2)};
            return ev;
        };
        mismatch_in.strict_evidence = make_sample(ProbeVariant::kStrict, -0.85f);
        mismatch_in.lenient_evidence = make_sample(ProbeVariant::kLenient, 0.85f);
        mismatch_in.equal_evidence = make_sample(ProbeVariant::kEqual, -0.78f);

        KoExchangeWitnessInput kw;
        kw.has_single_ko_witness = true;
        kw.distinct_ko_count = 1U;
        kw.first_capture_side = Color::kWhite;
        kw.first_threat_side = Color::kBlack;
        kw.exchange_delta_solver = 5.0;
        kw.unframed_ko_replay_valid = true;
        kw.ko_replay_moves = {Mv(0, 2)};
        kw.answered_branch = KoBranchSummary{
            .valid = true,
            .favorable_to_defender = false,
            .replay_moves = {MoveOrPass::from_coord(matched_slot->trigger_move),
                             MoveOrPass::from_coord(matched_slot->response_move), Mv(0, 3)},
            .summary = matched_slot->template_id + ":ans",
            .exchange_delta_solver = 5.0,
        };
        kw.ignored_branch = KoBranchSummary{
            .valid = true,
            .favorable_to_defender = false,
            .replay_moves = {MoveOrPass::from_coord(matched_slot->trigger_move),
                             wire_ign_q->moves[2].move,
                             MoveOrPass::from_coord(matched_slot->ignore_cashin_move)},
            .summary = matched_slot->template_id + ":ign",
            .exchange_delta_solver = 5.0,
        };
        kw.framed_template_exchange = FramedKoTemplateExchangeWitness{
            .equal_bank_slot_index = 0U,
            .template_id = "forged_template_id",
            .ko_resolve_move = wire_ign_q->moves[2].move,
        };
        mismatch_in.ko_witness = kw;
        const auto bad_res = ClassifyCandidateStatus(mismatch_in);
        EXPECT_EQ(bad_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(bad_res.evidence_level, EvidenceLevel::kUnresolved);
    }

    const auto ko_json_res = SerializeTrajectoryRecordJson(
        p_ko_ok, *ko_ctx, ko_ok_res, "f5-ko-ok-007", std::string(64U, 'b'));
    ASSERT_TRUE(ko_json_res.has_value()) << ko_json_res.error().reason;
    const nlohmann::json ko_json = nlohmann::json::parse(*ko_json_res);
    EXPECT_EQ(ko_json.at("ko_diagnostic").at("involved"), true);
    EXPECT_TRUE(ko_json.at("ko_diagnostic").at("approach_extra_plies").is_null());
    EXPECT_TRUE(ko_json.at("ko_diagnostic").at("exchange_delta_solver").is_number());
    ASSERT_EQ(ko_perf.candidate_evidence.size(), 1U);
    EXPECT_EQ(ko_perf.candidate_evidence[0].artificial_dependency_disposition, "none");
    ASSERT_TRUE(ko_perf.candidate_evidence[0].equal_probe.has_value());
    EXPECT_EQ(ko_perf.candidate_evidence[0].equal_probe->visits, 200U);
    EXPECT_EQ(ko_perf.candidate_evidence[0].equal_probe->visits_source, "root_move_info");
    MaybeAppendR4ExtraTraceAndSidecar(ko_opts.problem_id, *ko_json_res, ko_perf);
    MaybeAppendR3HandoffRecord(p_ko_ok, ko_json, ko_opts, ko_perf, ko_raw_exchanges);
    ASSERT_FALSE(ko_json.at("ko_diagnostic").at("answered_branch").is_null());
    ASSERT_FALSE(ko_json.at("ko_diagnostic").at("ignored_branch").is_null());
    const std::string ans_tpl =
        ko_json.at("ko_diagnostic").at("answered_branch").at("template_id").get<std::string>();
    const std::string ign_tpl =
        ko_json.at("ko_diagnostic").at("ignored_branch").at("template_id").get<std::string>();
    EXPECT_EQ(ans_tpl.find("_ko_ans_"), std::string::npos);
    EXPECT_EQ(ign_tpl.find("_ko_ign_"), std::string::npos);
    EXPECT_TRUE(valid_eq_tpls.contains(ans_tpl));
    EXPECT_TRUE(valid_eq_tpls.contains(ign_tpl));
    EXPECT_TRUE(valid_ans_pts.contains(
        ko_json.at("ko_diagnostic").at("answered_branch").at("settled_points").get<uint32_t>()));
    EXPECT_TRUE(valid_ign_pts.contains(
        ko_json.at("ko_diagnostic").at("ignored_branch").at("settled_points").get<uint32_t>()));

    uint32_t ko_tier2_diag_count = 0U;
    for (const auto& qd : ko_json.at("query_diagnostics")) {
        if (qd.at("stage") == "tier2") {
            ++ko_tier2_diag_count;
        }
    }
    EXPECT_EQ(ko_tier2_diag_count, ko_ok.budget_stats.tier2_queries);

    // Contradictory answered branch (target alive +0.85 while equal is -0.78) -> unresolved
    const SolveWithExportResult ko_bad_res =
        run_ko_solve(p_ko_ok, +0.85f, -0.90f, "f5-ko-bad-007b");
    EXPECT_TRUE(ko_bad_res.report().best_moves.empty());
    EXPECT_EQ(ko_bad_res.report().best_status, LifeStatus::kUnknown);

    // Insufficient Tier-2 budget for ko exchange branches -> remains conservatively unresolved
    const TsumegoProblem p_ko_low = build_single_ko_problem(1U);
    const SolveWithExportResult ko_no_budget_res =
        run_ko_solve(p_ko_low, -0.78f, -0.90f, "f5-ko-budget-008");
    EXPECT_TRUE(ko_no_budget_res.report().best_moves.empty());
    EXPECT_EQ(ko_no_budget_res.report().best_status, LifeStatus::kUnknown);
    EXPECT_EQ(ko_no_budget_res.report().stop_reason, StopReason::kBudgetExhausted);
}

TEST(ProgressSinkTest, PerSolveExportContextIsolationAndMissingMetadataRejection) {
    TsumegoProblem p = BuildTwoLibertyCornerProblem();
    p.budget.max_tier2_queries = 16U;
    p.budget.max_focus_queries = 0U;
    p.budget.tier2_max_plies = 1U;
    p.optimize_sente_and_score = false;
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());

    auto run_with_delay = [&](uint32_t delay_ms) {
        uint32_t clk = 1U;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                clk += delay_ms;
                KataGoResult kr = MakeAliveRootResponse(q);
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                if (q.moves.empty() && !kr.move_infos.empty()) {
                    kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                } else if (q.query_id.find("_stab_") != std::string::npos) {
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                }
                co_return kr;
            });
        boost::asio::io_context io;
        KataGoFramedSolverOptions opts;
        opts.problem_id = "ctx-iso-001";
        opts.manifest_sha256 = std::string(64U, 'c');
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = [&]() { return clk; };
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, std::stop_token{}), boost::asio::use_future);
        io.run();
        return fut.get();
    };

    const SolveWithExportResult r1 = run_with_delay(0U);
    ASSERT_TRUE(r1.has_export_context());
    auto j1_first = SerializeTrajectoryRecordJson(p, *ctx, r1, "ctx-iso-001");
    ASSERT_TRUE(j1_first.has_value()) << j1_first.error().reason;
    auto j1_4arg = SerializeTrajectoryRecordJson(p, r1, "ctx-iso-001");
    ASSERT_TRUE(j1_4arg.has_value()) << j1_4arg.error().reason;
    EXPECT_EQ(*j1_4arg, *j1_first);

    // Intervening solves with different elapsed times and > 64 subsequent solves must never
    // mutate or evict r1's immutable export context.
    const SolveWithExportResult r2 = run_with_delay(7U);
    EXPECT_NE(r2.report().budget_stats.total_wall_ms, r1.report().budget_stats.total_wall_ms);
    for (int i = 0; i < 70; ++i) {
        (void)run_with_delay(1U);
    }
    auto j1_after = SerializeTrajectoryRecordJson(p, *ctx, r1, "ctx-iso-001");
    ASSERT_TRUE(j1_after.has_value()) << j1_after.error().reason;
    EXPECT_EQ(*j1_first, *j1_after);

    const nlohmann::json p1 = nlohmann::json::parse(*j1_after);
    EXPECT_EQ(p1.at("query_diagnostics").at(0).at("elapsed_ms"), 0U);
    bool saw_frozen_tier2 = false;
    for (const auto& qd : p1.at("query_diagnostics")) {
        EXPECT_TRUE(qd.at("queue_ms").is_null());
        if (qd.at("stage") == "tier2" && !qd.at("history_path").empty()) {
            EXPECT_EQ(qd.at("max_visits_requested"), 800U);
            saw_frozen_tier2 = true;
        }
    }
    EXPECT_TRUE(saw_frozen_tier2);

    // Missing export_context must be explicitly rejected.
    const auto missing_ctx_err = SerializeTrajectoryRecordJson(TrajectoryExportInput{
        .problem = &p,
        .ctx = &(*ctx),
        .report = &r1.report(),
        .problem_id = "ctx-iso-001",
        .manifest_sha256 = std::string(64U, 'c'),
        .entered_move_selection = true,
    });
    EXPECT_FALSE(missing_ctx_err.has_value());

    // Foreign F1 ctx (White kill on same board) and mutated problem / stale hash -> rejected.
    TsumegoProblem foreign_p = p;
    foreign_p.target_coord = Pt(0, 2);
    foreign_p.polarity = ProblemPolarity::kKill;
    const auto foreign_ctx = AnalyzeProblemF1(foreign_p);
    ASSERT_TRUE(foreign_ctx.has_value());
    EXPECT_FALSE(SerializeTrajectoryRecordJson(p, *foreign_ctx, r1, "ctx-iso-001").has_value());

    TsumegoProblem changed_p = p;
    changed_p.budget.total_query_budget = 64U;
    EXPECT_FALSE(SerializeTrajectoryRecordJson(changed_p, r1, "ctx-iso-001").has_value());
    EXPECT_FALSE(SerializeTrajectoryRecordJson(TrajectoryExportInput{
                     .problem = &changed_p,
                     .report = &r1.report(),
                     .problem_id = "ctx-iso-001",
                     .input_sha256 = r1.report().flywheel_record.input_sha256,
                     .manifest_sha256 = std::string(64U, 'c'),
                 })
                     .has_value());
}

TEST(ProgressSinkTest, CancelTimingConsumesEngineTimingOrPairedNullAndProviderHook) {
    const TsumegoProblem p = BuildEnclosedCornerProblem();
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());

    auto run_cancel_case = [&](std::optional<KataGoCancelTiming> timing,
                               bool use_provider_hook,
                               const std::string& pid) {
        boost::asio::io_context io;
        std::stop_source ss;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery&, std::stop_token st)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                boost::asio::steady_timer t(io);
                t.expires_after(std::chrono::milliseconds(10));
                co_await t.async_wait(boost::asio::use_awaitable);
                ss.request_stop();
                EXPECT_TRUE(st.stop_requested());
                t.expires_after(std::chrono::milliseconds(15));
                co_await t.async_wait(boost::asio::use_awaitable);
                KataGoResult kr;
                kr.was_cancelled = true;
                kr.no_results = true;
                kr.cancel_timing = timing;
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = pid;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.elapsed_ms_clock = []() { return 1U; };
        if (use_provider_hook) {
            opts.query_cancel_timing_provider = [](const std::string&) {
                return PerQueryCancelTimings{.cancel_dispatch_ms = 1.25, .stop_confirm_ms = 3.5};
            };
        }
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token()), boost::asio::use_future);
        io.run();
        return fut.get();
    };

    // Identical problem, manifest, query path, and monotonic clock with distinct cancel timings:
    // even though SolveReport digests match, indivisible SolveWithExportResult keeps each run's
    // own per-request cancel_dispatch_ms / stop_confirm_ms isolated.
    const SolveWithExportResult res_a =
        run_cancel_case(KataGoCancelTiming{.cancel_dispatch_ms = 20.0, .stop_confirm_ms = 10.0},
                        false,
                        "cancel-same-001");
    const SolveWithExportResult res_b =
        run_cancel_case(KataGoCancelTiming{.cancel_dispatch_ms = 5.0, .stop_confirm_ms = 25.0},
                        false,
                        "cancel-same-001");
    const SolveWithExportResult res_null =
        run_cancel_case(std::nullopt, false, "cancel-same-001");
    const SolveWithExportResult res_hook =
        run_cancel_case(std::nullopt, true, "cancel-same-001");

    EXPECT_EQ(res_a.report().stop_reason, StopReason::kCancelled);
    EXPECT_EQ(res_b.report().stop_reason, StopReason::kCancelled);
    EXPECT_EQ(res_null.report().stop_reason, StopReason::kCancelled);
    const auto d_a = ComputeSolveReportDigest(res_a.report());
    const auto d_b = ComputeSolveReportDigest(res_b.report());
    const auto d_n = ComputeSolveReportDigest(res_null.report());
    ASSERT_TRUE(d_a.has_value() && d_b.has_value() && d_n.has_value());
    EXPECT_EQ(*d_a, *d_b);
    EXPECT_EQ(*d_a, *d_n);

    auto check_cancel_json = [&](const SolveWithExportResult& res,
                                 std::optional<double> exp_dispatch,
                                 std::optional<double> exp_confirm) {
        const auto j_res = SerializeTrajectoryRecordJson(p, res, "cancel-same-001");
        ASSERT_TRUE(j_res.has_value()) << j_res.error().reason;
        const nlohmann::json j = nlohmann::json::parse(*j_res);
        bool checked = false;
        for (const auto& qd : j.at("query_diagnostics")) {
            EXPECT_TRUE(qd.at("queue_ms").is_null());
            if (qd.at("completion_reason") == "cancelled") {
                if (exp_dispatch.has_value()) {
                    EXPECT_DOUBLE_EQ(qd.at("cancel_dispatch_ms").get<double>(), *exp_dispatch);
                    EXPECT_DOUBLE_EQ(qd.at("stop_confirm_ms").get<double>(), *exp_confirm);
                } else {
                    EXPECT_TRUE(qd.at("cancel_dispatch_ms").is_null());
                    EXPECT_TRUE(qd.at("stop_confirm_ms").is_null());
                }
                checked = true;
            }
        }
        EXPECT_TRUE(checked);
    };

    check_cancel_json(res_a, 20.0, 10.0);
    check_cancel_json(res_b, 5.0, 25.0);
    check_cancel_json(res_null, std::nullopt, std::nullopt);
    check_cancel_json(res_hook, 1.25, 3.5);
}

TEST(ProgressSinkTest, DeepenedRepliesArePropagatedToTier2AndTranspositionTable) {
    TsumegoProblem p = BuildTwoLibertyCornerProblem();
    p.budget.max_tier2_queries = 16U;
    p.budget.max_focus_queries = 0U;
    p.budget.tier2_max_plies = 1U;
    p.optimize_sente_and_score = false;

    auto run_case = [&](bool shallow_also_has_db, std::vector<std::vector<MoveOrPass>>* out_t2_paths) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                if (q.moves.empty()) {
                    kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    kr.move_infos[0].pv = {Mv(0, 3)};
                    if (shallow_also_has_db) {
                        kr.move_infos[0].pv.push_back(Mv(1, 3));
                    }
                } else if (is_stab) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                    MoveEvalInfo info;
                    info.move = Mv(1, 3); // Newly discovered db refutation (60 visits >= min_reply_visits)
                    info.visits = 60U;
                    info.policy_prior = 0.80;
                    info.pv = {Mv(1, 3)};
                    info.ownership_defender = kr.root_ownership_defender;
                    info.ownership_defender->fill(-0.90f);
                    kr.move_infos.push_back(std::move(info));
                } else if (q.moves.size() == 2U && q.moves.back().move == Mv(1, 3)) {
                    kr.root_ownership_defender->fill(-0.90f); // Refutes Mv(0,3) on db!
                }
                if (!is_stab && !q.moves.empty() && out_t2_paths != nullptr) {
                    std::vector<MoveOrPass> line;
                    for (const ColoredMove& cm : q.moves) {
                        line.push_back(cm.move);
                    }
                    out_t2_paths->push_back(std::move(line));
                }
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = shallow_also_has_db ? "deep-ctrl-db" : "deep-only-db";
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.tier2_max_replies_per_ply = 2U;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve(p, std::stop_token{}, nullptr), boost::asio::use_future);
        io.run();
        return fut.get();
    };

    std::vector<std::vector<MoveOrPass>> t2_only_deep;
    std::vector<std::vector<MoveOrPass>> t2_ctrl;
    const SolveReport only_deep = run_case(false, &t2_only_deep);
    const SolveReport ctrl = run_case(true, &t2_ctrl);
    EXPECT_EQ(only_deep.best_status, ctrl.best_status);
    EXPECT_EQ(only_deep.best_status, LifeStatus::kUnknown);
    EXPECT_TRUE(std::any_of(
        t2_only_deep.begin(), t2_only_deep.end(), [](const std::vector<MoveOrPass>& line) {
            return line.size() == 2U && line[0] == Mv(0, 3) && line[1] == Mv(1, 3);
        }));

    // Also verify TT lookup rejects a warm entry when newly discovered deepened reply was not checked.
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(p, *ctx, FramingConfig{});
    ASSERT_TRUE(framed.has_value());
    Tier2TranspositionTable tt;
    auto run_tt = [&](std::optional<MoveOrPass> deepened_reply) {
        boost::asio::io_context io;
        DeterministicScriptedEngine eng(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                if (q.moves.size() == 2U && q.moves.back().move == Mv(1, 3)) {
                    kr.root_ownership_defender->fill(-0.90f);
                }
                co_return kr;
            });
        auto tr_res = QueryBudgetTracker::create(p.budget);
        EXPECT_TRUE(tr_res.has_value());
        if (!tr_res) {
            return Expected<Tier2VerificationResult, BudgetTrackerError>(
                tl::unexpected(tr_res.error()));
        }
        QueryBudgetTracker& tr = *tr_res;
        EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        EXPECT_TRUE(tr.bind_framing(*framed).has_value());
        auto make_ev = [&](ProbeVariant pv) {
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 70U;
            ev.requested_max_visits = 800U;
            ev.ownership_defender = std::array<float, kBoardIntersections>{};
            ev.ownership_defender->fill(0.90f);
            ev.target_ownership_mean = 0.90;
            ev.pv = {Mv(0, 3)};
            if (deepened_reply.has_value()) {
                ev.pv.push_back(*deepened_reply);
            }
            return ev;
        };
        Tier2CandidateInput ci;
        ci.root_candidate = Mv(0, 3);
        ci.needs_verification = true;
        ci.strict_evidence = make_ev(ProbeVariant::kStrict);
        ci.lenient_evidence = make_ev(ProbeVariant::kLenient);
        if (deepened_reply.has_value()) {
            ci.extra_required_replies = {*deepened_reply};
        }
        std::array<Tier2CandidateInput, 1> arr{std::move(ci)};
        Tier2VerificationOptions topts;
        topts.check_root_unframed_rule_proof = false;
        topts.max_replies_per_ply = 2U;
        topts.elapsed_ms_clock = []() { return 5U; };
        auto fut = boost::asio::co_spawn(
            io,
            RunTier2SubtreeVerification(p, *ctx, *framed, tr, eng, arr, topts, std::stop_token{}, &tt),
            boost::asio::use_future);
        io.run();
        return fut.get();
    };
    const auto warm1 = run_tt(std::nullopt);
    ASSERT_TRUE(warm1.has_value());
    EXPECT_EQ(warm1->candidates[0].status, LifeStatus::kUnconditionalAlive);
    const auto warm2 = run_tt(Mv(1, 3));
    ASSERT_TRUE(warm2.has_value());
    EXPECT_EQ(warm2->candidates[0].status, LifeStatus::kUnknown);
}

TEST(ProgressSinkTest, SameWallTimeCrossContextSwapRejectedAndBundledExportSucceeds) {
    TsumegoProblem p = BuildTwoLibertyCornerProblem();
    p.budget.max_tier2_queries = 16U;
    p.budget.max_focus_queries = 0U;
    p.budget.tier2_max_plies = 1U;
    p.optimize_sente_and_score = false;
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());

    auto run_fixed_clock = [&](int pv_col, uint32_t max_visits_override) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                if (q.moves.empty() && !kr.move_infos.empty()) {
                    kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    kr.move_infos[0].pv = {Mv(0, 3), Mv(1, static_cast<uint8_t>(pv_col))};
                } else if (q.query_id.find("_stab_") != std::string::npos) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                }
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "cross-001";
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_fallback_sweep = false;
        opts.tier2_max_replies_per_ply = 2U;
        opts.solver_config.default_max_visits = max_visits_override;
        opts.elapsed_ms_clock = []() { return 0U; }; // Identical total_wall_ms == 0 across runs!
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, std::stop_token{}), boost::asio::use_future);
        io.run();
        return fut.get();
    };

    const SolveWithExportResult r_ab_800 = run_fixed_clock(0, 800U);
    const SolveWithExportResult r_bb_800 = run_fixed_clock(1, 800U);
    const SolveWithExportResult r_ab_1200 = run_fixed_clock(0, 1200U);

    // Bundled exports succeed for matching indivisible SolveWithExportResult bundles
    // (both 4-arg production overload and 5-arg ctx-validated overload).
    EXPECT_TRUE(SerializeTrajectoryRecordJson(p, r_ab_800, "cross-001").has_value());
    EXPECT_TRUE(SerializeTrajectoryRecordJson(p, *ctx, r_ab_800, "cross-001").has_value());
    EXPECT_TRUE(SerializeTrajectoryRecordJson(p, *ctx, r_bb_800, "cross-001").has_value());
    EXPECT_TRUE(SerializeTrajectoryRecordJson(p, *ctx, r_ab_1200, "cross-001").has_value());
}

TEST(ProgressSinkTest, ReferenceStateExportsExactD4OrientationsAndReconstructsSlots) {
    TsumegoProblem p = BuildTwoLibertyCornerProblem();
    p.budget.max_tier2_queries = 8U;
    p.budget.max_focus_queries = 0U;
    p.budget.tier2_max_plies = 1U;
    p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
    p.optimize_sente_and_score = false;
    const auto ctx = AnalyzeProblemF1(p);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(p, *ctx, FramingConfig{.sente_dame_enabled = true});
    ASSERT_TRUE(framed.has_value());

    boost::asio::io_context io;
    DeterministicScriptedEngine engine(
        [](const KataGoQuery& q, std::stop_token)
            -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            co_return MakeAliveRootResponse(q);
        });
    KataGoFramedSolverOptions opts;
    opts.problem_id = "orient-001";
    opts.manifest_sha256 = std::string(64U, 'b');
    opts.run_fallback_sweep = false;
    opts.framing_config.sente_dame_enabled = true;
    KataGoFramedSolver solver(engine, opts);
    auto fut = boost::asio::co_spawn(
        io, solver.async_solve_with_export(p, std::stop_token{}), boost::asio::use_future);
    io.run();
    const SolveWithExportResult res = fut.get();
    const auto j_res = SerializeTrajectoryRecordJson(p, *ctx, res, "orient-001");
    ASSERT_TRUE(j_res.has_value()) << j_res.error().reason;
    const nlohmann::json j = nlohmann::json::parse(*j_res);

    bool saw_nonzero_orient = false;
    bool saw_left_edge_shallow = false;
    for (const auto& qd : j.at("query_diagnostics")) {
        if (qd.at("reference_state").is_null()) {
            continue;
        }
        const ProbeVariant pv = (qd.at("probe_id") == "lenient") ? ProbeVariant::kLenient
                              : ((qd.at("probe_id") == "equal") ? ProbeVariant::kEqual
                                                                : ProbeVariant::kStrict);
        const auto& bank_slots = framed->probe(pv).ko_bank.slots;
        const auto& insts = qd.at("reference_state").at("instances");
        ASSERT_EQ(insts.size(), bank_slots.size());
        for (std::size_t i = 0; i < insts.size(); ++i) {
            const uint8_t orient = insts[i].at("orientation").get<uint8_t>();
            const std::string anchor_str = insts[i].at("anchor").get<std::string>();
            const std::string tpl_id = insts[i].at("template_id").get<std::string>();
            const bool cswap = insts[i].at("color_swapped").get<bool>();
            const auto anchor_coord = ParseSgfCoord(anchor_str);
            ASSERT_TRUE(anchor_coord.has_value()) << anchor_str;
            if (orient != 0U) {
                saw_nonzero_orient = true;
            }
            if (tpl_id == "edge_shallow_4x9" && anchor_coord->col == 0U && anchor_coord->row > 0U) {
                EXPECT_EQ(orient, 5U);
                saw_left_edge_shallow = true;
            }
            const auto recon = ReconstructKoThreatSlot(KoThreatTemplatePlacement{
                .template_id = tpl_id,
                .anchor = *anchor_coord,
                .orientation = orient,
                .color_swapped = cswap,
            });
            ASSERT_TRUE(recon.has_value()) << tpl_id;
            EXPECT_EQ(SanitizeMask(recon->footprint), SanitizeMask(bank_slots[i].footprint));
            EXPECT_EQ(recon->trigger_move, bank_slots[i].trigger_move);
            EXPECT_EQ(recon->response_move, bank_slots[i].response_move);
            EXPECT_EQ(recon->ignore_cashin_move, bank_slots[i].ignore_cashin_move);
            EXPECT_EQ(
                SanitizeMask(recon->initial_black_stones),
                SanitizeMask(bank_slots[i].initial_black_stones));
            EXPECT_EQ(
                SanitizeMask(recon->initial_white_stones),
                SanitizeMask(bank_slots[i].initial_white_stones));
        }
    }
    EXPECT_TRUE(saw_nonzero_orient);
    EXPECT_TRUE(saw_left_edge_shallow);
}

TEST(ProgressSinkTest, FallbackSweepEmitsMonotonicStages) {
    TsumegoProblem p = BuildTwoLibertyCornerProblem();
    p.budget.max_focus_queries = 0U;
    p.budget.max_fallback_queries = 2U;
    p.budget.tier2_max_plies = 1U;
    p.optimize_sente_and_score = false;

    std::atomic<bool> destroyed{false};
    LifecycleRecordingSink sink(destroyed);

    DeterministicScriptedEngine engine(
        [](const KataGoQuery& q, std::stop_token)
            -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult kr = MakeAliveRootResponse(q);
            if (q.moves.empty()) {
                kr.move_infos.clear(); // Force fallback sweep to pick up candidate
            }
            co_return kr;
        });

    boost::asio::io_context io;
    KataGoFramedSolverOptions opts;
    opts.problem_id = "fb-monotonic-001";
    opts.manifest_sha256 = std::string(64U, 'b');
    opts.run_tier2_verification = true;
    opts.run_fallback_sweep = true;
    opts.elapsed_ms_clock = []() { return 1U; };
    KataGoFramedSolver solver(engine, opts);

    auto fut = boost::asio::co_spawn(
        io, solver.async_solve_with_export(p, std::stop_token{}, &sink), boost::asio::use_future);
    io.run();
    const SolveWithExportResult res = fut.get();
    EXPECT_FALSE(res.report().best_moves.empty());
    ASSERT_FALSE(sink.events.empty());
    EXPECT_EQ(sink.events.back().stage, SolveStage::kCompleted);
    EXPECT_TRUE(std::is_sorted(
        sink.events.begin(), sink.events.end(), [](const auto& lhs, const auto& rhs) {
            return static_cast<int>(lhs.stage) < static_cast<int>(rhs.stage);
        }));
    const auto completed_count = std::count_if(
        sink.events.begin(), sink.events.end(), [](const auto& ev) {
            return ev.stage == SolveStage::kCompleted;
        });
    EXPECT_EQ(completed_count, 1);
}

TEST(ProgressSinkTest, EarlyF1FailureExportsWithNullPolarityAndUnresolvedSgfComment) {
    auto verify_early = [](const TsumegoProblem& prob,
                           StopReason expected_stop,
                           HistoryAssumption expected_ha,
                           const std::string& label,
                           bool expect_export_ok = true,
                           FramingConfig framing_cfg = FramingConfig{}) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery&, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return KataGoResult{};
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.framing_config = framing_cfg;
        opts.elapsed_ms_clock = []() { return 1U; };
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(prob, std::stop_token{}), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();

        EXPECT_EQ(engine.query_count.load(), 0U) << label;
        EXPECT_EQ(res.report().stop_reason, expected_stop) << label;
        EXPECT_EQ(res.report().history_assumption, expected_ha) << label;
        EXPECT_FALSE(res.report().resolved_polarity.has_value()) << label;
        EXPECT_FALSE(res.report().flywheel_record.resolved_polarity.has_value()) << label;
        EXPECT_TRUE(res.report().error_detail.has_value()) << label;

        const auto sgf_text = SerializeSgf(res.report().solution_sgf);
        ASSERT_TRUE(sgf_text.has_value()) << label;
        EXPECT_NE(res.report().solution_sgf.game_comment.find("polarity=unresolved"),
                  std::string::npos)
            << label;
        EXPECT_NE(res.report().solution_sgf.root.comment.find("polarity=unresolved"),
                  std::string::npos)
            << label;
        EXPECT_EQ(sgf_text->find("polarity=kLive"), std::string::npos) << label;
        EXPECT_EQ(sgf_text->find("polarity=kKill"), std::string::npos) << label;

        const auto json_res = SerializeTrajectoryRecordJson(prob, res, label);
        if (expect_export_ok) {
            ASSERT_TRUE(json_res.has_value()) << label << ": " << json_res.error().reason;
            const nlohmann::json j = nlohmann::json::parse(*json_res);
            EXPECT_TRUE(j.at("resolved_polarity").is_null()) << label;
            EXPECT_FALSE(j.at("error_detail").is_null()) << label;
        } else {
            EXPECT_FALSE(json_res.has_value()) << label;
            if (!json_res.has_value()) {
                EXPECT_EQ(json_res.error().field, "effective_budget") << label;
            }
        }
    };

    for (const ProblemPolarity pol :
         {ProblemPolarity::kAuto, ProblemPolarity::kLive, ProblemPolarity::kKill}) {
        const Color consistent_mover =
            (pol == ProblemPolarity::kKill) ? Color::kWhite : Color::kBlack;

        // 1) kIncompleteHistory (kKoOnlyWithoutHistory)
        {
            TsumegoProblem ko_only;
            ko_only.to_play = consistent_mover;
            ko_only.polarity = pol;
            ko_only.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
            ko_only.target_coord = Pt(0, 1);
            ko_only.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
            ko_only.initial_ko_point = Pt(0, 3);
            for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1), Pt(1, 2)}) {
                ko_only.initial_board.black_stones.set(c);
            }
            for (const Coord c : {Pt(0, 2), Pt(0, 4), Pt(0, 5), Pt(1, 3), Pt(1, 4),
                                  Pt(2, 0), Pt(2, 1), Pt(2, 2), Pt(2, 3)}) {
                ko_only.initial_board.white_stones.set(c);
            }
            verify_early(ko_only, StopReason::kIncompleteHistory,
                         HistoryAssumption::kIncompleteKoOnly, "early-ko-only");
        }

        // 2) kInvalidHistory (kGameHistory pre_moves replay layout mismatch -> keeps kFreshSetup)
        {
            TsumegoProblem bad_hist = BuildEnclosedCornerProblem();
            bad_hist.to_play = consistent_mover;
            bad_hist.polarity = pol;
            bad_hist.history_origin = HistoryOrigin::kGameHistory;
            bad_hist.history_base_board = BoardState{};
            bad_hist.pre_moves = {
                ColoredMove{.color = Color::kBlack, .move = Mv(0, 0)},
                ColoredMove{.color = Color::kWhite, .move = Mv(0, 2)},
            };
            verify_early(bad_hist, StopReason::kInvalidHistory,
                         HistoryAssumption::kFreshSetup, "early-invalid-history");
        }

        // 3) kAmbiguousGoal (two-color ambiguous board without target)
        {
            TsumegoProblem amb;
            amb.initial_board.black_stones.set(Pt(1, 1));
            amb.initial_board.white_stones.set(Pt(17, 17));
            amb.to_play = Color::kBlack;
            amb.polarity = pol;
            verify_early(amb, StopReason::kAmbiguousGoal,
                         HistoryAssumption::kFreshSetup, "early-ambiguous-goal");
        }
    }

    // 4) Pre-F1 out-of-bounds budget preserves raw kInvalidProblemConfig report (unclamped)
    // while SerializeTrajectoryRecordJson refuses schema-violating effective_budget.
    {
        TsumegoProblem bad_budget = BuildEnclosedCornerProblem();
        bad_budget.polarity = ProblemPolarity::kLive;
        bad_budget.budget.total_query_budget = 65U;
        verify_early(bad_budget, StopReason::kInvalidProblemConfig,
                     HistoryAssumption::kFreshSetup, "early-invalid-budget", false);
    }

    // 5) Pre-F1 invalid framing config with schema-valid budget exports cleanly with null polarity
    // and SGF polarity=unresolved.
    {
        FramingConfig bad_framing;
        bad_framing.ko_swing_alpha = 0.0;
        for (const ProblemPolarity pol : {ProblemPolarity::kAuto, ProblemPolarity::kLive}) {
            TsumegoProblem p = BuildEnclosedCornerProblem();
            p.polarity = pol;
            verify_early(p, StopReason::kInvalidProblemConfig, HistoryAssumption::kFreshSetup,
                         "early-invalid-framing", true, bad_framing);
        }
    }
}

TEST(ProgressSinkTest, TemplateSetVersionValidationRejectsUnsupportedVersionsBeforeDispatch) {
    // Mid-edge top enclosed problem (`mid_edge_ja`): compact framing produces `corner_ko_*` slots.
    TsumegoProblem p;
    p.to_play = Color::kBlack;
    p.polarity = ProblemPolarity::kLive;
    p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    p.optimize_sente_and_score = false;
    p.target_coord = Pt(0, 9);
    p.initial_board.black_stones.set(Pt(0, 9));
    for (const Coord c : {Pt(0, 7), Pt(1, 7), Pt(1, 8), Pt(1, 9), Pt(1, 10), Pt(0, 10)}) {
        p.initial_board.white_stones.set(c);
    }
    p.budget.total_query_budget = 8U;
    p.budget.max_focus_queries = 0U;
    p.budget.max_tier2_queries = 0U;
    p.budget.max_fallback_queries = 0U;
    p.budget.min_candidate_visits = 30U;

    const auto run_with_config = [&](const FramingConfig& framing_cfg,
                                     const std::string& label) -> std::pair<uint32_t, SolveWithExportResult> {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q);
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.framing_config = framing_cfg;
        opts.run_tier2_verification = false;
        opts.run_fallback_sweep = false;
        opts.elapsed_ms_clock = []() { return 1U; };
        KataGoFramedSolver solver(engine, opts);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, std::stop_token{}), boost::asio::use_future);
        io.run();
        return {engine.query_count.load(), fut.get()};
    };

    const auto expect_valid_v2 = [&](const FramingConfig& cfg, const std::string& label) {
        const auto [queries, res] = run_with_config(cfg, label);
        EXPECT_GE(queries, 2U) << label;
        EXPECT_NE(res.report().stop_reason, StopReason::kInvalidProblemConfig) << label;
        const auto exported = SerializeTrajectoryRecordJson(p, res, label, std::string(64U, 'b'));
        ASSERT_TRUE(exported.has_value()) << label << ": " << exported.error().reason;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        ASSERT_FALSE(j.at("query_diagnostics").empty()) << label;
        bool saw_compact_slot = false;
        for (const auto& qd : j.at("query_diagnostics")) {
            if (!qd.at("reference_state").is_null()) {
                EXPECT_EQ(
                    qd.at("reference_state").at("template_set_version").get<std::string>(),
                    "v2-compact")
                    << label;
                for (const auto& inst : qd.at("reference_state").at("instances")) {
                    if (inst.at("template_id").get<std::string>().rfind("corner_ko_", 0) == 0) {
                        saw_compact_slot = true;
                    }
                }
            }
        }
        EXPECT_TRUE(saw_compact_slot) << label;
    };

    // 1. Default FramingConfig ("v2-compact") succeeds and exports v2-compact reference_state.
    expect_valid_v2(FramingConfig{}, "tpl-default-v2");

    // 2. Explicit pre_blind manifest "v2-compact" succeeds cleanly.
    const auto explicit_v2_cfg = LoadFramingConfigFromManifestJson(R"({
        "freeze_stage": "pre_blind",
        "solver_config": {
            "max_roi_area": 64,
            "komi_alpha": 0.55,
            "ko_swing_alpha": 2.0,
            "sente_dame_enabled": true,
            "closed_roi_margin": 2,
            "semi_open_roi_margin_min": 3,
            "semi_open_roi_margin_max": 4,
            "allow_until_depth": 1000000000,
            "ko_threat_template_set_version": "v2-compact"
        }
    })");
    ASSERT_TRUE(explicit_v2_cfg.has_value()) << explicit_v2_cfg.error().message;
    expect_valid_v2(*explicit_v2_cfg, "tpl-explicit-v2");

    // 3. Unsupported versions (v1-mvp, v1-frozen, other, empty) must be rejected before ANY query dispatch.
    for (const std::string_view bad_ver : {"v1-mvp", "v1-frozen", "other", ""}) {
        FramingConfig bad_cfg;
        bad_cfg.ko_threat_template_set_version = std::string(bad_ver);
        const auto [queries, res] = run_with_config(bad_cfg, "tpl-bad-" + std::string(bad_ver));
        EXPECT_EQ(queries, 0U) << bad_ver;
        EXPECT_EQ(res.report().stop_reason, StopReason::kInvalidProblemConfig) << bad_ver;
        EXPECT_FALSE(res.report().resolved_polarity.has_value()) << bad_ver;
        ASSERT_TRUE(res.report().error_detail.has_value()) << bad_ver;
        EXPECT_EQ(res.report().error_detail->field, "framing_config") << bad_ver;

        const auto exported = SerializeTrajectoryRecordJson(
            p, res, "tpl-bad-" + std::string(bad_ver), std::string(64U, 'b'));
        ASSERT_TRUE(exported.has_value()) << bad_ver << ": " << exported.error().reason;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        EXPECT_TRUE(j.at("resolved_polarity").is_null()) << bad_ver;
        EXPECT_TRUE(j.at("query_diagnostics").empty()) << bad_ver;
    }
}

namespace {

TsumegoProblem BuildLongHistoryPerfProblem(std::size_t target_plies) {
    TsumegoProblem p = BuildEnclosedCornerProblem();
    p.history_origin = HistoryOrigin::kGameHistory;
    BoardState base;
    // Small base corner surrounding black target at (0,1),(1,0),(1,1)
    for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
        base.black_stones.set(c);
    }
    for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
        base.white_stones.set(c);
    }
    SyncPositionHash(base);
    p.history_base_board = base;

    auto hist = BoardHistory::from_setup(base, Color::kBlack);
    if (!hist.has_value()) {
        return p;
    }
    // Play alternating moves far from the corner plus periodic captures to populate ever_occupied_or_played_
    // and unique_layouts_, keeping the corner itself untouched.
    std::vector<ColoredMove> pre;
    std::vector<Coord> filler;
    for (uint8_t r = 10; r < 19; ++r) {
        for (uint8_t c = 0; c < 19; ++c) {
            filler.push_back(Pt(r, c));
        }
    }
    std::size_t idx = 0;
    while (pre.size() + 1U < target_plies && idx < filler.size()) {
        const Color side = hist->to_play();
        const MoveOrPass mv = MoveOrPass::from_coord(filler[idx++]);
        if (hist->play(mv).has_value()) {
            pre.push_back(ColoredMove{.color = side, .move = mv});
        }
    }
    // Ensure it ends with Black to play so p.to_play matches the corner problem.
    if (hist->to_play() != Color::kBlack) {
        if (hist->play(MoveOrPass::pass()).has_value()) {
            pre.push_back(ColoredMove{.color = Color::kWhite, .move = MoveOrPass::pass()});
        }
    }
    p.pre_moves = pre;
    p.initial_board = hist->board();
    p.to_play = hist->to_play();
    return p;
}

void PrintPerfRow(const char* scenario, const SolverStagePerfStats& s, uint64_t bh_replay_us) {
    auto pstage = [](const char* name, const StagePerfCounters& c) {
        std::cout << "  " << name
                  << " wall_us=" << c.wall_us
                  << " cpu_us=" << c.thread_cpu_us
                  << " q=" << c.queries
                  << " v=" << c.visits
                  << " qms=" << c.queue_ms << "\n";
    };
    std::cout << "[PERF] scenario=" << scenario
              << " bh_replay_us=" << bh_replay_us
              << " tt_hits=" << s.tt_hits
              << " tt_misses=" << s.tt_misses
              << " f1_calls=" << s.f1_analyze_calls << "\n";
    pstage("root_rule_check", s.root_rule_check);
    pstage("framing", s.framing);
    pstage("tier1_probes", s.tier1_probes);
    pstage("stability_deepening", s.stability_deepening);
    pstage("tier2_verification", s.tier2_verification);
    pstage("classification_and_ko_sente", s.classification_and_ko_sente);
    pstage("fallback_sweep", s.fallback_sweep);
    pstage("ranking_and_distill", s.ranking_and_distill);
}

} // namespace

TEST(ProgressSinkTest, T81StagePerfBaselineAndHistoryReplay) {
    auto run_perf = [&](const char* label, const TsumegoProblem& prob, bool ko_flip_mode, uint32_t repeats = 1U) {
        SolverStagePerfStats stats;
        uint64_t bh_replay_us = 0;
        if (prob.history_origin == HistoryOrigin::kGameHistory && prob.history_base_board.has_value()) {
            const auto t0 = std::chrono::steady_clock::now();
            for (uint32_t r = 0; r < 5U; ++r) {
                auto h = BoardHistory::from_game_replay(*prob.history_base_board, prob.pre_moves);
                ASSERT_TRUE(h.has_value());
                const auto lm = h->legal_moves();
                const uint64_t th = h->tt_hash(42ULL);
                EXPECT_FALSE(lm.empty());
                EXPECT_NE(th, 0ULL);
            }
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
            bh_replay_us = static_cast<uint64_t>(us / 5);
        }

        for (uint32_t i = 0; i < repeats; ++i) {
            boost::asio::io_context io;
            DeterministicScriptedEngine engine(
                [ko_flip_mode](const KataGoQuery& q, std::stop_token)
                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                    KataGoResult kr = MakeAliveRootResponse(q);
                    kr.queue_ms = 0U;
                    if (ko_flip_mode) {
                        const bool is_strict = (q.query_id.find("strict") != std::string::npos);
                        const bool is_lenient = (q.query_id.find("lenient") != std::string::npos);
                        std::array<float, kBoardIntersections> own{};
                        own.fill(is_strict ? -0.95f : (is_lenient ? 0.95f : 0.1f));
                        kr.root_ownership_defender = own;
                        for (auto& mi : kr.move_infos) {
                            mi.ownership_defender = own;
                        }
                    }
                    co_return kr;
                });
            KataGoFramedSolverOptions opts;
            opts.problem_id = std::string("perf-") + label;
            opts.run_tier2_verification = true;
            opts.run_fallback_sweep = false;
            opts.perf_stats_out = &stats;
            KataGoFramedSolver solver(engine, opts);
            std::stop_source ss;
            auto fut = boost::asio::co_spawn(
                io, solver.async_solve_with_export(prob, ss.get_token(), nullptr), boost::asio::use_future);
            io.run();
            const auto res = fut.get();
            EXPECT_TRUE(res.has_export_context());
        }
        PrintPerfRow(label, stats, bh_replay_us);
    };

    const TsumegoProblem setup_p = BuildEnclosedCornerProblem();
    run_perf("pure_setup", setup_p, false);
    run_perf("ko_flip_setup", setup_p, true);

    const TsumegoProblem hist_p = BuildLongHistoryPerfProblem(160U);
    ASSERT_EQ(hist_p.history_origin, HistoryOrigin::kGameHistory);
    ASSERT_GE(hist_p.pre_moves.size(), 150U);
    run_perf("long_history_160", hist_p, false);

    // Direct BoardHistory replay timing including captures and ko cycles (200 plies x 5 reps)
    {
        BoardState base;
        // Build a small ko/capture arena in rows 10..18
        BoardHistory hist = *BoardHistory::from_setup(base, Color::kBlack);
        std::vector<ColoredMove> seq;
        // Alternate stones & captures around row 12..18
        std::vector<Coord> pts;
        for (uint8_t r = 10; r < 19; ++r) {
            for (uint8_t c = 0; c < 19; ++c) {
                pts.push_back(Pt(r, c));
            }
        }
        // Seed a capture: W surrounded by B
        const std::vector<ColoredMove> seeded = {
            {Color::kBlack, Mv(12, 1)}, {Color::kWhite, Mv(12, 2)},
            {Color::kBlack, Mv(11, 2)}, {Color::kWhite, Mv(18, 18)},
            {Color::kBlack, Mv(13, 2)}, {Color::kWhite, Mv(18, 17)},
            {Color::kBlack, Mv(12, 3)}, // captures W(12,2)!
        };
        for (const auto& cm : seeded) {
            ASSERT_TRUE(hist.play(cm).has_value());
            seq.push_back(cm);
        }
        for (std::size_t i = 0; i < pts.size() && seq.size() < 160U; ++i) {
            const Coord c = pts[i];
            if (c.row == 12 && c.col == 2) continue;
            if (c.row >= 11 && c.row <= 13 && c.col >= 1 && c.col <= 3) continue;
            if (c.row == 18 && c.col >= 17) continue;
            const Color side = hist.to_play();
            if (hist.play(MoveOrPass::from_coord(c)).has_value()) {
                seq.push_back(ColoredMove{side, MoveOrPass::from_coord(c)});
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        for (int rep = 0; rep < 5; ++rep) {
            auto r = BoardHistory::from_game_replay(base, seq);
            ASSERT_TRUE(r.has_value());
            const auto lm = r->legal_moves();
            EXPECT_FALSE(lm.empty());
        }
        const auto avg_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count() /
                            5;
        std::cout << "[PERF] scenario=board_history_replay_160_with_capture avg_us=" << avg_us
                  << " plies=" << seq.size() << "\n";
    }
}

namespace {

void VerifyLedgerPartition(const nlohmann::json& j) {
    ASSERT_TRUE(j.at("entered_move_selection").get<bool>());
    ASSERT_TRUE(j.at("root_candidates_enumerated").get<bool>());
    const std::size_t u_count = j.at("legal_root_candidate_count").get<std::size_t>();
    std::set<std::string> seen;
    std::size_t total = 0;
    for (const char* key : {"best_moves", "unresolved_moves", "unchecked_candidates"}) {
        for (const auto& entry : j.at(key)) {
            const std::string mv = entry.at("move").get<std::string>();
            EXPECT_TRUE(seen.insert(mv).second) << "duplicate move " << mv << " in " << key;
            ++total;
        }
    }
    EXPECT_EQ(total, u_count);

    // Budget stats must match query_diagnostics stage counts
    const auto& bs = j.at("budget_stats");
    uint32_t root_c = 0, focus_c = 0, t2_c = 0, fb_c = 0;
    for (const auto& qd : j.at("query_diagnostics")) {
        const std::string st = qd.at("stage").get<std::string>();
        if (st == "root_probe") ++root_c;
        else if (st == "focus_refill") ++focus_c;
        else if (st == "tier2") ++t2_c;
        else if (st == "fallback") ++fb_c;
    }
    EXPECT_EQ(bs.at("root_probe_queries").get<uint32_t>(), root_c);
    EXPECT_EQ(bs.at("focus_and_refill_queries").get<uint32_t>(), focus_c);
    EXPECT_EQ(bs.at("tier2_queries").get<uint32_t>(), t2_c);
    EXPECT_EQ(bs.at("fallback_queries").get<uint32_t>(), fb_c);
}

void MaybeAppendSampleJsonl(const std::string& json_line) {
    const std::string out_path = ReadOptionalEnvVar("TSUMEGO_T81_SAMPLE_OUT");
    if (out_path.empty()) {
        return;
    }
    std::ofstream ofs(out_path, std::ios::app | std::ios::binary);
    if (ofs) {
        ofs << json_line << "\n";
    }
}

void MaybeAppendR2TraceAndSidecar(
    const std::string& problem_id,
    const std::string& json_line,
    const SolverStagePerfStats& perf) {
    const std::string sample_path = ReadOptionalEnvVar("TSUMEGO_T81_R2_SAMPLE_OUT");
    if (!sample_path.empty()) {
        std::ofstream ofs(sample_path, std::ios::app | std::ios::binary);
        if (ofs) {
            ofs << json_line << "\n";
        }
    }
    const std::string sidecar_path = ReadOptionalEnvVar("TSUMEGO_T81_R2_SIDECAR_OUT");
    if (!sidecar_path.empty()) {
        std::ofstream ofs(sidecar_path, std::ios::app | std::ios::binary);
        if (ofs) {
            for (const QueryPerfRecord& qr : perf.query_records) {
                nlohmann::json sj{
                    {"problem_id", problem_id},
                    {"query_id", qr.query_id},
                    {"budget_stage", qr.budget_stage},
                    {"exec_stage", qr.exec_stage},
                    {"probe_id", qr.probe_id},
                    {"visits", qr.visits},
                    {"elapsed_ms", qr.elapsed_ms},
                    {"queue_ms", qr.queue_ms.has_value() ? nlohmann::json(*qr.queue_ms)
                                                         : nlohmann::json(nullptr)},
                    {"queue_ms_reason", qr.queue_ms_reason},
                };
                ofs << sj.dump() << "\n";
            }
        }
    }
}

void VerifyPerfQueryRecordsMatchTrace(const nlohmann::json& j, const SolverStagePerfStats& perf) {
    const auto& qds = j.at("query_diagnostics");
    ASSERT_EQ(perf.query_records.size(), qds.size());
    uint32_t t1_q = 0, stab_q = 0, t2_q = 0, cls_q = 0, fb_q = 0;
    uint64_t t1_v = 0, stab_v = 0, t2_v = 0, cls_v = 0, fb_v = 0;
    for (const QueryPerfRecord& qr : perf.query_records) {
        EXPECT_FALSE(qr.query_id.empty());
        if (!qr.queue_ms.has_value()) {
            EXPECT_FALSE(qr.queue_ms_reason.empty());
        }
        bool matched = false;
        for (const auto& qd : qds) {
            if (qd.at("query_id").get<std::string>() == qr.query_id) {
                matched = true;
                EXPECT_EQ(qd.at("stage").get<std::string>(), qr.budget_stage);
                EXPECT_EQ(qd.at("probe_id").get<std::string>(), qr.probe_id);
                EXPECT_EQ(qd.at("visits").get<uint32_t>(), qr.visits);
                break;
            }
        }
        EXPECT_TRUE(matched) << "missing query_id in trace: " << qr.query_id;
        if (qr.exec_stage == "tier1_probes") { ++t1_q; t1_v += qr.visits; }
        else if (qr.exec_stage == "stability_deepening") { ++stab_q; stab_v += qr.visits; }
        else if (qr.exec_stage == "tier2_verification") { ++t2_q; t2_v += qr.visits; }
        else if (qr.exec_stage == "classification_and_ko_sente") { ++cls_q; cls_v += qr.visits; }
        else if (qr.exec_stage == "fallback_sweep") { ++fb_q; fb_v += qr.visits; }
    }
    EXPECT_EQ(perf.tier1_probes.queries, t1_q);
    EXPECT_EQ(perf.tier1_probes.visits, t1_v);
    EXPECT_EQ(perf.stability_deepening.queries, stab_q);
    EXPECT_EQ(perf.stability_deepening.visits, stab_v);
    EXPECT_EQ(perf.tier2_verification.queries, t2_q);
    EXPECT_EQ(perf.tier2_verification.visits, t2_v);
    EXPECT_EQ(perf.classification_and_ko_sente.queries, cls_q);
    EXPECT_EQ(perf.classification_and_ko_sente.visits, cls_v);
    EXPECT_EQ(perf.fallback_sweep.queries, fb_q);
    EXPECT_EQ(perf.fallback_sweep.visits, fb_v);
}

TsumegoProblem BuildSmallHistoryCornerProblem() {
    TsumegoProblem p = BuildEnclosedCornerProblem();
    p.history_origin = HistoryOrigin::kGameHistory;
    BoardState base;
    for (const Coord c : {Pt(0, 1), Pt(1, 0), Pt(1, 1)}) {
        base.black_stones.set(c);
    }
    for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
        base.white_stones.set(c);
    }
    SyncPositionHash(base);
    p.history_base_board = base;
    auto h = BoardHistory::from_setup(base, Color::kBlack);
    EXPECT_TRUE(h.has_value());
    p.pre_moves = {
        ColoredMove{Color::kBlack, Mv(9, 9)},
        ColoredMove{Color::kWhite, Mv(10, 10)},
    };
    EXPECT_TRUE(h->play(p.pre_moves[0]).has_value());
    EXPECT_TRUE(h->play(p.pre_moves[1]).has_value());
    p.initial_board = h->board();
    p.to_play = h->to_play();
    return p;
}

} // namespace

// I4: Post-selection internal failures preserve entered_move_selection, budget, query traces, and partition.
TEST(ProgressSinkTest, PostSelectionInternalFailuresPreserveBudgetQueriesPartitionAndExport) {
    const std::string manifest_sha(64U, 'a');
    for (const bool use_history : {false, true}) {
        TsumegoProblem p =
            use_history ? BuildSmallHistoryCornerProblem() : BuildEnclosedCornerProblem();
        p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
        for (const PostSelectionFaultInjection fault : {
                 PostSelectionFaultInjection::kTier2Error,
                 PostSelectionFaultInjection::kRankerError,
                 PostSelectionFaultInjection::kPartitionCheckError,
             }) {
            boost::asio::io_context io;
            std::vector<CapturedRawExchange> raw_exchanges;
            DeterministicScriptedEngine engine(
                [use_history, &raw_exchanges, pre_len = RootPreMovesLen(p)](
                    const KataGoQuery& q, std::stop_token)
                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                    KataGoResult kr = MakeAliveRootResponse(q);
                    if (use_history && q.moves.size() == 2U && kr.move_infos.empty()) {
                        MoveEvalInfo info;
                        info.move = Mv(0, 3);
                        info.visits = 200U;
                        info.winrate_defender = 0.98;
                        info.score_lead_defender = 12.0;
                        info.policy_prior = 0.70;
                        info.pv = {Mv(0, 3)};
                        info.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(std::move(info));
                    }
                    kr.queue_ms = 0U;
                    RecordRawExchange(&raw_exchanges, q, kr, pre_len);
                    co_return kr;
                });
            SolverStagePerfStats perf;
            KataGoFramedSolverOptions opts;
            opts.problem_id = std::string("i4-") + (use_history ? "hist-" : "setup-") +
                              std::to_string(static_cast<int>(fault));
            opts.manifest_sha256 = manifest_sha;
            opts.run_tier2_verification = true;
            opts.run_fallback_sweep = false;
            opts.inject_post_selection_fault = fault;
            opts.perf_stats_out = &perf;
            KataGoFramedSolver solver(engine, opts);
            std::stop_source ss;
            auto fut = boost::asio::co_spawn(
                io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
            io.run();
            const SolveWithExportResult res = fut.get();
            ASSERT_TRUE(res.has_export_context());
            EXPECT_TRUE(res.report().flywheel_record.root_candidates_enumerated);
            ASSERT_TRUE(res.report().error_detail.has_value());

            const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
            ASSERT_TRUE(exported.has_value()) << exported.error().reason;
            const nlohmann::json j = nlohmann::json::parse(*exported);
            EXPECT_TRUE(j.at("entered_move_selection").get<bool>());
            EXPECT_FALSE(j.at("error_detail").is_null());
            EXPECT_GT(j.at("query_diagnostics").size(), 0U);
            VerifyLedgerPartition(j);
            VerifyPerfQueryRecordsMatchTrace(j, perf);
            // R1-3: ALL 6 fault combinations must preserve actual candidate visits 200/200 (never 0/0 or root 400).
            ASSERT_EQ(j.at("unresolved_moves").size(), 1U) << opts.problem_id;
            EXPECT_EQ(j.at("unresolved_moves")[0].at("visits_strict").get<uint32_t>(), 200U)
                << opts.problem_id;
            EXPECT_EQ(j.at("unresolved_moves")[0].at("visits_lenient").get<uint32_t>(), 200U)
                << opts.problem_id;
            ASSERT_EQ(perf.candidate_evidence.size(), 1U) << opts.problem_id;
            EXPECT_EQ(perf.candidate_evidence[0].artificial_dependency_disposition, "none")
                << opts.problem_id;
            ASSERT_TRUE(perf.candidate_evidence[0].strict_probe.has_value());
            EXPECT_EQ(perf.candidate_evidence[0].strict_probe->visits, 200U);
            EXPECT_EQ(perf.candidate_evidence[0].strict_probe->visits_source, "root_move_info");
            if (!use_history && fault == PostSelectionFaultInjection::kRankerError) {
                MaybeAppendSampleJsonl(*exported);
            }
            MaybeAppendR2TraceAndSidecar(opts.problem_id, *exported, perf);
            MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
        }
    }

    // 7th I4 case: Stability deepening (70/70) + actual Tier-2 queries dispatched before kTier2Error!
    {
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.max_tier2_queries = 16U;
        p.budget.max_focus_queries = 0U;
        p.budget.tier2_max_plies = 1U;
        p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
        p.optimize_sente_and_score = true;
        std::vector<CapturedRawExchange> raw_exchanges;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&raw_exchanges, pre_len = RootPreMovesLen(p)](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                if (is_stab || !q.moves.empty()) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                } else {
                    kr.root_visits = 400U;
                    kr.root_ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    if (!kr.move_infos.empty()) {
                        kr.move_infos[0].visits = 200U;
                        kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                        kr.move_infos[0].pv = {Mv(0, 3)};
                    }
                }
                RecordRawExchange(&raw_exchanges, q, kr, pre_len);
                co_return kr;
            });
        SolverStagePerfStats perf;
        KataGoFramedSolverOptions opts;
        opts.problem_id = "i4-stab-tier2-dispatched";
        opts.manifest_sha256 = manifest_sha;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.inject_post_selection_fault = PostSelectionFaultInjection::kTier2Error;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
        ASSERT_TRUE(exported.has_value());
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        EXPECT_GT(j.at("budget_stats").at("tier2_queries").get<uint32_t>(), 0U);
        EXPECT_EQ(perf.stability_deepening.queries, 2U);
        EXPECT_EQ(perf.stability_deepening.visits, 140U);
        ASSERT_EQ(j.at("unresolved_moves").size(), 1U);
        EXPECT_EQ(j.at("unresolved_moves")[0].at("visits_strict").get<uint32_t>(), 70U);
        EXPECT_EQ(j.at("unresolved_moves")[0].at("visits_lenient").get<uint32_t>(), 70U);
        ASSERT_EQ(perf.candidate_evidence.size(), 1U);
        EXPECT_EQ(perf.candidate_evidence[0].artificial_dependency_disposition, "none");
        ASSERT_TRUE(perf.candidate_evidence[0].strict_probe.has_value());
        EXPECT_EQ(perf.candidate_evidence[0].strict_probe->visits, 70U);
        EXPECT_EQ(perf.candidate_evidence[0].strict_probe->visits_source, "stability_deepening");
        MaybeAppendR2TraceAndSidecar(opts.problem_id, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    }
}

// I6: End-to-end queue_ms propagation (measured 0 / >0 vs null when omitted by engine client).
TEST(ProgressSinkTest, QueueMsEndToEndPropagationAndNullWhenOmitted) {
    TsumegoProblem p = BuildEnclosedCornerProblem();
    p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
    const std::string manifest_sha(64U, 'c');
    for (const bool report_queue : {true, false}) {
        boost::asio::io_context io;
        std::atomic<uint32_t> q_idx{0};
        std::vector<CapturedRawExchange> raw_exchanges;
        DeterministicScriptedEngine engine(
            [report_queue, &q_idx, &raw_exchanges, pre_len = RootPreMovesLen(p)](
                const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q);
                const uint32_t k = q_idx.fetch_add(1U);
                if (report_queue) {
                    kr.queue_ms = (k == 0U) ? 0U : 42U;
                }
                RecordRawExchange(&raw_exchanges, q, kr, pre_len);
                co_return kr;
            });
        SolverStagePerfStats perf;
        KataGoFramedSolverOptions opts;
        opts.problem_id = report_queue ? "i6-measured" : "i6-null";
        opts.manifest_sha256 = manifest_sha;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.perf_stats_out = &perf;
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
        ASSERT_TRUE(exported.has_value()) << exported.error().reason;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        ASSERT_GE(j.at("query_diagnostics").size(), 2U);
        bool saw_zero = false;
        bool saw_pos = false;
        for (const auto& qd : j.at("query_diagnostics")) {
            if (report_queue) {
                ASSERT_TRUE(qd.at("queue_ms").is_number_unsigned());
                const uint32_t qv = qd.at("queue_ms").get<uint32_t>();
                if (qv == 0U) saw_zero = true;
                if (qv == 42U) saw_pos = true;
            } else {
                EXPECT_TRUE(qd.at("queue_ms").is_null());
            }
        }
        if (report_queue) {
            EXPECT_TRUE(saw_zero);
            EXPECT_TRUE(saw_pos);
        }
        MaybeAppendSampleJsonl(*exported);
        MaybeAppendR4ExtraTraceAndSidecar(opts.problem_id, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    }
}

// K7: stage_quota_exhausted when stage quota hits 0 with total budget remaining, plus default timeout_ms (I9).
TEST(ProgressSinkTest, StageQuotaExhaustedAndProductionTimeoutDefault) {
    // I9: Production default timeout_ms MUST remain 5000 ms.
    const QueryBudgetConfig default_budget;
    EXPECT_EQ(default_budget.timeout_ms, 5000U);

    TsumegoProblem p = BuildEnclosedCornerProblem();
    p.budget.total_query_budget = 16U;
    p.budget.max_focus_queries = 0U;
    p.budget.max_tier2_queries = 0U;
    p.budget.max_fallback_queries = 0U;
    p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
    const std::string manifest_sha(64U, 'd');

    boost::asio::io_context io;
    std::vector<CapturedRawExchange> raw_exchanges;
    DeterministicScriptedEngine engine(
        [&raw_exchanges, pre_len = RootPreMovesLen(p)](const KataGoQuery& q, std::stop_token)
            -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult kr = MakeAliveRootResponse(q);
            kr.queue_ms = 0U;
            RecordRawExchange(&raw_exchanges, q, kr, pre_len);
            co_return kr;
        });
    SolverStagePerfStats perf;
    KataGoFramedSolverOptions opts;
    opts.problem_id = "k7-stage-quota";
    opts.manifest_sha256 = manifest_sha;
    opts.run_tier2_verification = false;
    opts.run_fallback_sweep = true;
    opts.perf_stats_out = &perf;
    KataGoFramedSolver solver(engine, opts);
    std::stop_source ss;
    auto fut = boost::asio::co_spawn(
        io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
    io.run();
    const SolveWithExportResult res = fut.get();
    const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
    ASSERT_TRUE(exported.has_value()) << exported.error().reason;
    const nlohmann::json j = nlohmann::json::parse(*exported);
    VerifyLedgerPartition(j);
    bool saw_stage_quota = false;
    for (const auto& u : j.at("unchecked_candidates")) {
        if (u.at("reason").get<std::string>() == "stage_quota_exhausted") {
            saw_stage_quota = true;
            break;
        }
    }
    EXPECT_TRUE(saw_stage_quota);
    MaybeAppendSampleJsonl(*exported);
    MaybeAppendR4ExtraTraceAndSidecar(opts.problem_id, *exported, perf);
    MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
}

// G4: Pre-selection cancel/timeout and deterministic late response discard across probes.
TEST(ProgressSinkTest, PreSelectionCancelTimeoutAndDeterministicLateResponseDiscard) {
    const TsumegoProblem p = BuildEnclosedCornerProblem();
    const std::string manifest_sha(64U, 'e');

    // 1. Pre-selection cancellation
    {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q);
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "g4-pre-cancel";
        opts.manifest_sha256 = manifest_sha;
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        ss.request_stop();
        std::atomic<bool> destroyed{false};
        LifecycleRecordingSink sink(destroyed);
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), &sink), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_EQ(engine.query_count.load(), 0U);
        EXPECT_EQ(sink.completed_count, 1);
        EXPECT_FALSE(res.report().flywheel_record.root_candidates_enumerated);
        EXPECT_EQ(res.report().stop_reason, StopReason::kCancelled);
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
        ASSERT_TRUE(exported.has_value());
        EXPECT_FALSE(nlohmann::json::parse(*exported).at("entered_move_selection").get<bool>());
        MaybeAppendSampleJsonl(*exported);
    }

    // 2. Pre-selection timeout
    {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q);
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "g4-pre-timeout";
        opts.manifest_sha256 = manifest_sha;
        opts.elapsed_ms_clock = []() { return 6000U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_EQ(engine.query_count.load(), 0U);
        EXPECT_FALSE(res.report().flywheel_record.root_candidates_enumerated);
        EXPECT_EQ(res.report().stop_reason, StopReason::kTimeout);
    }

    // 3. Deterministic timeout_late_response: engine returns converged 800-visit response AFTER deadline.
    {
        boost::asio::io_context io;
        std::atomic<uint32_t> clk{10U};
        DeterministicScriptedEngine engine(
            [&clk](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                clk.store(6000U); // simulate deadline passing mid-query
                KataGoResult kr = MakeAliveRootResponse(q);
                kr.root_visits = 800U;
                if (!kr.move_infos.empty()) {
                    kr.move_infos[0].visits = 800U;
                }
                kr.was_cancelled = true;
                kr.queue_ms = 0U;
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "g4-late-response";
        opts.manifest_sha256 = manifest_sha;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = true;
        opts.elapsed_ms_clock = [&clk]() { return clk.load(); };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_EQ(res.report().stop_reason, StopReason::kTimeout);
        EXPECT_TRUE(res.report().best_moves.empty());
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
        ASSERT_TRUE(exported.has_value());
        VerifyLedgerPartition(nlohmann::json::parse(*exported));
    }
}

// G6: Dual-color target_zone full solver flow (PL[B] kLive & PL[W] kKill) + ambiguous kAuto.
TEST(ProgressSinkTest, DualColorTargetZoneFullSolverAndAmbiguousAuto) {
    auto make_dual_zone = [](Color to_play, ProblemPolarity pol) {
        TsumegoProblem p;
        p.to_play = to_play;
        p.polarity = pol;
        p.survival_semantics = SurvivalSemantics::kLiveInZone;
        p.budget.total_query_budget = 12U;
        p.budget.max_focus_queries = 4U;
        p.budget.max_tier2_queries = 4U;
        p.budget.max_fallback_queries = 2U;
        p.budget.min_candidate_visits = 30U;
        p.budget.tier2_max_plies = 1U;
        p.budget.timeout_ms = 5000U;
        // Enclosed corner zone containing BOTH Black (0,1),(1,1) and White (1,0) stones surrounded by W wall.
        BitMask361 tz;
        tz.set(Pt(0, 0));
        tz.set(Pt(0, 1));
        tz.set(Pt(1, 0));
        tz.set(Pt(1, 1));
        p.target_zone = tz;
        p.initial_board.black_stones.set(Pt(0, 1));
        p.initial_board.black_stones.set(Pt(1, 1));
        p.initial_board.white_stones.set(Pt(1, 0));
        for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
            p.initial_board.white_stones.set(c);
        }
        return p;
    };

    for (const auto& [to_play, pol] : {
             std::pair{Color::kBlack, ProblemPolarity::kLive},
             std::pair{Color::kWhite, ProblemPolarity::kKill},
         }) {
        const TsumegoProblem p = make_dual_zone(to_play, pol);
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 0));
                kr.queue_ms = 0U;
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = (pol == ProblemPolarity::kLive) ? "g6-live" : "g6-kill";
        opts.manifest_sha256 = std::string(64U, 'f');
        opts.run_tier2_verification = false;
        opts.run_fallback_sweep = false;
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_TRUE(res.report().resolved_polarity.has_value());
        if (res.report().resolved_polarity.has_value()) {
            EXPECT_EQ(*res.report().resolved_polarity, pol);
        }
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value());
    }

    // Ambiguous dual-color kAuto must return kAmbiguousGoal with 0 engine queries.
    {
        TsumegoProblem p = make_dual_zone(Color::kBlack, ProblemPolarity::kAuto);
        // Make White's target_zone group non-adjacent/balanced with Black so polarity is genuinely ambiguous.
        p.initial_board = BoardState{};
        BitMask361 tz;
        tz.set(Pt(0, 0));
        tz.set(Pt(0, 1));
        tz.set(Pt(1, 0));
        tz.set(Pt(1, 1));
        p.target_zone = tz;
        p.initial_board.black_stones.set(Pt(0, 1));
        p.initial_board.white_stones.set(Pt(1, 0));
        p.initial_board.white_stones.set(Pt(0, 2));
        p.initial_board.black_stones.set(Pt(2, 0));
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                co_return MakeAliveRootResponse(q);
            });
        KataGoFramedSolver solver(engine, KataGoFramedSolverOptions{});
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_EQ(engine.query_count.load(), 0U);
        EXPECT_EQ(res.report().stop_reason, StopReason::kAmbiguousGoal);
    }
}

// I5/I8: Direct SDK calls run safely inside a 1 MiB default-sized thread stack (Debug & Release)
// with genuine stack-paint high-water-mark measurement.
#if !defined(_WIN32)
namespace {

constexpr std::size_t kStackPaintBytes = 512U * 1024U;
constexpr unsigned char kStackPaintByte = 0xA5U;

__attribute__((noinline)) unsigned char* PaintStackRegionBelowAnchor(
    const unsigned char* stack_lo,
    const unsigned char* cur_sp) {
    // Paint [paint_lo, paint_hi) safely inside the live thread stack BELOW the current frame
    // (leaving a 16 KiB safety margin below cur_sp so we never overwrite active frame/redzone).
    constexpr std::size_t kMargin = 16U * 1024U;
    if (stack_lo == nullptr || cur_sp == nullptr || cur_sp <= stack_lo + kMargin) {
        return nullptr;
    }
    unsigned char* paint_hi = const_cast<unsigned char*>(cur_sp - kMargin);
    const std::size_t avail = static_cast<std::size_t>(paint_hi - stack_lo);
    const std::size_t len = std::min(kStackPaintBytes, avail);
    unsigned char* paint_lo = paint_hi - len;
    volatile unsigned char* p = paint_lo;
    for (std::size_t i = 0; i < len; ++i) {
        p[i] = kStackPaintByte;
    }
    return paint_lo;
}

__attribute__((noinline)) std::size_t ScanPaintedStackPeak(
    const unsigned char* stack_hi,
    std::size_t stack_sz,
    const unsigned char* paint_lo,
    const unsigned char* paint_hi) {
    if (stack_hi == nullptr || paint_lo == nullptr || paint_hi == nullptr || paint_lo >= paint_hi) {
        return 0U;
    }
    const std::size_t painted_len = static_cast<std::size_t>(paint_hi - paint_lo);
    std::size_t untouched = 0U;
    while (untouched < painted_len && paint_lo[untouched] == kStackPaintByte) {
        ++untouched;
    }
    const std::size_t depth =
        static_cast<std::size_t>(stack_hi - (paint_lo + untouched));
    return std::min(depth, stack_sz);
}

} // namespace

TEST(ProgressSinkTest, SdkDirectCallsRunWithinOneMiBDefaultThreadStack) {
    struct ThreadArgs {
        bool ok = false;
        std::size_t measured_peak_bytes = 0;
        std::string err;
    };
    ThreadArgs args;
    pthread_attr_t attr;
    ASSERT_EQ(::pthread_attr_init(&attr), 0);
    constexpr std::size_t kStackSize = 1024U * 1024U;
    ASSERT_EQ(::pthread_attr_setstacksize(&attr, kStackSize), 0);

    auto entry = [](void* raw) -> void* {
        auto* out = static_cast<ThreadArgs*>(raw);
        volatile unsigned char anchor = 0x5AU;
        const unsigned char* cur_sp = const_cast<const unsigned char*>(&anchor);
        unsigned char* paint_lo = nullptr;
        unsigned char* paint_hi = nullptr;
#if defined(__APPLE__)
        const unsigned char* stack_hi =
            static_cast<const unsigned char*>(::pthread_get_stackaddr_np(::pthread_self()));
        const std::size_t stack_sz = ::pthread_get_stacksize_np(::pthread_self());
        const unsigned char* stack_lo = stack_hi - stack_sz;
        constexpr std::size_t kMargin = 16U * 1024U;
        if (cur_sp > stack_lo + kMargin) {
            paint_hi = const_cast<unsigned char*>(cur_sp - kMargin);
            paint_lo = PaintStackRegionBelowAnchor(stack_lo, cur_sp);
        }
#else
        (void)cur_sp;
#endif

        try {
            const TsumegoProblem p = BuildEnclosedCornerProblem();
            const auto ctx = AnalyzeProblemF1(p);
            if (!ctx.has_value()) {
                out->err = "AnalyzeProblemF1 failed";
                return nullptr;
            }
            const auto framed = FrameTsumegoProblem(p, *ctx, FramingConfig{});
            if (!framed.has_value()) {
                out->err = "FrameTsumegoProblem failed";
                return nullptr;
            }
            auto tracker = QueryBudgetTracker::create(p.budget);
            if (!tracker.has_value()) {
                out->err = "QueryBudgetTracker::create failed";
                return nullptr;
            }

            boost::asio::io_context io;
            DeterministicScriptedEngine engine(
                [](const KataGoQuery& q, std::stop_token)
                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                    KataGoResult kr = MakeAliveRootResponse(q);
                    kr.queue_ms = 0U;
                    co_return kr;
                });
            KataGoFramedSolverOptions opts;
            opts.problem_id = "stack-1mib";
            opts.manifest_sha256 = std::string(64U, '9');
            opts.run_tier2_verification = true;
            opts.run_fallback_sweep = false;
            KataGoFramedSolver solver(engine, opts);
            std::stop_source ss;
            auto fut = boost::asio::co_spawn(
                io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
            io.run();
            const auto res = fut.get();
            out->ok = res.has_export_context() && res.report().flywheel_record.root_candidates_enumerated;
#if defined(__APPLE__)
            out->measured_peak_bytes = ScanPaintedStackPeak(stack_hi, stack_sz, paint_lo, paint_hi);
#else
            (void)paint_lo;
            (void)paint_hi;
#endif
        } catch (const std::exception& ex) {
            out->err = ex.what();
        }
        return nullptr;
    };

    pthread_t th{};
    ASSERT_EQ(::pthread_create(&th, &attr, entry, &args), 0);
    ASSERT_EQ(::pthread_join(th, nullptr), 0);
    ASSERT_EQ(::pthread_attr_destroy(&attr), 0);
    EXPECT_TRUE(args.ok) << args.err;
    EXPECT_LT(args.measured_peak_bytes, 512U * 1024U);
    std::cout << "[STACK] 1MiB pthread passed; measured_stack_peak_bytes="
              << args.measured_peak_bytes << "\n";
}
#endif

// R1-1 (P0-1 / K3) + R1-4 (P1-2): Stability deepening & fallback artificial ko-threat dependency
// preservation, mixed-reply handling, stage perf accounting, and deepened witness_mask_source.
TEST(ProgressSinkTest, T81R2StabilityDeepeningAndFallbackArtificialDependencyAndStagePerf) {
    auto run_case = [&](const char* label,
                        bool art_strict,
                        bool art_lenient,
                        bool add_legal_secondary_after_art,
                        bool add_art_secondary_after_legal,
                        bool expected_settled) {
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.max_tier2_queries = 16U;
        p.budget.max_focus_queries = 0U;
        p.budget.tier2_max_plies = 1U;
        p.optimize_sente_and_score = true;

        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass strict_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kStrict).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass lenient_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kLenient).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass legal_reply = Mv(1, 0);

        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                const bool is_sente_ref = (q.query_id.find("_sente_ref_") != std::string::npos);
                const bool is_sente =
                    !is_sente_ref && (q.query_id.find("_sente_") != std::string::npos);
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 3));
                kr.queue_ms = 0U;
                if (is_stab) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                    const bool inject = (is_len && art_lenient) || (!is_len && art_strict);
                    if (inject) {
                        const MoveOrPass trig = is_len ? lenient_trigger : strict_trigger;
                        MoveEvalInfo art_info;
                        art_info.move = trig;
                        art_info.pv = {trig};
                        art_info.visits = 70U;
                        art_info.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(art_info);
                        if (add_legal_secondary_after_art) {
                            MoveEvalInfo leg;
                            leg.move = legal_reply;
                            leg.pv = {legal_reply};
                            leg.visits = 20U;
                            leg.ownership_defender = kr.root_ownership_defender;
                            kr.move_infos.push_back(leg);
                        }
                    } else if (add_art_secondary_after_legal) {
                        MoveEvalInfo leg;
                        leg.move = legal_reply;
                        leg.pv = {legal_reply};
                        leg.visits = 70U;
                        leg.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(leg);
                        MoveEvalInfo art_info;
                        art_info.move = is_len ? lenient_trigger : strict_trigger;
                        art_info.pv = {art_info.move};
                        art_info.visits = 20U;
                        art_info.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(art_info);
                    }
                } else if (is_sente_ref || is_sente) {
                    kr.root_ownership_defender->fill(0.90f);
                } else if (!q.moves.empty()) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                } else {
                    kr.root_ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    if (!kr.move_infos.empty()) {
                        kr.move_infos[0].visits = 200U;
                        kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                        kr.move_infos[0].pv = {Mv(0, 3)};
                    }
                }
                RecordRawExchange(&raw_exchanges, q, kr, RootPreMovesLen(p), &art_mask);
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, label, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value()) << label;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        EXPECT_EQ(perf.stability_deepening.queries, 2U) << label;
        EXPECT_EQ(perf.stability_deepening.visits, 140U) << label;
        EXPECT_GE(perf.ranking_and_distill.wall_us, 0ULL) << label;
        if (expected_settled) {
            ASSERT_FALSE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnconditionalAlive) << label;
        } else {
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(res.report().evidence_level, EvidenceLevel::kUnresolved) << label;
        }
        const std::string expected_art_disp =
            (art_strict || art_lenient) ? "blocked_unresolved"
                                        : (add_art_secondary_after_legal ? "secondary_ignored_legal_top"
                                                                         : "none");
        ASSERT_EQ(perf.candidate_evidence.size(), 1U) << label;
        EXPECT_EQ(perf.candidate_evidence[0].artificial_dependency_disposition, expected_art_disp)
            << label;
        MaybeAppendR2TraceAndSidecar(label, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    };

    run_case("r1-stab-clean-control", false, false, false, false, true);
    run_case("r1-stab-strict-art", true, false, false, false, false);
    run_case("r1-stab-lenient-art", false, true, false, false, false);
    run_case("r1-stab-both-art", true, true, false, false, false);
    run_case("r1-stab-mixed-art-top", true, false, true, false, false);
    run_case("r1-stab-mixed-legal-top", false, false, false, true, true);

    // Fallback sweep returning artificial top reply MUST stay unresolved.
    {
        const TsumegoProblem p = BuildEnclosedCornerProblem();
        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass art_mv{FirstPointIndex(art_mask)};
        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [art_mv, &art_mask, &raw_exchanges, pre_len = RootPreMovesLen(p)](
                const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr;
                kr.queue_ms = 0U;
                kr.root_visits = 200U;
                std::array<float, kBoardIntersections> own{};
                own.fill(0.90f);
                kr.root_ownership_defender = own;
                if (q.moves.empty()) {
                    // Empty root move_infos so candidate da is evaluated in fallback sweep.
                    RecordRawExchange(&raw_exchanges, q, kr, pre_len, &art_mask);
                    co_return kr;
                }
                MoveEvalInfo art_rep;
                art_rep.move = art_mv;
                art_rep.visits = 100U;
                art_rep.pv = {art_mv};
                art_rep.ownership_defender = own;
                kr.move_infos.push_back(art_rep);
                RecordRawExchange(&raw_exchanges, q, kr, pre_len, &art_mask);
                co_return kr;
            });
        TsumegoProblem p_fb = p;
        p_fb.budget.total_query_budget = 16U;
        p_fb.budget.max_fallback_queries = 4U;
        p_fb.budget.max_tier2_queries = 4U;
        p_fb.budget.min_candidate_visits = 30U;
        p_fb.budget.timeout_ms = 60000U; // I9: test fixture budget only; production QueryBudgetConfig::timeout_ms default stays 5000 ms
        KataGoFramedSolverOptions opts;
        opts.problem_id = "r1-fallback-art";
        opts.manifest_sha256 = std::string(64U, '7');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = true;
        opts.perf_stats_out = &perf;
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p_fb, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_TRUE(res.report().best_moves.empty());
        const auto exported = SerializeTrajectoryRecordJson(p_fb, res, opts.problem_id, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value());
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        ASSERT_FALSE(perf.candidate_evidence.empty());
        bool saw_fb_blocked = false;
        for (const CandidateEvidenceRecord& crec : perf.candidate_evidence) {
            if (crec.artificial_dependency_disposition == "blocked_unresolved") {
                saw_fb_blocked = true;
            }
        }
        EXPECT_TRUE(saw_fb_blocked);
        MaybeAppendR2TraceAndSidecar(opts.problem_id, *exported, perf);
        MaybeAppendR3HandoffRecord(p_fb, j, opts, perf, raw_exchanges);
    }

    // Deepened witness_mask_source: empty in-zone witness MUST NOT classify alive.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kLiveInZone;
        BitMask361 tz;
        tz.set(Pt(0, 0)); tz.set(Pt(0, 1)); tz.set(Pt(1, 0)); tz.set(Pt(1, 1));
        p.target_zone = tz;
        p.initial_board.black_stones.set(Pt(0, 1));
        p.initial_board.black_stones.set(Pt(1, 0));
        p.initial_board.black_stones.set(Pt(1, 1));
        for (const Coord c : {Pt(0, 2), Pt(1, 2), Pt(2, 0), Pt(2, 1), Pt(2, 2)}) {
            p.initial_board.white_stones.set(c);
        }
        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());
        std::array<float, kBoardIntersections> own{};
        own.fill(0.95f);
        const auto eval_non_empty = EvaluateTargetOwnership(*ctx, Mv(0, 3), own);
        EXPECT_NE(eval_non_empty.source, WitnessMaskSource::kEmpty);
        EXPECT_TRUE(eval_non_empty.mean.has_value());
    }
}

// K7 / K-V / K20: legal short-circuit skips sente queries; MA does not mark valid satisfying alternatives;
// satisfies_target reflects explicit mask (kFindSatisfyingMove) vs theoretical highest (kFindBestStatus).
TEST(ProgressSinkTest, T81ShortCircuitSenteKVAndK20Serialization) {
    // 1. K7: 1-ply kill short-circuit skips sente queries cleanly.
    {
        const TsumegoProblem p = BuildEnclosedCornerProblem(/*with_one_ply_kill=*/true);
        const std::string manifest_sha(64U, '1');
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr = MakeAliveRootResponse(q, Mv(0, 0));
                kr.queue_ms = 0U;
                co_return kr;
            });
        KataGoFramedSolverOptions opts;
        opts.problem_id = "k7-short-circuit";
        opts.manifest_sha256 = manifest_sha;
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = true;
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_TRUE(res.report().status_goal_achieved);
        EXPECT_TRUE(res.report().goal_proving_move.has_value());
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, manifest_sha);
        ASSERT_TRUE(exported.has_value());
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        for (const auto& qd : j.at("query_diagnostics")) {
            EXPECT_EQ(qd.at("query_id").get<std::string>().find("_sente_"), std::string::npos);
        }
        MaybeAppendSampleJsonl(*exported);
    }

    // 2. K-V & K20: kFindSatisfyingMove serializes satisfies_target from explicit mask and does NOT
    //    mark another valid satisfying move with SGF MA.
    {
        TsumegoProblem p = BuildEnclosedCornerProblem();
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses =
            ToStatusBit(LifeStatus::kUnconditionalAlive) | ToStatusBit(LifeStatus::kDead);
        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());

        MoveEvalSummary m1;
        m1.move = Mv(0, 3);
        m1.status = LifeStatus::kUnconditionalAlive;
        m1.evidence_level = EvidenceLevel::kEngineEstimated;
        m1.satisfies_target = true;
        m1.solver_facing_label = "活";
        m1.pv = {Mv(0, 3)};

        MoveEvalSummary m2;
        m2.move = Mv(0, 4);
        m2.status = LifeStatus::kDead;
        m2.evidence_level = EvidenceLevel::kEngineEstimated;
        m2.satisfies_target = true;
        m2.solver_facing_label = "死";
        m2.pv = {Mv(0, 4)};

        const std::vector<MoveEvalSummary> best_list = {m1, m2};
        const SgfTree sgf = DistillSolutionSgf(TreeDistillerInput{
            .problem = &p,
            .ctx = &(*ctx),
            .resolved_polarity = ProblemPolarity::kLive,
            .best_status = LifeStatus::kUnconditionalAlive,
            .evidence_level = EvidenceLevel::kEngineEstimated,
            .stop_reason = StopReason::kSearchConverged,
            .best_moves = best_list,
        });
        const bool m2_marked_ma =
            std::find(sgf.root.marks.begin(), sgf.root.marks.end(), Pt(0, 4)) != sgf.root.marks.end();
        EXPECT_FALSE(m2_marked_ma);

        SolveReport rep;
        rep.resolved_polarity = ProblemPolarity::kLive;
        rep.best_status = LifeStatus::kUnconditionalAlive;
        rep.evidence_level = EvidenceLevel::kEngineEstimated;
        rep.stop_reason = StopReason::kSearchConverged;
        rep.history_assumption = HistoryAssumption::kFreshSetup;
        rep.best_moves = {m1, m2};
        rep.solution_sgf = sgf;
        FlywheelRecordInput fw;
        fw.problem = &p;
        fw.problem_id = "kv-k20-sat";
        fw.input_sha256 = *ComputeProblemInputSha256(p);
        fw.manifest_sha256 = std::string(64U, '2');
        fw.resolved_polarity = ProblemPolarity::kLive;
        fw.stop_reason = StopReason::kSearchConverged;
        fw.history_assumption = HistoryAssumption::kFreshSetup;
        fw.entered_move_selection = true;
        fw.root_candidates_enumerated = true;
        fw.legal_root_candidate_count = 2U;
        rep.flywheel_record = BuildFlywheelTrajectoryRecord(fw);

        // K20 check under kFindSatisfyingMove: m2 (kDead) satisfies_target == true per mask!
        ASSERT_EQ(rep.best_moves.size(), 2U);
        EXPECT_TRUE(rep.best_moves[0].satisfies_target);
        EXPECT_TRUE(rep.best_moves[1].satisfies_target);
    }

    // 3. K10: ScoreKoThreatSlotFootprintOnBoard rejects missing/unsettled footprint deterministically.
    {
        BoardState empty_board;
        KoThreatSlot dummy;
        dummy.owner = Color::kBlack;
        dummy.template_id = "invalid-empty";
        const auto bad = ScoreKoThreatSlotFootprintOnBoard(empty_board, dummy, BitMask361{}, BitMask361{});
        EXPECT_FALSE(bad.has_value());
    }
}

// A-P1-1 & A-P1-2 (T8.1 R4): Verify history-aware raw_first_reply extraction controls and
// multi-candidate partial artificial dependency binding (no problem-level broadcast).
TEST(ProgressSinkTest, T81R4RawFirstReplyControlsAndMultiCandidatePartialArtificialDependency) {
    // Part A: A-P1-1 raw_first_reply controls across root/child, history, pass, empty PV, and artificial.
    {
        BitMask361 art_mask;
        art_mask.set(Pt(5, 5));
        bool is_art = false;

        // 1. kGameHistory root query (is_root_query=true, pv=[da]) -> nullopt
        MoveEvalInfo mi_single;
        mi_single.move = Mv(0, 3);
        mi_single.pv = {Mv(0, 3)};
        EXPECT_FALSE(ExtractRawFirstReply(true, mi_single, &art_mask, &is_art).has_value());
        EXPECT_FALSE(is_art);

        // 2. kGameHistory root query (is_root_query=true, pv=[da, ce]) -> "ce"
        MoveEvalInfo mi_pair;
        mi_pair.move = Mv(0, 3);
        mi_pair.pv = {Mv(0, 3), Mv(4, 2)};
        EXPECT_EQ(ExtractRawFirstReply(true, mi_pair, &art_mask, &is_art), std::optional<std::string>{"ce"});
        EXPECT_FALSE(is_art);

        // 3. kSetupPosition root query (is_root_query=true, pv=[da]) -> nullopt
        EXPECT_FALSE(ExtractRawFirstReply(true, mi_single, &art_mask, &is_art).has_value());

        // 4. Root query with pass reply (pv=[da, pass]) -> "pass", not artificial
        MoveEvalInfo mi_pass;
        mi_pass.move = Mv(0, 3);
        mi_pass.pv = {Mv(0, 3), MoveOrPass::pass()};
        EXPECT_EQ(ExtractRawFirstReply(true, mi_pass, &art_mask, &is_art), std::optional<std::string>{"pass"});
        EXPECT_FALSE(is_art);

        // 5. Root query with empty PV -> nullopt
        MoveEvalInfo mi_empty;
        mi_empty.move = Mv(0, 3);
        EXPECT_FALSE(ExtractRawFirstReply(true, mi_empty, &art_mask, &is_art).has_value());

        // 6. Depth-1 child query (is_root_query=false, pv=[trigger]) -> trigger, is_artificial=true
        MoveEvalInfo mi_child_art;
        mi_child_art.move = Mv(5, 5);
        mi_child_art.pv = {Mv(5, 5)};
        EXPECT_EQ(ExtractRawFirstReply(false, mi_child_art, &art_mask, &is_art), std::optional<std::string>{"ff"});
        EXPECT_TRUE(is_art);

        // Confirm kGameHistory RecordRawExchange uses root_pre_moves_len=2
        KataGoQuery q_hist;
        q_hist.query_id = "r4_hist_root";
        q_hist.moves = {
            ColoredMove{.color = Color::kBlack, .move = Mv(9, 9)},
            ColoredMove{.color = Color::kWhite, .move = Mv(10, 10)},
        };
        KataGoResult kr_hist;
        kr_hist.root_visits = 400U;
        kr_hist.move_infos.push_back(mi_single);
        std::vector<CapturedRawExchange> exs;
        RecordRawExchange(&exs, q_hist, kr_hist, 2U, &art_mask);
        ASSERT_EQ(exs.size(), 1U);
        EXPECT_EQ(exs[0].continuation_depth, 0U);
        ASSERT_EQ(exs[0].move_infos.size(), 1U);
        EXPECT_TRUE(exs[0].move_infos[0].at("raw_first_reply").is_null());
    }

    // Part B: Multi-candidate same problem — ONLY `da` depends on an artificial reply while
    // `db` is clean (or has only an ignored secondary artificial reply) and unchecked stay "none".
    auto run_multi = [&](const char* label, bool mixed_secondary_on_db) {
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.total_query_budget = 32U;
        p.budget.max_tier2_queries = 24U;
        p.budget.max_focus_queries = 0U;
        p.budget.tier2_max_plies = 1U;
        p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
        p.optimize_sente_and_score = false;

        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass strict_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kStrict).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass lenient_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kLenient).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass cand_da = Mv(0, 3);
        const MoveOrPass cand_db = Mv(1, 3);
        const MoveOrPass legal_reply = Mv(1, 0);

        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                const bool is_da = (!q.moves.empty() && q.moves.front().move == cand_da);
                KataGoResult kr;
                kr.queue_ms = 0U;
                kr.root_ownership_defender = std::array<float, kBoardIntersections>{};
                if (q.moves.empty()) {
                    kr.root_visits = 400U;
                    kr.root_ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    for (const MoveOrPass cm : {cand_da, cand_db}) {
                        MoveEvalInfo mi;
                        mi.move = cm;
                        mi.visits = 200U;
                        mi.winrate_defender = 0.98;
                        mi.score_lead_defender = 12.0;
                        mi.policy_prior = (cm == cand_da) ? 0.50 : 0.40;
                        mi.pv = {cm};
                        mi.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(std::move(mi));
                    }
                } else if (is_stab) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                    const MoveOrPass trig = is_len ? lenient_trigger : strict_trigger;
                    if (is_da) {
                        MoveEvalInfo art_info;
                        art_info.move = trig;
                        art_info.pv = {trig};
                        art_info.visits = 70U;
                        art_info.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(art_info);
                    } else {
                        MoveEvalInfo leg_info;
                        leg_info.move = legal_reply;
                        leg_info.pv = {legal_reply};
                        leg_info.visits = 70U;
                        leg_info.ownership_defender = kr.root_ownership_defender;
                        kr.move_infos.push_back(leg_info);
                        if (mixed_secondary_on_db) {
                            MoveEvalInfo sec_art;
                            sec_art.move = trig;
                            sec_art.pv = {trig};
                            sec_art.visits = 20U;
                            sec_art.ownership_defender = kr.root_ownership_defender;
                            kr.move_infos.push_back(sec_art);
                        }
                    }
                } else {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                }
                RecordRawExchange(&raw_exchanges, q, kr, RootPreMovesLen(p), &art_mask);
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, label, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value()) << label;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);

        // `db` settles cleanly as best move; `da` stays unresolved due to artificial dependency.
        ASSERT_EQ(res.report().best_moves.size(), 1U) << label;
        EXPECT_EQ(res.report().best_moves[0].move, cand_db) << label;
        EXPECT_EQ(res.report().best_status, LifeStatus::kUnconditionalAlive) << label;
        ASSERT_EQ(res.report().unresolved_moves.size(), 1U) << label;
        EXPECT_EQ(res.report().unresolved_moves[0].move, cand_da) << label;

        ASSERT_EQ(perf.candidate_evidence.size(), 2U) << label;
        const CandidateEvidenceRecord* ev_da = nullptr;
        const CandidateEvidenceRecord* ev_db = nullptr;
        for (const CandidateEvidenceRecord& crec : perf.candidate_evidence) {
            if (crec.move == cand_da) ev_da = &crec;
            if (crec.move == cand_db) ev_db = &crec;
        }
        ASSERT_TRUE(ev_da != nullptr && ev_db != nullptr) << label;
        EXPECT_EQ(ev_da->artificial_dependency_disposition, "blocked_unresolved") << label;
        EXPECT_EQ(
            ev_db->artificial_dependency_disposition,
            mixed_secondary_on_db ? "secondary_ignored_legal_top" : "none")
            << label;
        ASSERT_TRUE(ev_da->strict_probe.has_value() && ev_db->strict_probe.has_value());
        EXPECT_EQ(ev_da->strict_probe->visits, 70U);
        EXPECT_EQ(ev_da->strict_probe->visits_source, "stability_deepening");
        EXPECT_TRUE(ev_da->strict_probe->top_reply_is_artificial);
        EXPECT_EQ(ev_db->strict_probe->visits, 70U);
        EXPECT_EQ(ev_db->strict_probe->visits_source, "stability_deepening");
        EXPECT_FALSE(ev_db->strict_probe->top_reply_is_artificial);
        EXPECT_EQ(ev_db->strict_probe->secondary_artificial_ignored, mixed_secondary_on_db);

        MaybeAppendR4ExtraTraceAndSidecar(label, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    };

    run_multi("r4-multi-cand-partial-art", false);
    run_multi("r4-multi-cand-partial-art-mixed", true);
}

// R5 (R4-P1-1 & R4-P1-2): Separate raw response first reply from inherited effective PV across
// stability deepening, focus refill, and fallback single-step; capture child move even when PV is
// empty or omits head; cover missing-head root PV, pass, and kGameHistory prefix controls.
TEST(ProgressSinkTest, T81R5RawFirstReplyInheritanceAndChildEmptyPvControls) {
    // Part A: Unit matrix for ExtractRawFirstReply & RecordRawExchange.
    {
        BitMask361 art_mask;
        art_mask.set(Pt(5, 5)); // "ff"
        bool is_art = false;

        MoveEvalInfo mi;

        // 1. Root empty PV -> nullopt
        mi = MoveEvalInfo{};
        mi.move = Mv(0, 3); // "da"
        EXPECT_FALSE(ExtractRawFirstReply(true, mi, &art_mask, &is_art).has_value());
        EXPECT_FALSE(is_art);

        // 2. Root single-move PV [da] -> nullopt
        mi.pv = {Mv(0, 3)};
        EXPECT_FALSE(ExtractRawFirstReply(true, mi, &art_mask, &is_art).has_value());
        EXPECT_FALSE(is_art);

        // 3. Root normal PV [da, ce] -> "ce"
        mi.pv = {Mv(0, 3), Mv(4, 2)};
        EXPECT_EQ(ExtractRawFirstReply(true, mi, &art_mask, &is_art), std::optional<std::string>{"ce"});
        EXPECT_FALSE(is_art);

        // 4. Root missing-candidate-head PV: [ce], [pass], [ff(art)]
        mi.pv = {Mv(4, 2)};
        EXPECT_EQ(ExtractRawFirstReply(true, mi, &art_mask, &is_art), std::optional<std::string>{"ce"});
        EXPECT_FALSE(is_art);
        mi.pv = {MoveOrPass::pass()};
        EXPECT_EQ(ExtractRawFirstReply(true, mi, &art_mask, &is_art), std::optional<std::string>{"pass"});
        EXPECT_FALSE(is_art);
        mi.pv = {Mv(5, 5)};
        EXPECT_EQ(ExtractRawFirstReply(true, mi, &art_mask, &is_art), std::optional<std::string>{"ff"});
        EXPECT_TRUE(is_art);

        // 5. Root normal PV with pass reply [da, pass] -> "pass"
        mi.pv = {Mv(0, 3), MoveOrPass::pass()};
        EXPECT_EQ(ExtractRawFirstReply(true, mi, &art_mask, &is_art), std::optional<std::string>{"pass"});
        EXPECT_FALSE(is_art);

        // 6. Child empty PV: move=ff(art), pv=[] -> "ff", is_art=true
        mi = MoveEvalInfo{};
        mi.move = Mv(5, 5);
        EXPECT_EQ(ExtractRawFirstReply(false, mi, &art_mask, &is_art), std::optional<std::string>{"ff"});
        EXPECT_TRUE(is_art);

        // 7. Child tail PV missing head: move=ff(art), pv=[ce] -> "ff", is_art=true
        mi.pv = {Mv(4, 2)};
        EXPECT_EQ(ExtractRawFirstReply(false, mi, &art_mask, &is_art), std::optional<std::string>{"ff"});
        EXPECT_TRUE(is_art);

        // 8. Child tail PV missing head: move=ce, pv=[dd] -> "ce", is_art=false
        mi.move = Mv(4, 2);
        mi.pv = {Mv(3, 3)};
        EXPECT_EQ(ExtractRawFirstReply(false, mi, &art_mask, &is_art), std::optional<std::string>{"ce"});
        EXPECT_FALSE(is_art);

        // 9. Child pass with empty PV and tail PV
        mi.move = MoveOrPass::pass();
        mi.pv.clear();
        EXPECT_EQ(ExtractRawFirstReply(false, mi, &art_mask, &is_art), std::optional<std::string>{"pass"});
        EXPECT_FALSE(is_art);
        mi.pv = {Mv(3, 3)};
        EXPECT_EQ(ExtractRawFirstReply(false, mi, &art_mask, &is_art), std::optional<std::string>{"pass"});
        EXPECT_FALSE(is_art);

        // 10. kGameHistory RecordRawExchange with root_pre_moves_len=2 (depth 0 vs depth 1)
        KataGoQuery q_root;
        q_root.query_id = "r5_hist_root";
        q_root.moves = {
            ColoredMove{.color = Color::kBlack, .move = Mv(9, 9)},
            ColoredMove{.color = Color::kWhite, .move = Mv(10, 10)},
        };
        KataGoResult kr_root;
        kr_root.root_visits = 200U;
        MoveEvalInfo root_mi;
        root_mi.move = Mv(0, 3);
        root_mi.visits = 200U;
        root_mi.pv = {Mv(0, 3)};
        kr_root.move_infos.push_back(root_mi);

        KataGoQuery q_child = q_root;
        q_child.query_id = "r5_hist_child";
        q_child.moves.push_back(ColoredMove{.color = Color::kBlack, .move = Mv(0, 3)});
        KataGoResult kr_child;
        kr_child.root_visits = 70U;
        MoveEvalInfo child_mi;
        child_mi.move = Mv(5, 5);
        child_mi.visits = 70U;
        // empty pv intentionally
        kr_child.move_infos.push_back(child_mi);

        std::vector<CapturedRawExchange> exs;
        RecordRawExchange(&exs, q_root, kr_root, 2U, &art_mask);
        RecordRawExchange(&exs, q_child, kr_child, 2U, &art_mask);
        ASSERT_EQ(exs.size(), 2U);
        EXPECT_EQ(exs[0].continuation_depth, 0U);
        EXPECT_TRUE(exs[0].move_infos[0].at("raw_first_reply").is_null());
        EXPECT_FALSE(exs[0].move_infos[0].at("is_artificial_reply").get<bool>());
        EXPECT_EQ(exs[1].continuation_depth, 1U);
        EXPECT_EQ(exs[1].move_infos[0].at("raw_first_reply"), "ff");
        EXPECT_TRUE(exs[1].move_infos[0].at("is_artificial_reply").get<bool>());
    }

    // Helper for Part B cases 1..4 on BuildTwoLibertyCornerProblem() (stability deepening).
    auto run_stab_case = [&](const char* label,
                             int mode) {
        // mode 0: r5-stab-inherited-pv (root [da, ab], stab move_infos=[])
        // mode 1: r5-stab-inherited-art-pv (root [da, trigger(art)], stab move_infos=[])
        // mode 2: r5-stab-child-empty-pv (root [da], stab move=trigger(art), pv=[])
        // mode 3: r5-stab-child-tail-pv (root [da], stab move=trigger(art), pv=[ab])
        TsumegoProblem p = BuildTwoLibertyCornerProblem();
        p.budget.max_tier2_queries = 16U;
        p.budget.max_focus_queries = 0U;
        p.budget.tier2_max_plies = 1U;
        p.optimize_sente_and_score = true;

        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass strict_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kStrict).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass lenient_trigger =
            MoveOrPass::from_coord(pre_frame->probe(ProbeVariant::kLenient).ko_bank.slots.at(0).trigger_move);
        const MoveOrPass legal_reply = Mv(1, 0); // "ab"
        const MoveOrPass cand_da = Mv(0, 3);     // "da"

        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        std::string root_strict_qid;
        std::string root_lenient_qid;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                const bool is_stab = (q.query_id.find("_stab_") != std::string::npos);
                const bool is_sente_ref = (q.query_id.find("_sente_ref_") != std::string::npos);
                const bool is_sente =
                    !is_sente_ref && (q.query_id.find("_sente_") != std::string::npos);
                const MoveOrPass trig = is_len ? lenient_trigger : strict_trigger;
                KataGoResult kr = MakeAliveRootResponse(q, cand_da);
                kr.queue_ms = 0U;
                if (is_stab) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                    if (mode == 2 || mode == 3) {
                        MoveEvalInfo art_info;
                        art_info.move = trig;
                        art_info.visits = 70U;
                        art_info.ownership_defender = kr.root_ownership_defender;
                        if (mode == 3) {
                            art_info.pv = {legal_reply};
                        }
                        kr.move_infos.push_back(art_info);
                    }
                } else if (is_sente_ref || is_sente) {
                    kr.root_ownership_defender->fill(0.90f);
                } else if (!q.moves.empty()) {
                    kr.root_visits = 70U;
                    kr.root_ownership_defender->fill(is_len ? 0.85f : 0.86f);
                } else {
                    if (is_len) root_lenient_qid = q.query_id;
                    else root_strict_qid = q.query_id;
                    kr.root_ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    kr.move_infos[0].visits = 200U;
                    kr.move_infos[0].ownership_defender->fill(is_len ? 0.82f : 0.69f);
                    if (mode == 0) {
                        kr.move_infos[0].pv = {cand_da, legal_reply};
                    } else if (mode == 1) {
                        kr.move_infos[0].pv = {cand_da, trig};
                    } else {
                        kr.move_infos[0].pv = {cand_da};
                    }
                }
                RecordRawExchange(&raw_exchanges, q, kr, RootPreMovesLen(p), &art_mask);
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'b');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, label, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value()) << label;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        ASSERT_EQ(perf.candidate_evidence.size(), 1U) << label;
        const auto& ce = perf.candidate_evidence[0];
        ASSERT_TRUE(ce.strict_probe.has_value() && ce.lenient_probe.has_value()) << label;
        const auto& sp = *ce.strict_probe;
        const auto& lp = *ce.lenient_probe;

        if (mode == 0) {
            EXPECT_EQ(sp.visits_source, "stability_deepening") << label;
            EXPECT_EQ(lp.visits_source, "stability_deepening") << label;
            ASSERT_FALSE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnconditionalAlive) << label;
            EXPECT_EQ(ce.artificial_dependency_disposition, "none") << label;
            EXPECT_FALSE(sp.raw_first_reply.has_value()) << label;
            EXPECT_EQ(sp.first_reply_source, "inherited_from_prior_probe") << label;
            EXPECT_TRUE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.inherited_from_query_id, std::optional<std::string>(root_strict_qid)) << label;
            EXPECT_EQ(sp.inherited_from_response_location, std::optional<std::string>("move_infos[move=da]")) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>("ab")) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", "ab"})) << label;
            EXPECT_FALSE(sp.effective_top_reply_is_artificial) << label;
            EXPECT_EQ(lp.inherited_from_query_id, std::optional<std::string>(root_lenient_qid)) << label;
        } else if (mode == 1) {
            // Root already exposes artificial reply in PV -> StatusClassifier blocks fail-closed at root
            // without dispatching unnecessary stability deepening queries.
            EXPECT_EQ(sp.visits_source, "root_move_info") << label;
            EXPECT_EQ(lp.visits_source, "root_move_info") << label;
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(ce.artificial_dependency_disposition, "blocked_unresolved") << label;
            EXPECT_EQ(sp.raw_first_reply, std::optional<std::string>(FormatMoveLabel(strict_trigger))) << label;
            EXPECT_TRUE(sp.top_reply_is_artificial) << label;
            EXPECT_EQ(sp.first_reply_source, "raw_response") << label;
            EXPECT_FALSE(sp.pv_inherited) << label;
            EXPECT_TRUE(sp.effective_top_reply_is_artificial) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>(FormatMoveLabel(strict_trigger))) << label;
        } else {
            EXPECT_EQ(sp.visits_source, "stability_deepening") << label;
            EXPECT_EQ(lp.visits_source, "stability_deepening") << label;
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(ce.artificial_dependency_disposition, "blocked_unresolved") << label;
            const std::string s_trig = FormatMoveLabel(strict_trigger);
            const std::string l_trig = FormatMoveLabel(lenient_trigger);
            EXPECT_EQ(sp.raw_first_reply, std::optional<std::string>(s_trig)) << label;
            EXPECT_TRUE(sp.top_reply_is_artificial) << label;
            EXPECT_EQ(sp.first_reply_source, "raw_response") << label;
            EXPECT_FALSE(sp.pv_inherited) << label;
            EXPECT_EQ(lp.raw_first_reply, std::optional<std::string>(l_trig)) << label;
            EXPECT_TRUE(lp.top_reply_is_artificial) << label;
            if (mode == 3) {
                EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", s_trig, "ab"})) << label;
            }
            for (const auto& ex : raw_exchanges) {
                if (ex.query_id == sp.query_id) {
                    ASSERT_EQ(ex.move_infos.size(), 1U) << label;
                    EXPECT_EQ(ex.move_infos[0].at("raw_first_reply"), s_trig) << label;
                    EXPECT_TRUE(ex.move_infos[0].at("is_artificial_reply").get<bool>()) << label;
                }
            }
        }

        MaybeAppendR4ExtraTraceAndSidecar(label, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    };

    run_stab_case("r5-stab-inherited-pv", 0);
    run_stab_case("r5-root-art-pv-blocked", 1);
    run_stab_case("r5-stab-child-empty-pv", 2);
    run_stab_case("r5-stab-child-tail-pv", 3);

    // Helper for Part B cases 5..9 on BuildEnclosedCornerProblem().
    auto run_enclosed_case = [&](const char* label, int mode) {
        // mode 0: r5-focus-refill-inherited-pv
        // mode 1: r5-focus-refill-child-empty-pv
        // mode 2: r5-fallback-inherited-pv
        // mode 3: r5-root-pass-pv
        // mode 4: r5-root-missing-head-pv
        // mode 5: r5-focus-refill-inherited-art-pv
        TsumegoProblem p = BuildEnclosedCornerProblem();
        p.budget.total_query_budget = 16U;
        p.budget.max_tier2_queries = 6U;
        p.budget.min_candidate_visits = 30U;
        p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms
        bool run_fb = false;
        if (mode == 0 || mode == 1 || mode == 5) {
            p.budget.max_focus_queries = 2U;
            p.budget.max_fallback_queries = 0U;
        } else if (mode == 2) {
            p.budget.max_focus_queries = 0U;
            p.budget.max_fallback_queries = 2U;
            run_fb = true;
        } else {
            p.budget.max_focus_queries = 0U;
            p.budget.max_fallback_queries = 0U;
        }

        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass art_mv{FirstPointIndex(art_mask)};
        const MoveOrPass cand_da = Mv(0, 3); // "da"

        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        std::string root_strict_qid;
        std::string root_lenient_qid;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                const bool is_len = (q.query_id.find("_lenient_") != std::string::npos);
                KataGoResult kr;
                kr.queue_ms = 0U;
                std::array<float, kBoardIntersections> own{};
                own.fill(0.90f);
                kr.root_ownership_defender = own;
                if (q.moves.empty()) {
                    if (is_len) root_lenient_qid = q.query_id;
                    else root_strict_qid = q.query_id;
                    kr.root_visits = 200U;
                    MoveEvalInfo mi;
                    mi.move = cand_da;
                    mi.winrate_defender = 0.98;
                    mi.score_lead_defender = 12.0;
                    mi.policy_prior = 0.90;
                    mi.ownership_defender = own;
                    if (mode == 0 || mode == 1 || mode == 2 || mode == 5) {
                        mi.visits = 10U;
                        mi.pv = (mode == 1)   ? std::vector<MoveOrPass>{cand_da}
                                : (mode == 5) ? std::vector<MoveOrPass>{cand_da, art_mv}
                                              : std::vector<MoveOrPass>{cand_da, MoveOrPass::pass()};
                    } else if (mode == 3) {
                        mi.visits = 200U;
                        mi.pv = {cand_da, MoveOrPass::pass()};
                    } else {
                        mi.visits = 200U;
                        mi.pv = {MoveOrPass::pass()}; // missing candidate head
                    }
                    kr.move_infos.push_back(std::move(mi));
                } else {
                    kr.root_visits = 200U;
                    if (mode == 1) {
                        MoveEvalInfo art_rep;
                        art_rep.move = art_mv;
                        art_rep.visits = 100U;
                        art_rep.ownership_defender = own;
                        // empty pv intentionally
                        kr.move_infos.push_back(std::move(art_rep));
                    }
                }
                RecordRawExchange(&raw_exchanges, q, kr, RootPreMovesLen(p), &art_mask);
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = label;
        opts.manifest_sha256 = std::string(64U, 'e');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = run_fb;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        const auto exported = SerializeTrajectoryRecordJson(p, res, label, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value()) << label;
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        ASSERT_EQ(perf.candidate_evidence.size(), 1U) << label;
        const auto& ce = perf.candidate_evidence[0];
        ASSERT_TRUE(ce.strict_probe.has_value() && ce.lenient_probe.has_value()) << label;
        const auto& sp = *ce.strict_probe;
        const auto& lp = *ce.lenient_probe;

        if (mode == 0) {
            EXPECT_EQ(res.report().best_status, LifeStatus::kDead) << label;
            EXPECT_EQ(sp.visits_source, "focus_refill_single_step") << label;
            EXPECT_FALSE(sp.raw_first_reply.has_value()) << label;
            EXPECT_EQ(sp.first_reply_source, "inherited_from_prior_probe") << label;
            EXPECT_TRUE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.inherited_from_query_id, std::optional<std::string>(root_strict_qid)) << label;
            EXPECT_EQ(lp.inherited_from_query_id, std::optional<std::string>(root_lenient_qid)) << label;
            EXPECT_EQ(sp.inherited_from_response_location, std::optional<std::string>("move_infos[move=da]")) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>("pass")) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", "pass"})) << label;
        } else if (mode == 1) {
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(ce.artificial_dependency_disposition, "blocked_unresolved") << label;
            EXPECT_EQ(sp.visits_source, "focus_refill_single_step") << label;
            const std::string art_str = FormatMoveLabel(art_mv);
            EXPECT_EQ(sp.raw_first_reply, std::optional<std::string>(art_str)) << label;
            EXPECT_TRUE(sp.top_reply_is_artificial) << label;
            EXPECT_EQ(sp.first_reply_source, "raw_response") << label;
            EXPECT_FALSE(sp.pv_inherited) << label;
            for (const auto& ex : raw_exchanges) {
                if (ex.query_id == sp.query_id) {
                    ASSERT_EQ(ex.move_infos.size(), 1U) << label;
                    EXPECT_EQ(ex.move_infos[0].at("raw_first_reply"), art_str) << label;
                    EXPECT_TRUE(ex.move_infos[0].at("is_artificial_reply").get<bool>()) << label;
                }
            }
        } else if (mode == 2) {
            EXPECT_EQ(res.report().best_status, LifeStatus::kDead) << label;
            EXPECT_EQ(sp.visits_source, "fallback_single_step") << label;
            EXPECT_FALSE(sp.raw_first_reply.has_value()) << label;
            EXPECT_EQ(sp.first_reply_source, "inherited_from_prior_probe") << label;
            EXPECT_TRUE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.inherited_from_query_id, std::optional<std::string>(root_strict_qid)) << label;
            EXPECT_EQ(lp.inherited_from_query_id, std::optional<std::string>(root_lenient_qid)) << label;
            EXPECT_EQ(sp.inherited_from_response_location, std::optional<std::string>("move_infos[move=da]")) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>("pass")) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", "pass"})) << label;
        } else if (mode == 3) {
            EXPECT_EQ(res.report().best_status, LifeStatus::kDead) << label;
            EXPECT_EQ(sp.visits_source, "root_move_info") << label;
            EXPECT_EQ(sp.raw_first_reply, std::optional<std::string>("pass")) << label;
            EXPECT_EQ(sp.first_reply_source, "raw_response") << label;
            EXPECT_FALSE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", "pass"})) << label;
        } else if (mode == 4) {
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(sp.visits_source, "root_move_info") << label;
            EXPECT_EQ(sp.raw_first_reply, std::optional<std::string>("pass")) << label;
            EXPECT_EQ(sp.first_reply_source, "raw_response") << label;
            EXPECT_FALSE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"pass"})) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>("pass")) << label;
        } else {
            // mode 5: focus refill returns empty move_infos while inheriting artificial reply from root PV
            // -> raw_first_reply=null, effective_top_reply_is_artificial=true, blocked_unresolved!
            const std::string art_str = FormatMoveLabel(art_mv);
            EXPECT_TRUE(res.report().best_moves.empty()) << label;
            EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown) << label;
            EXPECT_EQ(ce.artificial_dependency_disposition, "blocked_unresolved") << label;
            EXPECT_EQ(sp.visits_source, "focus_refill_single_step") << label;
            EXPECT_FALSE(sp.raw_first_reply.has_value()) << label;
            EXPECT_FALSE(sp.top_reply_is_artificial) << label;
            EXPECT_EQ(sp.first_reply_source, "inherited_from_prior_probe") << label;
            EXPECT_TRUE(sp.pv_inherited) << label;
            EXPECT_EQ(sp.inherited_from_query_id, std::optional<std::string>(root_strict_qid)) << label;
            EXPECT_EQ(lp.inherited_from_query_id, std::optional<std::string>(root_lenient_qid)) << label;
            EXPECT_EQ(sp.inherited_from_response_location, std::optional<std::string>("move_infos[move=da]")) << label;
            EXPECT_EQ(sp.effective_first_reply, std::optional<std::string>(art_str)) << label;
            EXPECT_TRUE(sp.effective_top_reply_is_artificial) << label;
            EXPECT_EQ(sp.effective_pv, (std::vector<std::string>{"da", art_str})) << label;
        }

        MaybeAppendR4ExtraTraceAndSidecar(label, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    };

    run_enclosed_case("r5-focus-refill-inherited-pv", 0);
    run_enclosed_case("r5-focus-refill-child-empty-pv", 1);
    run_enclosed_case("r5-fallback-inherited-pv", 2);
    run_enclosed_case("r5-root-pass-pv", 3);
    run_enclosed_case("r5-root-missing-head-pv", 4);
    run_enclosed_case("r5-focus-refill-inherited-art-pv", 5);

    // Part B case 11: kGameHistory with 2 pre_moves — root has continuation_depth=0 & null first reply,
    // child focus refill has continuation_depth=1 & empty pv artificial reply.
    {
        TsumegoProblem p = BuildSmallHistoryCornerProblem();
        p.budget.total_query_budget = 16U;
        p.budget.max_focus_queries = 2U;
        p.budget.max_tier2_queries = 4U;
        p.budget.max_fallback_queries = 0U;
        p.budget.min_candidate_visits = 30U;
        p.budget.timeout_ms = 60000U; // I9: test fixture budget only; production timeout_ms default stays 5000 ms

        const auto pre_ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(pre_ctx.has_value());
        const auto pre_frame = FrameTsumegoProblem(p, *pre_ctx, FramingConfig{});
        ASSERT_TRUE(pre_frame.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*pre_frame);
        const MoveOrPass art_mv{FirstPointIndex(art_mask)};
        const MoveOrPass cand_da = Mv(0, 3);
        const std::size_t pre_len = RootPreMovesLen(p);
        ASSERT_EQ(pre_len, 2U);

        SolverStagePerfStats perf;
        std::vector<CapturedRawExchange> raw_exchanges;
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&](const KataGoQuery& q, std::stop_token)
                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr;
                kr.queue_ms = 0U;
                std::array<float, kBoardIntersections> own{};
                own.fill(0.90f);
                kr.root_ownership_defender = own;
                if (q.moves.size() == pre_len) {
                    kr.root_visits = 200U;
                    MoveEvalInfo mi;
                    mi.move = cand_da;
                    mi.visits = 10U;
                    mi.winrate_defender = 0.98;
                    mi.score_lead_defender = 12.0;
                    mi.policy_prior = 0.90;
                    mi.pv = {cand_da};
                    mi.ownership_defender = own;
                    kr.move_infos.push_back(std::move(mi));
                } else {
                    kr.root_visits = 200U;
                    MoveEvalInfo art_rep;
                    art_rep.move = art_mv;
                    art_rep.visits = 100U;
                    art_rep.ownership_defender = own;
                    // empty pv intentionally
                    kr.move_infos.push_back(std::move(art_rep));
                }
                RecordRawExchange(&raw_exchanges, q, kr, pre_len, &art_mask);
                co_return kr;
            });

        KataGoFramedSolverOptions opts;
        opts.problem_id = "r5-hist-root-and-child-empty-pv";
        opts.manifest_sha256 = std::string(64U, 'f');
        opts.run_tier2_verification = true;
        opts.run_fallback_sweep = false;
        opts.perf_stats_out = &perf;
        opts.elapsed_ms_clock = []() { return 5U; };
        KataGoFramedSolver solver(engine, opts);
        std::stop_source ss;
        auto fut = boost::asio::co_spawn(
            io, solver.async_solve_with_export(p, ss.get_token(), nullptr), boost::asio::use_future);
        io.run();
        const SolveWithExportResult res = fut.get();
        EXPECT_TRUE(res.report().best_moves.empty());
        EXPECT_EQ(res.report().best_status, LifeStatus::kUnknown);
        const auto exported = SerializeTrajectoryRecordJson(p, res, opts.problem_id, opts.manifest_sha256);
        ASSERT_TRUE(exported.has_value());
        const nlohmann::json j = nlohmann::json::parse(*exported);
        VerifyLedgerPartition(j);
        VerifyPerfQueryRecordsMatchTrace(j, perf);
        ASSERT_EQ(perf.candidate_evidence.size(), 1U);
        const auto& ce = perf.candidate_evidence[0];
        EXPECT_EQ(ce.artificial_dependency_disposition, "blocked_unresolved");
        ASSERT_TRUE(ce.strict_probe.has_value());
        const std::string art_str = FormatMoveLabel(art_mv);
        EXPECT_EQ(ce.strict_probe->raw_first_reply, std::optional<std::string>(art_str));
        EXPECT_TRUE(ce.strict_probe->top_reply_is_artificial);
        bool saw_root = false;
        bool saw_child = false;
        for (const auto& ex : raw_exchanges) {
            if (ex.continuation_depth == 0U) {
                saw_root = true;
                ASSERT_EQ(ex.move_infos.size(), 1U);
                EXPECT_TRUE(ex.move_infos[0].at("raw_first_reply").is_null());
                EXPECT_FALSE(ex.move_infos[0].at("is_artificial_reply").get<bool>());
            } else if (ex.continuation_depth == 1U) {
                saw_child = true;
                ASSERT_EQ(ex.move_infos.size(), 1U);
                EXPECT_EQ(ex.move_infos[0].at("raw_first_reply"), art_str);
                EXPECT_TRUE(ex.move_infos[0].at("is_artificial_reply").get<bool>());
            }
        }
        EXPECT_TRUE(saw_root);
        EXPECT_TRUE(saw_child);
        MaybeAppendR4ExtraTraceAndSidecar(opts.problem_id, *exported, perf);
        MaybeAppendR3HandoffRecord(p, j, opts, perf, raw_exchanges);
    }
}

} // namespace
} // namespace tsumego::v1
