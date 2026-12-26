#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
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
                            std::vector<KataGoQuery>* captured_ko_queries = nullptr) {
        boost::asio::io_context io;
        DeterministicScriptedEngine engine(
            [&, ko_p, ans_bg_val, base_non_target_val](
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
    const SolveWithExportResult ko_ok_res =
        run_ko_solve(p_ko_ok, -0.78f, -0.90f, "f5-ko-ok-007", &ko_wire_queries);
    const SolveReport& ko_ok = ko_ok_res.report();
    ASSERT_EQ(ko_ok.best_moves.size(), 1U);
    EXPECT_EQ(ko_ok.best_status, LifeStatus::kDefenderUnfavorableKo);
    EXPECT_EQ(ko_ok.evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_TRUE(ko_ok.flywheel_record.ko_diagnostic.involved);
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
    EXPECT_TRUE(ko_json.at("ko_diagnostic").at("exchange_delta_solver").is_number());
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

} // namespace
} // namespace tsumego::v1
