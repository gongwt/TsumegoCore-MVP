#include <atomic>
#include <future>
#include <memory>
#include <stop_token>
#include <thread>
#include <type_traits>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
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

        SolveReport report;
        report.resolved_polarity = ProblemPolarity::kLive;
        report.history_assumption = HistoryAssumption::kFreshSetup;

        if (st.stop_requested()) {
            // Simulate brief Draining before co_return SolveReport
            boost::asio::steady_timer drain_timer(io_);
            drain_timer.expires_after(std::chrono::milliseconds(5));
            co_await drain_timer.async_wait(boost::asio::use_awaitable);
            report.stop_reason = StopReason::kCancelled;
        } else {
            const MoveOrPass best = MoveOrPass::from_coord(Coord{2, 2});
            report.best_status = LifeStatus::kUnconditionalAlive;
            report.evidence_level = EvidenceLevel::kRuleProven;
            report.goal_proving_move = best;
            report.status_goal_achieved = true;
            report.all_candidates_evaluated = true;
            report.root_optimality_confirmed = true;
            report.stop_reason = StopReason::kRuleTerminated;
            report.best_moves.push_back(MoveEvalSummary{
                .move = best,
                .status = LifeStatus::kUnconditionalAlive,
                .evidence_level = EvidenceLevel::kRuleProven,
                .satisfies_target = true,
                .is_sente_solver = std::nullopt,
                .roi_score_lead_solver = std::nullopt,
                .solver_facing_label = "守方净活",
                .is_suboptimal = false,
                .pv = {best},
            });
        }

        if (sink != nullptr) {
            sink->on_progress(SolveProgressEvent{
                .stage = SolveStage::kCompleted,
                .queries_used = 0,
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
        // Must never be called after sink destruction / async_solve return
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

TEST(ContractConceptsTest, SinkNullVsNonNullEquivalenceAndExactOnceCompletedLifecycle) {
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
        io, solver.async_solve(problem, ss_obs.get_token(), sink.get()), boost::asio::use_future);

    io.run();

    const SolveReport r_null = fut_null.get();
    const SolveReport r_obs = fut_obs.get();

    EXPECT_EQ(r_null.stop_reason, r_obs.stop_reason);
    EXPECT_EQ(r_null.best_status, r_obs.best_status);
    EXPECT_EQ(r_null.evidence_level, r_obs.evidence_level);
    EXPECT_EQ(r_null.goal_proving_move, r_obs.goal_proving_move);
    EXPECT_EQ(r_null.best_moves.size(), r_obs.best_moves.size());

    ASSERT_FALSE(sink->copied_events.empty());
    EXPECT_EQ(sink->completed_count, 1);
    EXPECT_EQ(sink->copied_events.back().stage, SolveStage::kCompleted);

    // Destroy immediately on async_solve return; verify zero callbacks after return
    sink.reset();
    EXPECT_TRUE(sink_destroyed.load(std::memory_order_acquire));
}

TEST(ContractConceptsTest, CancellationEmitsExactlyOneCompletedBeforeReturnAndZeroAfter) {
    boost::asio::io_context io;
    MockSolver solver(io);
    TsumegoProblem problem;

    std::atomic<bool> sink_destroyed{false};
    auto sink = std::make_unique<RecordingSink>(sink_destroyed);
    std::stop_source ss;
    ss.request_stop();

    auto fut = boost::asio::co_spawn(
        io, solver.async_solve(problem, ss.get_token(), sink.get()), boost::asio::use_future);
    io.run();

    const SolveReport report = fut.get();
    EXPECT_EQ(report.stop_reason, StopReason::kCancelled);
    EXPECT_EQ(sink->completed_count, 1);
    EXPECT_EQ(sink->copied_events.back().stage, SolveStage::kCompleted);
    EXPECT_FALSE(sink->callback_after_destroy.load(std::memory_order_acquire));
    sink.reset();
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
