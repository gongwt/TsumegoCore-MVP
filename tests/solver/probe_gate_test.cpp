#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_future.hpp>
#include <gtest/gtest.h>

#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
#include "solver/probe_orchestrator.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"

namespace {

using namespace tsumego::v1;

BoardState BoardFromSgfSetup(std::string_view sgf_text) {
    const auto parsed = ParseSgf(sgf_text);
    EXPECT_TRUE(parsed.has_value()) << sgf_text;
    const auto converted = ExtractSgfRootSetup(*parsed);
    EXPECT_TRUE(converted.has_value()) << sgf_text;
    return converted->board;
}

Coord SgfCoord(std::string_view text) {
    const auto c = ParseSgfCoord(text);
    EXPECT_TRUE(c.has_value()) << text;
    return c.value_or(Coord{0, 0});
}

MoveOrPass SgfMove(std::string_view text) {
    return MoveOrPass::from_coord(SgfCoord(text));
}

std::array<float, kBoardIntersections> UniformOwnership(float val) {
    std::array<float, kBoardIntersections> arr{};
    arr.fill(val);
    return arr;
}

class MockKataGoClient final : public IKataGoClient {
public:
    using Handler = std::function<boost::asio::awaitable<Expected<KataGoResult, EngineError>>(
        const KataGoQuery&, std::stop_token)>;

    explicit MockKataGoClient(Handler handler) : handler_(std::move(handler)) {}

    boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query,
        std::stop_token st) override {
        recorded_queries.push_back(query);
        ++in_flight;
        max_concurrent_in_flight = std::max(max_concurrent_in_flight, in_flight);
        auto res = co_await handler_(query, st);
        --in_flight;
        co_return res;
    }

    std::vector<KataGoQuery> recorded_queries;
    std::size_t in_flight = 0;
    std::size_t max_concurrent_in_flight = 0;

private:
    Handler handler_;
};

template <typename T>
T RunCoro(boost::asio::io_context& io, boost::asio::awaitable<T> coro) {
    auto fut = boost::asio::co_spawn(io, std::move(coro), boost::asio::use_future);
    io.restart();
    io.run();
    return fut.get();
}

const FramedProbe* FindProbeForQuery(const FramedProbeSet& framed, const KataGoQuery& q) {
    for (const FramedProbe& fp : framed.probes) {
        if (q.query_id.find("_strict_") != std::string::npos && fp.variant == ProbeVariant::kStrict) {
            return &fp;
        }
        if (q.query_id.find("_lenient_") != std::string::npos && fp.variant == ProbeVariant::kLenient) {
            return &fp;
        }
        if (q.query_id.find("_equal_") != std::string::npos && fp.variant == ProbeVariant::kEqual) {
            return &fp;
        }
    }
    return nullptr;
}

const ProbeQueryTrace* FindTraceByQueryId(
    const ProbeOrchestrationResult& res,
    std::string_view query_id) {
    for (const ProbeQueryTrace& t : res.query_traces) {
        if (t.diagnostic.query_id == query_id) {
            return &t;
        }
    }
    return nullptr;
}

TEST(ProbeGateTest, OneVisitUnframedKillProofExemptFromVisitsGateWithZeroRefillBudget) {
    // 1-liberty Black target chain at `ba` `(0,1)` (`AB[ba]AW[aa][bb][ca][da][db][ac][bc][cc]`?
    // Wait: White to play at `aa` `(0,0)` captures Black `ba` `(0,1)` directly if `ba`'s ONLY liberty is `aa`!):
    // Setup: B at `(0,1)=ba`; W at `(0,2)=ca`, `(1,1)=bb`, `(0,3)=da`, `(1,2)=cb`, `(2,0)=ac`, `(2,1)=bc`, `(2,2)=cc`.
    // Wait: `ba`'s neighbors are `(0,0)=aa`(empty), `(0,2)=ca`(W), `(1,1)=bb`(W) -> 1 liberty `aa`!
    // Playing W at `aa` captures `ba` cleanly in 1 move -> EvaluateCandidateMoveProof returns kDead + kRuleProven!
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][da][cb][ac][bc][cc])");

    TsumegoProblem prob;
    prob.initial_board = kill_board;
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.history_origin = HistoryOrigin::kSetupPosition;
    prob.budget.total_query_budget = 2U; // Only enough for 2 root base probes; ZERO refill budget!
    prob.budget.max_focus_queries = 0U;
    prob.budget.min_candidate_visits = 30U;

    const auto root_res = EvaluateRootProblem(prob);
    ASSERT_TRUE(root_res.has_value());
    ASSERT_FALSE(root_res->root_proof.proven);
    const ResolvedProblemContext& ctx = root_res->context;

    const auto framed = FrameTsumegoProblem(prob, ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    const MoveOrPass kill_mv = SgfMove("aa");
    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        KataGoResult r;
        r.root_visits = 100U;
        r.root_ownership_defender = UniformOwnership(-0.8F);
        // Engine reports kill move `aa` with ONLY 1 visit (< 30) and NO ownership!
        MoveEvalInfo info;
        info.move = kill_mv;
        info.visits = 1U;
        info.winrate_defender = 0.05;
        info.score_lead_defender = -20.0;
        info.policy_prior = 0.90;
        info.ownership_defender = std::nullopt;
        info.pv = {kill_mv};
        r.move_infos.push_back(std::move(info));
        (void)q;
        co_return r;
    });

    ProbeOrchestrationOptions opts;
    opts.include_focus_candidates = false; // Force discovery exclusively through 1-visit root move_infos!

    boost::asio::io_context io;
    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier1ProbeOrchestration(
            prob, ctx, *framed, tracker, client, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    // Must grant kRuleProven(kDead) directly into best_moves even with visits==1 and 0 refill budget!
    EXPECT_EQ(client.recorded_queries.size(), 2U);
    EXPECT_EQ(tracker.export_budget_stats().focus_and_refill_queries, 0U);
    ASSERT_EQ(res->rule_proven_candidates.size(), 1U);
    EXPECT_EQ(res->rule_proven_candidates[0], kill_mv);

    const auto evals = tracker.evaluated_candidates();
    ASSERT_EQ(evals.size(), 1U);
    EXPECT_EQ(evals[0].move, kill_mv);
    EXPECT_EQ(evals[0].status, LifeStatus::kDead);
    EXPECT_EQ(evals[0].evidence_level, EvidenceLevel::kRuleProven);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(ProbeGateTest, ConcurrentDualProbesTriggerEqualAndSingleStepRefillUsesRootVisitsAndOwnership) {
    // 4x4 closed corner: B@(0,1),(1,0),(1,1) enclosed by W at row/col 2; legal empty ROI move `da` needs refill.
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.history_origin = HistoryOrigin::kSetupPosition;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    const MoveOrPass cand_da = SgfMove("da");
    const MoveOrPass cand_dd = SgfMove("dd");
    boost::asio::io_context io;

    // Concurrent mock: yields to io_context timer once so both strict & lenient overlap in flight simultaneously!
    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        boost::asio::steady_timer timer(io, std::chrono::milliseconds(5));
        co_await timer.async_wait(boost::asio::use_awaitable);

        const FramedProbe* fp = FindProbeForQuery(*framed, q);
        EXPECT_NE(fp, nullptr) << q.query_id;

        KataGoResult r;
        if (q.moves.empty()) {
            // Root probes: strict kills cand_da (-0.85), lenient saves cand_da (+0.85) -> ko flip!
            // Also include cand_dd with only 5 visits on strict so cand_dd MUST trigger single-step refill!
            const float target_val = (fp->variant == ProbeVariant::kStrict) ? -0.85F : +0.85F;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(target_val);

            MoveEvalInfo m1;
            m1.move = cand_da;
            m1.visits = 120U;
            m1.winrate_defender = (fp->variant == ProbeVariant::kStrict) ? 0.1 : 0.9;
            m1.score_lead_defender = (fp->variant == ProbeVariant::kStrict) ? -10.0 : +10.0;
            m1.policy_prior = 0.80;
            m1.ownership_defender = UniformOwnership(target_val);
            m1.pv = {cand_da};
            r.move_infos.push_back(m1);

            MoveEvalInfo m2;
            m2.move = cand_dd;
            m2.visits = (fp->variant == ProbeVariant::kStrict) ? 5U : 50U; // Insufficient on strict -> needs refill!
            m2.winrate_defender = 0.7;
            m2.score_lead_defender = +5.0;
            m2.policy_prior = 0.50;
            m2.ownership_defender = UniformOwnership(0.75F);
            m2.pv = {cand_dd};
            r.move_infos.push_back(m2);
        } else {
            // Single-step refill for cand_dd on strict:
            // Put decoy LOW visits (2) in move_infos (which are opponent replies!), and HIGH root_visits (800)
            // + root_ownership_defender on the new root!
            r.root_visits = 800U;
            r.root_winrate_defender = 0.88;
            r.root_score_lead_defender = +6.5;
            r.root_ownership_defender = UniformOwnership(+0.82F);

            MoveEvalInfo opp_reply;
            opp_reply.move = SgfMove("db");
            opp_reply.visits = 2U; // Must NOT be confused with candidate's root_visits!
            r.move_infos.push_back(opp_reply);
        }
        co_return r;
    });

    ProbeOrchestrationOptions opts;
    opts.include_focus_candidates = false;
    opts.explicit_candidates = {cand_da, cand_dd};
    opts.solver_config.default_max_visits = 800U;

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier1ProbeOrchestration(
            prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    // 1. Base root probes ran concurrently (overlap == 2)
    EXPECT_EQ(client.max_concurrent_in_flight, 2U);
    // 2. Ko flip on cand_da unlocked and dispatched kEqual root probe
    EXPECT_TRUE(res->equal_root_probe_dispatched);
    EXPECT_TRUE(tracker.ko_flip_observed());
    EXPECT_EQ(tracker.export_budget_stats().root_probe_queries, 3U);
    // 3. Exactly 1 single-step refill dispatched (for cand_dd on strict), inheriting max_visits=800
    EXPECT_EQ(tracker.export_budget_stats().focus_and_refill_queries, 1U);
    ASSERT_EQ(client.recorded_queries.size(), 4U);

    // 4. Both cand_da (strict+lenient+equal) and cand_dd (strict refilled from root_visits + lenient) pass gate
    EXPECT_NE(std::find(res->gate_passed_candidates.begin(), res->gate_passed_candidates.end(), cand_da),
              res->gate_passed_candidates.end());
    EXPECT_NE(std::find(res->gate_passed_candidates.begin(), res->gate_passed_candidates.end(), cand_dd),
              res->gate_passed_candidates.end());

    // 5. Verify refill query path, max_visits=800, root_visits=800, and trace metadata
    bool verified_refill_trace = false;
    for (const KataGoQuery& q : client.recorded_queries) {
        if (!q.moves.empty()) {
            ASSERT_EQ(q.moves.size(), 1U);
            EXPECT_EQ(q.moves[0].color, Color::kBlack);
            EXPECT_EQ(q.moves[0].move, cand_dd);
            EXPECT_EQ(q.max_visits, 800U);

            const ProbeQueryTrace* trace = FindTraceByQueryId(*res, q.query_id);
            ASSERT_NE(trace, nullptr);
            EXPECT_EQ(trace->diagnostic.probe_id, "single_step_refill");
            EXPECT_EQ(trace->target_candidate, cand_dd);
            EXPECT_EQ(trace->requested_max_visits, 800U);
            EXPECT_EQ(trace->actual_visits, 800U);
            EXPECT_TRUE(trace->has_ownership);
            EXPECT_EQ(trace->move_path.size(), 1U);
            verified_refill_trace = true;
        }
    }
    EXPECT_TRUE(verified_refill_trace);

    for (const CandidateProbeBundle& b : res->candidates) {
        if (b.move == cand_dd) {
            ASSERT_TRUE(b.strict_evidence.has_value());
            EXPECT_TRUE(b.strict_evidence->from_single_step_refill);
            EXPECT_EQ(b.strict_evidence->visits, 800U);
            EXPECT_TRUE(b.strict_evidence->ownership_defender.has_value());
        }
    }
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(ProbeGateTest, LowVisitsZeroBudgetMissingEqualAndTruncatedRefillForceUnresolvedWhileUntriedStayUnchecked) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");

    const MoveOrPass cand_da = SgfMove("da");
    const MoveOrPass cand_dd = SgfMove("dd");

    // Case 1 (L1 #1): strict sufficient (100 visits), lenient only 1 visit, max_focus_queries = 0 -> unresolved;
    // untried cand_dd stays in unchecked_candidates!
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.max_focus_queries = 0U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            KataGoResult r;
            r.root_visits = 400U;
            r.root_ownership_defender = UniformOwnership(+0.80F);

            MoveEvalInfo m1;
            m1.move = cand_da;
            m1.visits = (fp->variant == ProbeVariant::kStrict) ? 100U : 1U;
            m1.ownership_defender = UniformOwnership(+0.80F);
            r.move_infos.push_back(m1);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da, cand_dd};
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_TRUE(res->gate_passed_candidates.empty());
        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], cand_da);
        EXPECT_EQ(res->stop_reason, StopReason::kBudgetExhausted);

        const auto unres = tracker.unresolved_candidates();
        ASSERT_EQ(unres.size(), 1U);
        EXPECT_EQ(unres[0].move, cand_da);
        EXPECT_EQ(unres[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(unres[0].evidence_level, EvidenceLevel::kUnresolved);

        // Untried ROI move cand_dd & pass remain unchecked
        const auto unchecked = tracker.unchecked_candidates();
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_dd), unchecked.end());
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), MoveOrPass::pass()), unchecked.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Case 2 (L1 #2): Single-step refill ends early returning root_visits=12 (< 30) OR root_ownership=nullopt
    for (const bool missing_ownership_only : {false, true}) {
        SCOPED_TRACE(missing_ownership_only ? "missing_ownership_only" : "low_root_visits");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult r;
            if (q.moves.empty()) {
                r.root_visits = 100U;
                r.root_ownership_defender = UniformOwnership(+0.75F);
                MoveEvalInfo m1;
                m1.move = cand_da;
                m1.visits = 5U; // Triggers refill on both probes
                m1.ownership_defender = UniformOwnership(+0.75F);
                r.move_infos.push_back(m1);
            } else {
                // Early termination / missing ownership on refill query
                r.root_visits = missing_ownership_only ? 800U : 12U;
                if (!missing_ownership_only) {
                    r.root_ownership_defender = UniformOwnership(+0.85F);
                } else {
                    r.root_ownership_defender = std::nullopt;
                }
            }
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());

        EXPECT_TRUE(res->gate_passed_candidates.empty());
        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], cand_da);
        ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
        EXPECT_EQ(tracker.unresolved_candidates()[0].move, cand_da);
        EXPECT_EQ(tracker.unresolved_candidates()[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(tracker.unresolved_candidates()[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Case 3: Missing 3rd probe (`kEqual`) due to zero remaining budget when ko flip occurs
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.total_query_budget = 2U; // strict + lenient use all 2; kEqual blocked!
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            const float val = (fp->variant == ProbeVariant::kStrict) ? -0.85F : +0.85F;
            KataGoResult r;
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(val);
            MoveEvalInfo m1;
            m1.move = cand_da;
            m1.visits = 100U;
            m1.ownership_defender = UniformOwnership(val);
            r.move_infos.push_back(m1);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());

        EXPECT_FALSE(res->equal_root_probe_dispatched);
        EXPECT_TRUE(tracker.ko_flip_observed());
        EXPECT_EQ(res->stop_reason, StopReason::kBudgetExhausted);
        EXPECT_TRUE(res->gate_passed_candidates.empty());
        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], cand_da);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, RulesOverriddenMidFlightVoidsEngineEstimatesPreservesRuleProofAndArbitratesStopReason) {
    // 1-liberty kill board: `aa` is unframed kRuleProven(kDead), `db` relies on engine, `dd` untried!
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][da][cb][ac][bc][cc])");

    const MoveOrPass proven_aa = SgfMove("aa");
    const MoveOrPass engine_db = SgfMove("db");
    const MoveOrPass untried_dd = SgfMove("dd");

    for (const bool also_cancel_externally : {false, true}) {
        SCOPED_TRACE(also_cancel_externally ? "concurrent_cancel_and_rules_err" : "standalone_rules_err");
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        std::stop_source ss;
        std::string offending_qid;

        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            if (fp != nullptr && fp->variant == ProbeVariant::kStrict && q.moves.empty()) {
                // strict root succeeds cleanly, giving engine_db 5 visits (triggers refill later)
                KataGoResult r;
                r.root_visits = 200U;
                r.root_ownership_defender = UniformOwnership(-0.7F);
                MoveEvalInfo m_db;
                m_db.move = engine_db;
                m_db.visits = 5U;
                m_db.ownership_defender = UniformOwnership(-0.7F);
                r.move_infos.push_back(m_db);
                co_return r;
            }
            if (fp != nullptr && fp->variant == ProbeVariant::kLenient && q.moves.empty()) {
                // lenient root returns kRulesOverridden mid-flight!
                offending_qid = q.query_id;
                if (also_cancel_externally) {
                    ss.request_stop();
                }
                co_return tl::unexpected(EngineError{
                    .code = EngineErrorCode::kRulesOverridden,
                    .message = "Rules chinese-ogs not supported by neural net, using tromp-taylor instead",
                    .query_id = q.query_id,
                    .actual_rules = "tromp-taylor",
                });
            }
            // Should never even dispatch refills after engine_path_aborted
            ADD_FAILURE() << "Unexpected query dispatched after rules override: " << q.query_id;
            co_return KataGoResult{};
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {proven_aa, engine_db, untried_dd};

        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_TRUE(res->engine_path_aborted);
        EXPECT_TRUE(res->rules_overridden);
        ASSERT_TRUE(res->error_detail.has_value());
        EXPECT_EQ(res->error_detail->actual_rules, "tromp-taylor");
        EXPECT_EQ(res->error_detail->query_id, offending_qid);

        // StopReasonPriority: kCancelled (6) > kEngineError (4)
        if (also_cancel_externally) {
            EXPECT_EQ(res->stop_reason, StopReason::kCancelled);
            EXPECT_NE(std::find(res->observed_stop_reasons.begin(),
                                res->observed_stop_reasons.end(),
                                StopReason::kEngineError),
                      res->observed_stop_reasons.end());
        } else {
            EXPECT_EQ(res->stop_reason, StopReason::kEngineError);
        }

        // Independent unframed kRuleProven `proven_aa` MUST be preserved!
        const auto evals = tracker.evaluated_candidates();
        ASSERT_EQ(evals.size(), 1U);
        EXPECT_EQ(evals[0].move, proven_aa);
        EXPECT_EQ(evals[0].status, LifeStatus::kDead);
        EXPECT_EQ(evals[0].evidence_level, EvidenceLevel::kRuleProven);

        // Attempted `engine_db` engine estimate MUST be voided into unresolved_moves
        EXPECT_TRUE(res->gate_passed_candidates.empty());
        const auto unres = tracker.unresolved_candidates();
        ASSERT_EQ(unres.size(), 1U);
        EXPECT_EQ(unres[0].move, engine_db);
        EXPECT_EQ(unres[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(unres[0].evidence_level, EvidenceLevel::kUnresolved);

        // Untried `untried_dd` remains in unchecked_candidates
        const auto unchecked = tracker.unchecked_candidates();
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), untried_dd), unchecked.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, RefillRevokesPreliminaryFlipAndDispatchesEqualRootOnFirstConfirmedFlip) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass cand_da = SgfMove("da");

    // Subcase A: 1-visit strict root triggers preliminary flip vs lenient (+0.85),
    // then strict refill converges to +0.85 -> preliminary flip must be revoked and candidate passes gate without kEqual.
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            EXPECT_NE(fp, nullptr);
            KataGoResult r;
            if (q.moves.empty()) {
                const float ownership_val = (fp->variant == ProbeVariant::kStrict) ? -0.85F : +0.85F;
                r.root_visits = 200U;
                r.root_ownership_defender = UniformOwnership(ownership_val);
                MoveEvalInfo m1;
                m1.move = cand_da;
                m1.visits = (fp->variant == ProbeVariant::kStrict) ? 1U : 100U;
                m1.ownership_defender = UniformOwnership(ownership_val);
                m1.policy_prior = 0.80;
                r.move_infos.push_back(m1);
            } else {
                EXPECT_EQ(fp->variant, ProbeVariant::kStrict);
                r.root_visits = 800U;
                r.root_winrate_defender = 0.90;
                r.root_score_lead_defender = +8.0;
                r.root_ownership_defender = UniformOwnership(+0.85F);
            }
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        opts.solver_config.default_max_visits = 800U;

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_FALSE(res->equal_root_probe_dispatched);
        EXPECT_FALSE(tracker.ko_flip_observed());
        EXPECT_EQ(tracker.export_budget_stats().root_probe_queries, 2U);
        EXPECT_EQ(tracker.export_budget_stats().focus_and_refill_queries, 1U);
        EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);
        EXPECT_TRUE(res->unresolved_candidates.empty());
        ASSERT_EQ(res->gate_passed_candidates.size(), 1U);
        EXPECT_EQ(res->gate_passed_candidates[0], cand_da);

        bool found_bundle = false;
        for (const CandidateProbeBundle& b : res->candidates) {
            if (b.move == cand_da) {
                found_bundle = true;
                EXPECT_FALSE(b.ko_flip_observed);
                EXPECT_FALSE(b.needs_equal_probe);
                EXPECT_FALSE(b.equal_evidence.has_value());
            }
        }
        EXPECT_TRUE(found_bundle);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B: No flip at root (1-visit strict +0.80 vs 100-visit lenient +0.85),
    // single-step refill exhausts max_focus_queries=1 and gives strict -0.85 (first confirmed flip!).
    // Orchestrator must dispatch kRootEqualProbe (1 available slot, total budget 32) instead of failing on exhausted refill quota.
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.total_query_budget = 32U;
        prob.budget.max_focus_queries = 1U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            EXPECT_NE(fp, nullptr);
            KataGoResult r;
            if (q.moves.empty()) {
                if (fp->variant == ProbeVariant::kStrict) {
                    r.root_visits = 200U;
                    r.root_ownership_defender = UniformOwnership(+0.80F);
                    MoveEvalInfo m1;
                    m1.move = cand_da;
                    m1.visits = 1U;
                    m1.ownership_defender = UniformOwnership(+0.80F);
                    r.move_infos.push_back(m1);
                } else if (fp->variant == ProbeVariant::kLenient) {
                    r.root_visits = 200U;
                    r.root_ownership_defender = UniformOwnership(+0.85F);
                    MoveEvalInfo m1;
                    m1.move = cand_da;
                    m1.visits = 100U;
                    m1.ownership_defender = UniformOwnership(+0.85F);
                    r.move_infos.push_back(m1);
                } else {
                    r.root_visits = 200U;
                    r.root_ownership_defender = UniformOwnership(-0.80F);
                    MoveEvalInfo m1;
                    m1.move = cand_da;
                    m1.visits = 120U;
                    m1.ownership_defender = UniformOwnership(-0.80F);
                    r.move_infos.push_back(m1);
                }
            } else {
                EXPECT_EQ(fp->variant, ProbeVariant::kStrict);
                r.root_visits = 800U;
                r.root_winrate_defender = 0.10;
                r.root_score_lead_defender = -9.0;
                r.root_ownership_defender = UniformOwnership(-0.85F);
            }
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        opts.solver_config.default_max_visits = 800U;

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_TRUE(res->equal_root_probe_dispatched);
        EXPECT_TRUE(tracker.ko_flip_observed());
        EXPECT_EQ(tracker.export_budget_stats().root_probe_queries, 3U);
        EXPECT_EQ(tracker.export_budget_stats().focus_and_refill_queries, 1U);
        EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);
        EXPECT_TRUE(res->unresolved_candidates.empty());
        ASSERT_EQ(res->gate_passed_candidates.size(), 1U);
        EXPECT_EQ(res->gate_passed_candidates[0], cand_da);

        bool found_bundle = false;
        for (const CandidateProbeBundle& b : res->candidates) {
            if (b.move == cand_da) {
                found_bundle = true;
                EXPECT_TRUE(b.ko_flip_observed);
                EXPECT_TRUE(b.needs_equal_probe);
                EXPECT_TRUE(b.equal_evidence.has_value());
            }
        }
        EXPECT_TRUE(found_bundle);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, WallClockDeadlineCancelsInFlightRootProbesAndRejectsLateSufficientResponses) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass cand_da = SgfMove("da");
    const MoveOrPass cand_zero = SgfMove("db");
    const MoveOrPass cand_untried = SgfMove("dd");

    // Subcase A: Two slow uncooperative root probes both finish at ~80 ms (> 25 ms budget) with sufficient move_infos.
    // Even without entering refill, deadline must signal stop_token, reject post-deadline gate passage, report kTimeout,
    // move positive-visit cand_da to unresolved_candidates, and keep zero-visit/omitted candidates in unchecked_candidates.
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 25U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        std::atomic<uint32_t> stop_signals_seen{0};
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            std::stop_callback cb(st, [&stop_signals_seen]() noexcept {
                stop_signals_seen.fetch_add(1U, std::memory_order_relaxed);
            });
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(80));
            co_await timer.async_wait(boost::asio::use_awaitable);
            if (st.stop_requested() && stop_signals_seen.load(std::memory_order_relaxed) == 0U) {
                stop_signals_seen.fetch_add(1U, std::memory_order_relaxed);
            }

            KataGoResult r;
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            MoveEvalInfo m1;
            m1.move = cand_da;
            m1.visits = 200U;
            m1.ownership_defender = UniformOwnership(+0.85F);
            r.move_infos.push_back(m1);

            MoveEvalInfo m_zero;
            m_zero.move = cand_zero;
            m_zero.visits = 0U;
            m_zero.ownership_defender = UniformOwnership(+0.85F);
            r.move_infos.push_back(m_zero);
            (void)q;
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da, cand_zero, cand_untried};

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_EQ(stop_signals_seen.load(), 2U);
        EXPECT_TRUE(res->gate_passed_candidates.empty());
        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], cand_da);
        const auto unres = tracker.unresolved_candidates();
        ASSERT_EQ(unres.size(), 1U);
        EXPECT_EQ(unres[0].move, cand_da);
        EXPECT_EQ(unres[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(unres[0].evidence_level, EvidenceLevel::kUnresolved);

        const auto unchecked = tracker.unchecked_candidates();
        EXPECT_EQ(std::find(unchecked.begin(), unchecked.end(), cand_da), unchecked.end());
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_zero), unchecked.end());
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_untried), unchecked.end());

        EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
        EXPECT_NE(std::find(res->observed_stop_reasons.begin(),
                            res->observed_stop_reasons.end(),
                            StopReason::kTimeout),
                  res->observed_stop_reasons.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B: Cooperative root probes honor deadline stop_token, drain early, and settle cleanly as kTimeout (not kCancelled).
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 25U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(500));
            std::stop_callback cb(st, [&timer]() noexcept {
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            (void)q;
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};

        const auto t0 = std::chrono::steady_clock::now();
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_LT(elapsed_ms, 400);
        EXPECT_TRUE(res->gate_passed_candidates.empty());
        EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
        EXPECT_EQ(std::find(res->observed_stop_reasons.begin(),
                            res->observed_stop_reasons.end(),
                            StopReason::kCancelled),
                  res->observed_stop_reasons.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase C: Asymmetric arrival (strict arrives at 5 ms before 40 ms deadline, lenient arrives at 90 ms after deadline).
    // Pre-deadline strict attempt must move cand_da into unresolved_candidates when late lenient response is rejected.
    {
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 40U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            const int delay_ms = (fp->variant == ProbeVariant::kStrict) ? 5 : 90;
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(delay_ms));
            co_await timer.async_wait(boost::asio::use_awaitable);

            KataGoResult r;
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            MoveEvalInfo m1;
            m1.move = cand_da;
            m1.visits = 200U;
            m1.ownership_defender = UniformOwnership(+0.85F);
            r.move_infos.push_back(m1);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_TRUE(res->gate_passed_candidates.empty());
        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], cand_da);
        EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, BothProbeErrorOrdersPreserveRuleProofAndVisitedUnresolvedWithoutFalseTimeout) {
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][da][cb][ac][bc][cc])");
    const MoveOrPass proven_aa = SgfMove("aa");
    const MoveOrPass engine_db = SgfMove("db");
    const MoveOrPass untried_dd = SgfMove("dd");

    // Subcase A: Succeeding probe returns engine_db (100 visits) + proven_aa (1-ply kill),
    // while failing probe returns kRulesOverridden. Both error orders must produce identical settlement!
    for (const bool strict_fails : {true, false}) {
        SCOPED_TRACE(strict_fails ? "strict_fails_lenient_succeeds" : "lenient_fails_strict_succeeds");
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 5000U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            const bool this_probe_fails =
                strict_fails ? (fp->variant == ProbeVariant::kStrict)
                             : (fp->variant == ProbeVariant::kLenient);
            // Make the succeeding probe return at 5 ms and failing probe at 15 ms (so lenient finishes BEFORE strict fails!).
            boost::asio::steady_timer timer(
                io, std::chrono::milliseconds(this_probe_fails ? 15 : 5));
            co_await timer.async_wait(boost::asio::use_awaitable);

            if (this_probe_fails) {
                co_return tl::unexpected(EngineError{
                    .code = EngineErrorCode::kRulesOverridden,
                    .message = "rules overridden in probe",
                    .query_id = q.query_id,
                    .actual_rules = "tromp-taylor",
                });
            }

            KataGoResult r;
            r.root_visits = 300U;
            r.root_ownership_defender = UniformOwnership(-0.80F);

            MoveEvalInfo m_db;
            m_db.move = engine_db;
            m_db.visits = 100U;
            m_db.ownership_defender = UniformOwnership(-0.80F);
            r.move_infos.push_back(m_db);

            MoveEvalInfo m_aa;
            m_aa.move = proven_aa;
            m_aa.visits = 10U;
            r.move_infos.push_back(m_aa);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {untried_dd}; // aa and db only come from the surviving probe's move_infos!

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_TRUE(res->engine_path_aborted);
        EXPECT_TRUE(res->rules_overridden);
        EXPECT_EQ(res->stop_reason, StopReason::kEngineError);
        EXPECT_TRUE(res->gate_passed_candidates.empty());

        ASSERT_EQ(res->rule_proven_candidates.size(), 1U);
        EXPECT_EQ(res->rule_proven_candidates[0], proven_aa);
        const auto evals = tracker.evaluated_candidates();
        ASSERT_EQ(evals.size(), 1U);
        EXPECT_EQ(evals[0].move, proven_aa);
        EXPECT_EQ(evals[0].status, LifeStatus::kDead);
        EXPECT_EQ(evals[0].evidence_level, EvidenceLevel::kRuleProven);

        ASSERT_EQ(res->unresolved_candidates.size(), 1U);
        EXPECT_EQ(res->unresolved_candidates[0], engine_db);
        const auto unres = tracker.unresolved_candidates();
        ASSERT_EQ(unres.size(), 1U);
        EXPECT_EQ(unres[0].move, engine_db);
        EXPECT_EQ(unres[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(unres[0].evidence_level, EvidenceLevel::kUnresolved);

        const auto unchecked = tracker.unchecked_candidates();
        EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), untried_dd), unchecked.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B: One probe errors at 10 ms under 5000 ms timeout while sibling drains via internal stop_token
    // returning was_cancelled=true. Must NOT record kTimeout or kCancelled in observed_stop_reasons!
    for (const bool strict_errors : {true, false}) {
        SCOPED_TRACE(strict_errors ? "sibling_cancelled_strict_err" : "sibling_cancelled_lenient_err");
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 5000U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const FramedProbe* fp = FindProbeForQuery(*framed, q);
            const bool is_err_probe =
                strict_errors ? (fp->variant == ProbeVariant::kStrict)
                              : (fp->variant == ProbeVariant::kLenient);
            if (is_err_probe) {
                boost::asio::steady_timer timer(io, std::chrono::milliseconds(10));
                co_await timer.async_wait(boost::asio::use_awaitable);
                co_return tl::unexpected(EngineError{
                    .code = EngineErrorCode::kRulesOverridden,
                    .message = "rules overridden mid-flight",
                    .query_id = q.query_id,
                    .actual_rules = "tromp-taylor",
                });
            }

            boost::asio::steady_timer timer(io, std::chrono::milliseconds(1000));
            std::stop_callback cb(st, [&timer]() noexcept {
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {untried_dd};

        std::stop_source ss; // External stop_token is NOT stopped!
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_EQ(res->stop_reason, StopReason::kEngineError);
        EXPECT_NE(std::find(res->observed_stop_reasons.begin(),
                            res->observed_stop_reasons.end(),
                            StopReason::kEngineError),
                  res->observed_stop_reasons.end());
        EXPECT_EQ(std::find(res->observed_stop_reasons.begin(),
                            res->observed_stop_reasons.end(),
                            StopReason::kTimeout),
                  res->observed_stop_reasons.end());
        EXPECT_EQ(std::find(res->observed_stop_reasons.begin(),
                            res->observed_stop_reasons.end(),
                            StopReason::kCancelled),
                  res->observed_stop_reasons.end());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, CustomMonotonicClockDeadlineCancelsInFlightRootProbes) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass cand_da = SgfMove("da");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.target_coord = SgfCoord("ba");
    prob.budget.timeout_ms = 25U;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;
    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    boost::asio::io_context io;
    std::atomic<uint32_t> stop_signals_seen{0};
    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        std::stop_callback cb(st, [&stop_signals_seen]() noexcept {
            stop_signals_seen.fetch_add(1U, std::memory_order_relaxed);
        });
        boost::asio::steady_timer timer(io, std::chrono::milliseconds(80));
        co_await timer.async_wait(boost::asio::use_awaitable);
        if (st.stop_requested() && stop_signals_seen.load(std::memory_order_relaxed) == 0U) {
            stop_signals_seen.fetch_add(1U, std::memory_order_relaxed);
        }

        KataGoResult r;
        r.root_visits = 200U;
        r.root_ownership_defender = UniformOwnership(+0.85F);
        MoveEvalInfo m1;
        m1.move = cand_da;
        m1.visits = 200U;
        m1.ownership_defender = UniformOwnership(+0.85F);
        r.move_infos.push_back(m1);
        (void)q;
        co_return r;
    });

    const auto start_tp = std::chrono::steady_clock::now();
    ProbeOrchestrationOptions opts;
    opts.include_focus_candidates = false;
    opts.explicit_candidates = {cand_da};
    opts.elapsed_ms_clock = [start_tp]() -> uint32_t {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_tp).count();
        return static_cast<uint32_t>(std::max<int64_t>(0, ms));
    };

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier1ProbeOrchestration(
            prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    EXPECT_EQ(stop_signals_seen.load(), 2U);
    EXPECT_TRUE(res->gate_passed_candidates.empty());
    ASSERT_EQ(res->unresolved_candidates.size(), 1U);
    EXPECT_EQ(res->unresolved_candidates[0], cand_da);
    EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(ProbeGateTest, DeadlineAfterRefillConfirmedKoFlipStillRequiresEqualProbeAndMarksUnresolved) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass cand_da = SgfMove("da");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.budget.timeout_ms = 25U;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;
    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    boost::asio::io_context io;
    std::atomic<bool> strict_refill_returned{false};
    std::atomic<int> post_refill_clock_reads{0};

    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        const FramedProbe* fp = FindProbeForQuery(*framed, q);
        EXPECT_NE(fp, nullptr);
        KataGoResult r;
        if (q.moves.empty()) {
            if (fp->variant == ProbeVariant::kStrict) {
                r.root_visits = 200U;
                r.root_ownership_defender = UniformOwnership(+0.80F);
                MoveEvalInfo m1;
                m1.move = cand_da;
                m1.visits = 1U;
                m1.ownership_defender = UniformOwnership(+0.80F);
                r.move_infos.push_back(m1);
            } else if (fp->variant == ProbeVariant::kLenient) {
                r.root_visits = 200U;
                r.root_ownership_defender = UniformOwnership(+0.85F);
                MoveEvalInfo m1;
                m1.move = cand_da;
                m1.visits = 100U;
                m1.ownership_defender = UniformOwnership(+0.85F);
                r.move_infos.push_back(m1);
            } else {
                ADD_FAILURE() << "Unexpected kEqual query after deadline expiry: " << q.query_id;
            }
        } else {
            EXPECT_EQ(fp->variant, ProbeVariant::kStrict);
            r.root_visits = 800U;
            r.root_winrate_defender = 0.10;
            r.root_score_lead_defender = -9.0;
            r.root_ownership_defender = UniformOwnership(-0.85F);
            strict_refill_returned.store(true, std::memory_order_release);
        }
        co_return r;
    });

    ProbeOrchestrationOptions opts;
    opts.include_focus_candidates = false;
    opts.explicit_candidates = {cand_da};
    opts.solver_config.default_max_visits = 800U;
    opts.elapsed_ms_clock = [&]() -> uint32_t {
        if (!strict_refill_returned.load(std::memory_order_acquire)) {
            return 5U;
        }
        // First read after strict_refill_returned is q_end (timely: 20 < 25);
        // the next read when checking whether kEqual can be dispatched hits timeout (25 >= 25).
        const int call_idx = post_refill_clock_reads.fetch_add(1, std::memory_order_acq_rel);
        return (call_idx == 0) ? 20U : 25U;
    };

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier1ProbeOrchestration(
            prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    EXPECT_FALSE(res->equal_root_probe_dispatched);
    EXPECT_TRUE(tracker.ko_flip_observed());
    EXPECT_TRUE(res->gate_passed_candidates.empty());
    ASSERT_EQ(res->unresolved_candidates.size(), 1U);
    EXPECT_EQ(res->unresolved_candidates[0], cand_da);
    const auto unres = tracker.unresolved_candidates();
    ASSERT_EQ(unres.size(), 1U);
    EXPECT_EQ(unres[0].move, cand_da);
    EXPECT_EQ(res->stop_reason, StopReason::kTimeout);

    bool found_bundle = false;
    for (const CandidateProbeBundle& b : res->candidates) {
        if (b.move == cand_da) {
            found_bundle = true;
            EXPECT_TRUE(b.ko_flip_observed);
            EXPECT_TRUE(b.needs_equal_probe);
            EXPECT_FALSE(b.equal_evidence.has_value());
        }
    }
    EXPECT_TRUE(found_bundle);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(ProbeGateTest, CancelledFinalPacketWithPositiveVisitsMarksUnresolvedWhileEmptyPacketStaysUnchecked) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass cand_da = SgfMove("da");
    const MoveOrPass cand_zero = SgfMove("db");
    const MoveOrPass cand_untried = SgfMove("dd");

    for (const bool empty_final_packet : {false, true}) {
        SCOPED_TRACE(empty_final_packet ? "cancelled_no_results_true" : "cancelled_no_results_false_with_visits");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 25U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        std::atomic<uint32_t> stop_signals_seen{0};
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(500));
            std::stop_callback cb(st, [&timer, &stop_signals_seen]() noexcept {
                stop_signals_seen.fetch_add(1U, std::memory_order_relaxed);
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));

            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            r.no_results = empty_final_packet;
            if (!empty_final_packet) {
                r.root_visits = 200U;
                r.root_ownership_defender = UniformOwnership(+0.85F);

                MoveEvalInfo m_da;
                m_da.move = cand_da;
                m_da.visits = 200U;
                m_da.ownership_defender = UniformOwnership(+0.85F);
                r.move_infos.push_back(m_da);

                MoveEvalInfo m_zero;
                m_zero.move = cand_zero;
                m_zero.visits = 0U;
                m_zero.ownership_defender = UniformOwnership(+0.85F);
                r.move_infos.push_back(m_zero);
            }
            (void)q;
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da, cand_zero, cand_untried};

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier1ProbeOrchestration(
                prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_EQ(stop_signals_seen.load(), 2U);
        EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
        EXPECT_TRUE(res->gate_passed_candidates.empty());

        const auto unres = tracker.unresolved_candidates();
        const auto unchecked = tracker.unchecked_candidates();
        if (!empty_final_packet) {
            ASSERT_EQ(res->unresolved_candidates.size(), 1U);
            EXPECT_EQ(res->unresolved_candidates[0], cand_da);
            ASSERT_EQ(unres.size(), 1U);
            EXPECT_EQ(unres[0].move, cand_da);
            EXPECT_EQ(unres[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(unres[0].evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_EQ(std::find(unchecked.begin(), unchecked.end(), cand_da), unchecked.end());
            EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_zero), unchecked.end());
            EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_untried), unchecked.end());
        } else {
            EXPECT_TRUE(res->unresolved_candidates.empty());
            EXPECT_TRUE(unres.empty());
            EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_da), unchecked.end());
            EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_zero), unchecked.end());
            EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), cand_untried), unchecked.end());
        }
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, T81RefillEngineErrorsEqualRefillAndDisabledProbeCoverage) {
    auto make_problem = []() {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.target_coord = SgfCoord("ba");
        p.initial_board = BoardFromSgfSetup("(;GM[1]FF[4]SZ[19]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])");
        p.budget.total_query_budget = 12U;
        p.budget.max_focus_queries = 6U;
        p.budget.max_tier2_queries = 2U;
        p.budget.max_fallback_queries = 2U;
        p.budget.min_candidate_visits = 64U;
        p.budget.timeout_ms = 5000U;
        return p;
    };

    const MoveOrPass cand_da = SgfMove("da");

    // 1. Refill EngineError (kRulesOverridden and kProcessCrashed) aborts cleanly and stays unresolved.
    for (const EngineErrorCode err_code : {EngineErrorCode::kRulesOverridden, EngineErrorCode::kProcessCrashed}) {
        TsumegoProblem prob = make_problem();
        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, FramingConfig{});
        ASSERT_TRUE(framed.has_value());
        auto tracker = *QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker.enumerate_root_candidates(
            ctx->history.history, framed->roi.roi_mask, ExtractArtificialProbeMoves(*framed)).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            if (!q.moves.empty()) {
                co_return tl::unexpected(EngineError{
                    .code = err_code,
                    .message = "refill failure",
                    .query_id = q.query_id,
                    .actual_rules = (err_code == EngineErrorCode::kRulesOverridden)
                                        ? std::optional<std::string>("japanese")
                                        : std::nullopt,
                });
            }
            KataGoResult r;
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(0.85f);
            MoveEvalInfo mi;
            mi.move = cand_da;
            mi.visits = 10U; // below min_candidate_visits=64 -> triggers single-step refill
            mi.ownership_defender = UniformOwnership(0.85f);
            mi.pv = {cand_da};
            r.move_infos.push_back(mi);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        std::stop_source ss;
        const auto res = RunCoro(
            io, RunTier1ProbeOrchestration(prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        EXPECT_TRUE(res->engine_path_aborted);
        EXPECT_EQ(res->rules_overridden, err_code == EngineErrorCode::kRulesOverridden);
        EXPECT_EQ(res->stop_reason, StopReason::kEngineError);
        EXPECT_TRUE(res->gate_passed_candidates.empty());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // 2. Equal single-step refill: sufficient pass AND low-visit/zero-budget fail.
    for (const bool sufficient_equal : {true, false}) {
        TsumegoProblem prob = make_problem();
        if (!sufficient_equal) {
            prob.budget.max_focus_queries = 0U; // blocks equal refill
        }
        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, FramingConfig{});
        ASSERT_TRUE(framed.has_value());
        auto tracker = *QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker.enumerate_root_candidates(
            ctx->history.history, framed->roi.roi_mask, ExtractArtificialProbeMoves(*framed)).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const bool is_strict = q.query_id.find("_strict_") != std::string::npos;
            const bool is_lenient = q.query_id.find("_lenient_") != std::string::npos;
            const float own_val = is_strict ? -0.90f : (is_lenient ? 0.90f : 0.15f);
            KataGoResult r;
            r.root_visits = q.moves.empty() ? 200U : (sufficient_equal ? 120U : 16U);
            r.root_ownership_defender = UniformOwnership(own_val);
            if (q.moves.empty()) {
                MoveEvalInfo mi;
                mi.move = cand_da;
                mi.visits = (is_strict || is_lenient) ? 100U : 16U; // equal root low -> needs refill
                mi.ownership_defender = UniformOwnership(own_val);
                mi.pv = {cand_da};
                r.move_infos.push_back(mi);
            }
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {cand_da};
        std::stop_source ss;
        const auto res = RunCoro(
            io, RunTier1ProbeOrchestration(prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        ASSERT_EQ(res->candidates.size(), 1U);
        EXPECT_TRUE(res->candidates[0].ko_flip_observed);
        if (sufficient_equal) {
            ASSERT_TRUE(res->candidates[0].equal_evidence.has_value());
            EXPECT_GE(res->candidates[0].equal_evidence->visits, 64U);
        } else {
            EXPECT_EQ(res->gate_passed_candidates.size(), 0U);
        }
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // 3. Komi-clamped disabled probe skips wasted refill while still allowing kRuleProven.
    {
        TsumegoProblem prob = make_problem();
        // 1-ply kill position so cand is rule-proven
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.target_coord = SgfCoord("ba");
        prob.initial_board = BoardFromSgfSetup(
            "(;GM[1]FF[4]SZ[19]AB[ba]AW[ca][bb][da][cb][ac][bc][cc])");
        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        auto framed = FrameTsumegoProblem(prob, *ctx, FramingConfig{});
        ASSERT_TRUE(framed.has_value());
        // Disable strict probe qualitative flag (simulate komi clamp).
        for (FramedProbe& fp : framed->probes) {
            if (fp.variant == ProbeVariant::kStrict) {
                fp.komi.probe_qualitative_enabled = false;
            }
        }
        auto tracker = *QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker.enumerate_root_candidates(
            ctx->history.history, framed->roi.roi_mask, ExtractArtificialProbeMoves(*framed)).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        boost::asio::io_context io;
        uint32_t refill_queries = 0;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            if (!q.moves.empty()) {
                ++refill_queries;
            }
            KataGoResult r;
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(-0.90f);
            MoveEvalInfo mi;
            mi.move = SgfMove("aa");
            mi.visits = 5U;
            mi.ownership_defender = UniformOwnership(-0.90f);
            mi.pv = {mi.move};
            r.move_infos.push_back(mi);
            co_return r;
        });

        ProbeOrchestrationOptions opts;
        opts.include_focus_candidates = false;
        opts.explicit_candidates = {SgfMove("aa")};
        std::stop_source ss;
        const auto res = RunCoro(
            io, RunTier1ProbeOrchestration(prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(refill_queries, 0U);
        ASSERT_EQ(res->candidates.size(), 1U);
        ASSERT_TRUE(res->candidates[0].rule_proof.has_value());
        EXPECT_TRUE(res->candidates[0].rule_proof->proven);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(ProbeGateTest, T81R2SingleStepRefillPreservesArtificialTopReplyOverRootPv) {
    TsumegoProblem prob;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.initial_board = BoardFromSgfSetup("(;GM[1]FF[4]SZ[19]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])");
    prob.budget.total_query_budget = 12U;
    prob.budget.max_focus_queries = 4U;
    prob.budget.max_tier2_queries = 2U;
    prob.budget.max_fallback_queries = 2U;
    prob.budget.min_candidate_visits = 64U;
    prob.budget.timeout_ms = 5000U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, FramingConfig{});
    ASSERT_TRUE(framed.has_value());
    const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
    ASSERT_FALSE(art_mask.empty());
    const MoveOrPass art_mv{FirstPointIndex(art_mask)};
    const MoveOrPass cand_da = SgfMove("da");

    auto tracker = *QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker.enumerate_root_candidates(
        ctx->history.history, framed->roi.roi_mask, art_mask).has_value());
    ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

    boost::asio::io_context io;
    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        KataGoResult r;
        if (q.moves.empty()) {
            // Root probe: low visits (10 < 64) with clean PV={cand_da}.
            r.root_visits = 200U;
            r.root_ownership_defender = UniformOwnership(0.85f);
            MoveEvalInfo mi;
            mi.move = cand_da;
            mi.visits = 10U;
            mi.ownership_defender = UniformOwnership(0.85f);
            mi.pv = {cand_da};
            r.move_infos.push_back(mi);
        } else {
            // Single-step refill: sufficient visits (100 >= 64) whose top reply is an artificial point!
            r.root_visits = 100U;
            r.root_ownership_defender = UniformOwnership(0.85f);
            MoveEvalInfo art_reply;
            art_reply.move = art_mv;
            art_reply.visits = 80U;
            art_reply.pv = {art_mv};
            art_reply.ownership_defender = UniformOwnership(0.85f);
            r.move_infos.push_back(art_reply);
        }
        co_return r;
    });

    ProbeOrchestrationOptions opts;
    opts.include_focus_candidates = false;
    opts.explicit_candidates = {cand_da};
    std::stop_source ss;
    const auto res = RunCoro(
        io, RunTier1ProbeOrchestration(prob, *ctx, *framed, tracker, client, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value());
    ASSERT_EQ(res->candidates.size(), 1U);
    ASSERT_TRUE(res->candidates[0].strict_evidence.has_value());
    ASSERT_TRUE(res->candidates[0].lenient_evidence.has_value());
    // Refill MUST overwrite stale clean root PV {da} with {da, art_mv}!
    EXPECT_EQ(res->candidates[0].strict_evidence->pv.size(), 2U);
    EXPECT_EQ(res->candidates[0].strict_evidence->pv[0], cand_da);
    EXPECT_EQ(res->candidates[0].strict_evidence->pv[1], art_mv);
    EXPECT_EQ(res->candidates[0].lenient_evidence->pv.size(), 2U);
    EXPECT_EQ(res->candidates[0].lenient_evidence->pv[1], art_mv);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

} // namespace
