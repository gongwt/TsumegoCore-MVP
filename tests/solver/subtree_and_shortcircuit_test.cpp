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
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_future.hpp>
#include <gtest/gtest.h>

#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
#include "solver/probe_orchestrator.hpp"
#include "solver/status_classifier.hpp"
#include "solver/subtree_verifier.hpp"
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

std::vector<MoveOrPass> BranchMovesRelativeToRoot(
    const TsumegoProblem& problem,
    const KataGoQuery& q) {
    const std::size_t offset =
        (problem.history_origin == HistoryOrigin::kGameHistory) ? problem.pre_moves.size() : 0U;
    std::vector<MoveOrPass> branch;
    for (std::size_t i = offset; i < q.moves.size(); ++i) {
        branch.push_back(q.moves[i].move);
    }
    return branch;
}

TEST(SubtreeAndShortcircuitTest, DepthFourTruncationUnresolvedVsDepthSixRefutationFound) {
    // Enclosed 4x4 interior with 4-liberty target (no 1/2-lib tactical captures; 8 empty interior pts > 6).
    const BoardState sealed_corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb]"
        "AW[da][db][dc][dd][cd][bd][ad])");

    const MoveOrPass root_da = SgfMove("ea");
    const std::array<MoveOrPass, 6> line_moves = {
        SgfMove("ec"), // ply 1 (W)
        SgfMove("ed"), // ply 2 (B)
        SgfMove("eb"), // ply 3 (W)
        SgfMove("ce"), // ply 4 (B)
        SgfMove("be"), // ply 5 (W)
        SgfMove("ae"), // ply 6 (B) -> refuted leaf kDead!
    };

    for (const uint32_t max_plies : {2U, 4U, 6U}) {
        SCOPED_TRACE(max_plies);
        TsumegoProblem prob;
        prob.initial_board = sealed_corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("bb");
        prob.budget.tier2_max_plies = max_plies;
        prob.budget.max_tier2_queries = 64U;
        prob.budget.total_query_budget = 64U;
        prob.budget.min_candidate_visits = 30U;

        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            bool on_refute_line = !branch.empty() && branch[0] == root_da && branch.size() <= 7U;
            if (on_refute_line) {
                for (std::size_t i = 1; i < branch.size(); ++i) {
                    if (branch[i] != line_moves[i - 1U]) {
                        on_refute_line = false;
                        break;
                    }
                }
            }
            const std::size_t reached = branch.empty() ? 0U : (branch.size() - 1U);

            KataGoResult r;
            if (max_plies == 2U) {
                r.no_results = true;
                co_return r;
            }
            r.root_visits = 800U;
            if (!on_refute_line) {
                // Minimax-neutral tactical detours:
                // - Even branch.size() (White/AND off-line move): weak attack -> defender alive (+0.85F).
                // - Odd branch.size() (Black/OR off-line move): weak defense -> defender dead (-0.85F).
                const float detour_val = ((branch.size() % 2U) == 0U) ? +0.85F : -0.85F;
                r.root_ownership_defender = UniformOwnership(detour_val);
            } else if (reached < 6U) {
                // Along the refutation line prior to ply 6, appears alive (+0.80) with next PV continuation.
                r.root_ownership_defender = UniformOwnership(+0.80F);
                MoveEvalInfo rep;
                rep.move = line_moves[reached];
                rep.visits = 400U;
                rep.ownership_defender = UniformOwnership(-0.75F);
                rep.pv = {rep.move};
                r.move_infos.push_back(std::move(rep));
            } else {
                // At ply 6 along the refutation line, settled leaf: defender target dead (-0.85).
                r.root_ownership_defender = UniformOwnership(-0.85F);
            }
            co_return r;
        });

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;

        Tier2VerificationOptions opts;
        opts.solver_config = framing_cfg;
        opts.max_replies_per_ply = 8U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        ASSERT_EQ(res->candidates.size(), 1U);
        ASSERT_EQ(res->tier2_branches.size(), 1U);

        if (max_plies == 2U) {
            EXPECT_FALSE(res->candidates[0].settled);
            EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kInsufficientEvidence);
            EXPECT_EQ(res->tier2_branches[0].branch_stop_reason, Tier2BranchStopReason::kInsufficientEvidence);
        } else if (max_plies == 4U) {
            EXPECT_FALSE(res->candidates[0].settled);
            EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kDepthLimit);
            EXPECT_EQ(res->candidates[0].max_reached_plies, 4U);
            EXPECT_EQ(res->tier2_branches[0].branch_stop_reason, Tier2BranchStopReason::kDepthLimit);
            EXPECT_EQ(res->tier2_branches[0].reached_plies, 4U);
            ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
            EXPECT_EQ(tracker.unresolved_candidates()[0].move, root_da);
            EXPECT_TRUE(tracker.evaluated_candidates().empty());
        } else {
            EXPECT_TRUE(res->candidates[0].settled);
            EXPECT_TRUE(res->candidates[0].refuted);
            EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
            EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
            EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kRefuted);
            EXPECT_EQ(res->candidates[0].max_reached_plies, 6U);
            EXPECT_EQ(res->tier2_branches[0].branch_stop_reason, Tier2BranchStopReason::kRefuted);
            EXPECT_EQ(res->tier2_branches[0].reached_plies, 6U);
            ASSERT_EQ(tracker.evaluated_candidates().size(), 1U);
            EXPECT_EQ(tracker.evaluated_candidates()[0].move, root_da);
            EXPECT_EQ(tracker.evaluated_candidates()[0].status, LifeStatus::kDead);
            EXPECT_EQ(tracker.evaluated_candidates()[0].evidence_level, EvidenceLevel::kEngineEstimated);
            EXPECT_FALSE(res->status_goal_achieved);
            EXPECT_FALSE(res->short_circuit_triggered);
        }
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, OrNodeLosingMoveFirstNeverCancelsWinningSibling) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][cb][ac][bc][cc][ab])");
    const MoveOrPass cand_lose = SgfMove("da");
    const MoveOrPass cand_win = SgfMove("db");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.optimize_sente_and_score = false;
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
    std::atomic<uint32_t> win_stop_signals{0};

    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
        const bool is_lose = !branch.empty() && branch[0] == cand_lose;

        if (is_lose) {
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(5));
            co_await timer.async_wait(boost::asio::use_awaitable);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.90F);
            co_return r;
        }

        std::stop_callback cb(st, [&win_stop_signals]() noexcept {
            win_stop_signals.fetch_add(1U, std::memory_order_relaxed);
        });
        boost::asio::steady_timer timer(io, std::chrono::milliseconds(40));
        co_await timer.async_wait(boost::asio::use_awaitable);
        KataGoResult r;
        r.root_visits = 800U;
        r.root_ownership_defender = UniformOwnership(-0.90F);
        co_return r;
    });

    std::vector<Tier2CandidateInput> inputs = {
        Tier2CandidateInput{.root_candidate = cand_lose, .needs_verification = true},
        Tier2CandidateInput{.root_candidate = cand_win, .needs_verification = true},
    };
    Tier2VerificationOptions opts;
    opts.max_concurrent_or_candidates = 2U;

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob, *ctx, *framed, tracker, client, inputs, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    EXPECT_EQ(win_stop_signals.load(), 0U);
    EXPECT_FALSE(res->short_circuit_triggered);
    EXPECT_FALSE(res->status_goal_achieved);
    EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);
    ASSERT_EQ(res->candidates.size(), 2U);
    EXPECT_TRUE(res->candidates[0].settled);
    EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnconditionalAlive);
    EXPECT_TRUE(res->candidates[1].settled);
    EXPECT_EQ(res->candidates[1].status, LifeStatus::kDead);
    EXPECT_EQ(res->candidates[1].evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(SubtreeAndShortcircuitTest, EngineEstimatedWinNeverTriggersShortCircuitAndUniqueFormulaEnforced) {
    // Validate unique short-circuit formula directly first.
    {
        TsumegoProblem p;
        p.polarity = ProblemPolarity::kKill;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = 0U; // Invalid mask must never trigger goal/short-circuit!
        MoveEvalSummary proven_dead;
        proven_dead.move = SgfMove("aa");
        proven_dead.status = LifeStatus::kDead;
        proven_dead.evidence_level = EvidenceLevel::kRuleProven;
        const auto invalid_sc = EvaluateRootShortCircuit(p, ProblemPolarity::kKill, std::span{&proven_dead, 1U}, false);
        EXPECT_FALSE(invalid_sc.status_goal_achieved);
        EXPECT_FALSE(invalid_sc.can_short_circuit);

        p.acceptable_statuses = ToStatusBit(LifeStatus::kDead);
        MoveEvalSummary est_dead = proven_dead;
        est_dead.evidence_level = EvidenceLevel::kEngineEstimated;
        p.optimize_sente_and_score = false;
        const auto est_sc = EvaluateRootShortCircuit(p, ProblemPolarity::kKill, std::span{&est_dead, 1U}, false);
        EXPECT_FALSE(est_sc.status_goal_achieved);
        EXPECT_FALSE(est_sc.can_short_circuit);
        EXPECT_FALSE(est_sc.goal_proving_move.has_value());
    }

    // 1-liberty kill board: `aa` is root kRuleProven(kDead), `db` is slow ROI-eligible sibling.
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][da][cb][ac][bc][cc])");
    const MoveOrPass proven_aa = SgfMove("aa");
    const MoveOrPass slow_db = SgfMove("db");

    struct CaseSpec {
        const char* name;
        bool check_root_proof;
        bool optimize_sente_and_score;
        bool tiebreak_completed;
        bool expect_goal_achieved;
        bool expect_short_circuit;
        bool expect_sibling_cancelled;
    };
    const std::array<CaseSpec, 4> cases = {{
        {"engine_estimated_win_no_shortcircuit", false, false, false, false, false, false},
        {"rule_proven_waiting_for_tiebreak", true, true, false, true, false, false},
        {"rule_proven_optimize_off_shortcircuits", true, false, false, true, true, true},
        {"rule_proven_tiebreak_done_shortcircuits", true, true, true, true, true, true},
    }};

    for (const CaseSpec& cs : cases) {
        SCOPED_TRACE(cs.name);
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.optimize_sente_and_score = cs.optimize_sente_and_score;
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
        std::atomic<uint32_t> sibling_stop_signals{0};

        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            if (!branch.empty() && branch[0] == proven_aa) {
                // Only reached in Subcase A where root rule proof is disabled -> returns kEngineEstimated win!
                boost::asio::steady_timer timer(io, std::chrono::milliseconds(5));
                co_await timer.async_wait(boost::asio::use_awaitable);
                KataGoResult r;
                r.root_visits = 800U;
                r.root_ownership_defender = UniformOwnership(-0.90F);
                co_return r;
            }

            boost::asio::steady_timer timer(io, std::chrono::milliseconds(80));
            std::stop_callback cb(st, [&timer, &sibling_stop_signals]() noexcept {
                sibling_stop_signals.fetch_add(1U, std::memory_order_relaxed);
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));

            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            if (!r.was_cancelled) {
                r.root_visits = 800U;
                r.root_ownership_defender = UniformOwnership(+0.85F);
            }
            co_return r;
        });

        // Put slow_db BEFORE proven_aa so slow_db suspends in flight before proven_aa fires short-circuit!
        std::vector<Tier2CandidateInput> inputs = {
            Tier2CandidateInput{.root_candidate = slow_db, .needs_verification = true},
            Tier2CandidateInput{.root_candidate = proven_aa, .needs_verification = true},
        };
        Tier2VerificationOptions opts;
        opts.check_root_unframed_rule_proof = cs.check_root_proof;
        opts.tiebreak_optimization_completed = cs.tiebreak_completed;
        opts.max_concurrent_or_candidates = 2U;

        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, inputs, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        EXPECT_EQ(res->status_goal_achieved, cs.expect_goal_achieved);
        EXPECT_EQ(res->short_circuit_triggered, cs.expect_short_circuit);
        if (cs.expect_goal_achieved) {
            EXPECT_EQ(res->goal_proving_move, proven_aa);
        } else {
            EXPECT_FALSE(res->goal_proving_move.has_value());
        }

        if (cs.expect_sibling_cancelled) {
            EXPECT_GE(sibling_stop_signals.load(), 1U);
            EXPECT_EQ(res->stop_reason, StopReason::kRuleTerminated);
            EXPECT_TRUE(res->candidates[0].cancelled_by_short_circuit);
            EXPECT_EQ(std::find(res->observed_stop_reasons.begin(),
                                res->observed_stop_reasons.end(),
                                StopReason::kCancelled),
                      res->observed_stop_reasons.end());
            EXPECT_EQ(std::find(res->observed_stop_reasons.begin(),
                                res->observed_stop_reasons.end(),
                                StopReason::kTimeout),
                      res->observed_stop_reasons.end());
        } else {
            EXPECT_EQ(sibling_stop_signals.load(), 0U);
            EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);
            EXPECT_FALSE(res->candidates[0].cancelled_by_short_circuit);
            EXPECT_TRUE(res->candidates[0].settled);
            EXPECT_TRUE(res->candidates[1].settled);
        }
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, DeepRuleWitnessCappedAtEngineEstimatedAndNeverTriggersRootShortCircuit) {
    // Target Black `ba` has 1 liberty `aa`, White to play (`ab` is occupied so Black cannot self-extend at `aa`):
    // Root `da` is NOT 1-ply proven; after White `da` -> Black `db` -> White `aa`,
    // EvaluateOriginalBoardProof at ply 2 detects capture (kDead).
    // Root candidate `da` MUST stay EvidenceLevel::kEngineEstimated and NEVER short-circuit sibling `dc`!
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][cb][ac][bc][cc][ab])");
    const MoveOrPass root_da = SgfMove("da");
    const MoveOrPass opp_db = SgfMove("db");
    const MoveOrPass deep_kill_aa = SgfMove("aa");
    const MoveOrPass slow_dc = SgfMove("dc");

    TsumegoProblem prob;
    prob.initial_board = kill_board;
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.optimize_sente_and_score = false;
    prob.target_coord = SgfCoord("ba");
    prob.budget.tier2_max_plies = 4U;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    // Ensure root_da is NOT 1-ply kRuleProven at root!
    const auto ply0_check = EvaluateCandidateMoveProof(ctx->survival_tracker, root_da);
    ASSERT_TRUE(ply0_check.has_value());
    ASSERT_FALSE(ply0_check->proven);

    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;
    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    boost::asio::io_context io;
    std::atomic<uint32_t> sibling_stop_signals{0};

    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
        if (!branch.empty() && branch[0] == slow_dc) {
            std::stop_callback cb(st, [&sibling_stop_signals]() noexcept {
                sibling_stop_signals.fetch_add(1U, std::memory_order_relaxed);
            });
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(50));
            co_await timer.async_wait(boost::asio::use_awaitable);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            co_return r;
        }

        KataGoResult r;
        r.root_visits = 800U;
        r.root_ownership_defender = UniformOwnership(-0.85F);
        if (branch.size() == 1U) {
            // ply 0 (root_da) -> Black opp reply db
            MoveEvalInfo rep;
            rep.move = opp_db;
            rep.visits = 300U;
            rep.pv = {opp_db};
            r.move_infos.push_back(rep);
        } else if (branch.size() == 2U) {
            // ply 1 (root_da -> db) -> White kills at aa (ply 2 triggers EvaluateOriginalBoardProof!)
            MoveEvalInfo rep;
            rep.move = deep_kill_aa;
            rep.visits = 300U;
            rep.pv = {deep_kill_aa};
            r.move_infos.push_back(rep);
        }
        co_return r;
    });

    std::vector<Tier2CandidateInput> inputs = {
        Tier2CandidateInput{.root_candidate = slow_dc, .needs_verification = true},
        Tier2CandidateInput{.root_candidate = root_da, .needs_verification = true},
    };
    Tier2VerificationOptions opts;
    opts.max_concurrent_or_candidates = 2U;
    opts.max_replies_per_ply = 1U;

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob, *ctx, *framed, tracker, client, inputs, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    EXPECT_EQ(sibling_stop_signals.load(), 0U);
    EXPECT_FALSE(res->status_goal_achieved);
    EXPECT_FALSE(res->goal_proving_move.has_value());
    EXPECT_FALSE(res->short_circuit_triggered);
    EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);

    ASSERT_EQ(res->candidates.size(), 2U);
    EXPECT_TRUE(res->candidates[1].settled);
    EXPECT_TRUE(res->candidates[1].deep_rule_witness_seen);
    EXPECT_EQ(res->candidates[1].status, LifeStatus::kDead);
    // Critical contract: deep rule witness NEVER promotes root candidate above kEngineEstimated!
    EXPECT_EQ(res->candidates[1].evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_EQ(res->candidates[1].max_reached_plies, 2U);

    for (const auto& ev : tracker.evaluated_candidates()) {
        EXPECT_NE(ev.evidence_level, EvidenceLevel::kRuleProven);
    }
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(SubtreeAndShortcircuitTest, AndNodeRuleRefutationCancelsOnlyCurrentBranchNotSiblingOrBranches) {
    // 1-liberty Black `da` (`ca` captures `da`). Black (kLive) tries `A = bc` (leaving `da` in atari ->
    // White `ca` immediately rule-refutes in AND node!) concurrently with sibling OR candidate `B = ca`
    // (connects `da+ca+ba` with 3 liberties in an 8-point empty interior, so no tactical moves exist).
    const BoardState live_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[da][ba]"
        "AW[db][ea][eb][ec][ed][dd][cd][bd][ad])");
    const MoveOrPass cand_A = SgfMove("bc");
    const MoveOrPass cand_B = SgfMove("ca");
    const MoveOrPass reply_slow_r2 = MoveOrPass::pass();
    const MoveOrPass reply_rule_refute_r1 = SgfMove("ca");

    TsumegoProblem prob;
    prob.initial_board = live_board;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("da");
    prob.budget.tier2_max_plies = 4U;
    prob.budget.min_candidate_visits = 30U;

    SolverConfig framing_cfg;
    framing_cfg.ko_swing_alpha = 1.0;
    framing_cfg.closed_roi_margin = 3U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    FramingConfig fcfg = MakeFramingConfig(framing_cfg);
    fcfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;
    auto tracker_res = QueryBudgetTracker::create(prob.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    boost::asio::io_context io;
    std::atomic<uint32_t> cand_A_sibling_reply_stops{0};
    std::atomic<uint32_t> cand_B_or_sibling_stops{0};

    MockKataGoClient client([&](const KataGoQuery& q, std::stop_token st)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
        if (branch.size() == 1U && branch[0] == cand_A) {
            // ply 0 of cand_A: list r2 (da) first with higher visits so r2 enters async_analyze in-flight,
            // and r1 (aa) second so r1 hits rule-proven refutation while r2 is in flight!
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.80F);

            MoveEvalInfo m_r2;
            m_r2.move = reply_slow_r2;
            m_r2.visits = 400U;
            m_r2.pv = {reply_slow_r2};
            r.move_infos.push_back(m_r2);

            MoveEvalInfo m_r1;
            m_r1.move = reply_rule_refute_r1;
            m_r1.visits = 300U;
            r.move_infos.push_back(m_r1);
            co_return r;
        }
        if (branch.size() == 2U && branch[0] == cand_A && branch[1] == reply_slow_r2) {
            // Sibling reply r2 inside cand_A's AND node MUST be cancelled when r1 proves refutation!
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(100));
            std::stop_callback cb(st, [&timer, &cand_A_sibling_reply_stops]() noexcept {
                cand_A_sibling_reply_stops.fetch_add(1U, std::memory_order_relaxed);
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            if (!r.was_cancelled) {
                r.root_visits = 800U;
                r.root_ownership_defender = UniformOwnership(+0.80F);
            }
            co_return r;
        }
        if (!branch.empty() && branch[0] == cand_B) {
            // Sibling OR candidate B MUST NOT be affected by cand_A's AND-node cancellation!
            std::stop_callback cb(st, [&cand_B_or_sibling_stops]() noexcept {
                cand_B_or_sibling_stops.fetch_add(1U, std::memory_order_relaxed);
            });
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(60));
            co_await timer.async_wait(boost::asio::use_awaitable);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            co_return r;
        }

        ADD_FAILURE() << "Unexpected query branch size=" << branch.size();
        co_return KataGoResult{};
    });

    std::vector<Tier2CandidateInput> inputs = {
        Tier2CandidateInput{.root_candidate = cand_A, .needs_verification = true},
        Tier2CandidateInput{.root_candidate = cand_B, .needs_verification = true},
    };
    Tier2VerificationOptions opts;
    opts.solver_config = framing_cfg;
    opts.max_concurrent_or_candidates = 2U;
    opts.max_concurrent_and_replies = 2U;
    opts.max_replies_per_ply = 2U;

    std::stop_source ss;
    const auto res = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob, *ctx, *framed, tracker, client, inputs, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;

    EXPECT_GE(cand_A_sibling_reply_stops.load(), 1U);
    EXPECT_EQ(cand_B_or_sibling_stops.load(), 0U);
    EXPECT_EQ(res->stop_reason, StopReason::kSearchConverged);

    ASSERT_EQ(res->candidates.size(), 2U);
    EXPECT_TRUE(res->candidates[0].settled);
    EXPECT_TRUE(res->candidates[0].refuted);
    EXPECT_TRUE(res->candidates[0].deep_rule_witness_seen);
    EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
    EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kRefuted);

    EXPECT_TRUE(res->candidates[1].settled);
    EXPECT_EQ(res->candidates[1].status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(res->candidates[1].evidence_level, EvidenceLevel::kEngineEstimated);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(SubtreeAndShortcircuitTest, ZobristTranspositionTableKeysPreventCrossSideProbeHistoryDepthMisreuse) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");

    TsumegoProblem prob_b;
    prob_b.initial_board = corner;
    prob_b.to_play = Color::kBlack;
    prob_b.polarity = ProblemPolarity::kLive;
    prob_b.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob_b.target_coord = SgfCoord("ba");
    const auto ctx_b = AnalyzeProblemF1(prob_b);
    ASSERT_TRUE(ctx_b.has_value());
    const auto framed_b = FrameTsumegoProblem(prob_b, *ctx_b, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed_b.has_value());

    TsumegoProblem prob_w = prob_b;
    prob_w.to_play = Color::kWhite;
    prob_w.polarity = ProblemPolarity::kKill;
    const auto ctx_w = AnalyzeProblemF1(prob_w);
    ASSERT_TRUE(ctx_w.has_value());

    // 1. Same stone layout, different side to play => same BoardState::position_hash, different TT key!
    EXPECT_EQ(ctx_b->survival_tracker.board().position_hash,
              ctx_w->survival_tracker.board().position_hash);
    SolverConfig cfg;
    const Tier2TTKey key_b = ComputeTier2TTKey(
        prob_b, ctx_b->survival_tracker, *framed_b, ProbeVariant::kStrict, 1U, 800U, 30U, cfg);
    const Tier2TTKey key_w = ComputeTier2TTKey(
        prob_b, ctx_w->survival_tracker, *framed_b, ProbeVariant::kStrict, 1U, 800U, 30U, cfg);
    EXPECT_NE(key_b.tt_hash, key_w.tt_hash);
    EXPECT_FALSE(key_b == key_w);

    // Same-polarity single-pass transition ALSO preserves stone layout hash while flipping TT hash & history!
    SurvivalTracker st_pass = ctx_b->survival_tracker;
    ASSERT_TRUE(st_pass.play(MoveOrPass::pass()).has_value());
    EXPECT_EQ(ctx_b->survival_tracker.board().position_hash, st_pass.board().position_hash);
    EXPECT_NE(ctx_b->survival_tracker.history().tt_hash(), st_pass.history().tt_hash());

    // 2. Different ProbeVariant / framing_generation / SurvivalSemantics / komi => distinct keys.
    const Tier2TTKey key_lenient = ComputeTier2TTKey(
        prob_b, ctx_b->survival_tracker, *framed_b, ProbeVariant::kLenient, 1U, 800U, 30U, cfg);
    EXPECT_FALSE(key_b == key_lenient);
    EXPECT_NE(key_b.tt_hash, key_lenient.tt_hash);

    const Tier2TTKey key_gen2 = ComputeTier2TTKey(
        prob_b, ctx_b->survival_tracker, *framed_b, ProbeVariant::kStrict, 2U, 800U, 30U, cfg);
    EXPECT_FALSE(key_b == key_gen2);

    // 3. Different PSK history (after (da, db) vs direct) => distinct keys.
    SurvivalTracker st_hist = ctx_b->survival_tracker;
    ASSERT_TRUE(st_hist.play(MoveOrPass::pass()).has_value());
    // Single pass keeps same stones, flips side & adds layout to history!
    const Tier2TTKey key_pass1 = ComputeTier2TTKey(
        prob_b, st_hist, *framed_b, ProbeVariant::kStrict, 1U, 800U, 30U, cfg);
    EXPECT_FALSE(key_b == key_pass1);

    // 4. Depth-truncated kDepthLimit entry MUST NOT be reused when queried with larger remaining_plies!
    Tier2TranspositionTable tt;
    Tier2TTEntry trunc_entry;
    trunc_entry.status = LifeStatus::kUnknown;
    trunc_entry.settled = false;
    trunc_entry.is_exact_terminal = false;
    trunc_entry.searched_remaining_plies = 0U;
    trunc_entry.branch_stop_reason = Tier2BranchStopReason::kDepthLimit;
    tt.store(key_b, trunc_entry);

    EXPECT_FALSE(tt.lookup(key_b, 2U).has_value());
    EXPECT_EQ(tt.misses(), 1U);
    EXPECT_TRUE(tt.lookup(key_b, 0U).has_value());
    EXPECT_EQ(tt.hits(), 1U);
    EXPECT_FALSE(tt.lookup(key_lenient, 0U).has_value());

    // 5. In-search transposition hit via shared_tt across two calls on identical context.
    auto tracker_res = QueryBudgetTracker::create(prob_b.budget);
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    boost::asio::io_context io;
    MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        KataGoResult r;
        r.root_visits = 800U;
        r.root_ownership_defender = UniformOwnership(+0.85F);
        co_return r;
    });

    Tier2TranspositionTable shared_tt;
    Tier2CandidateInput inp{.root_candidate = SgfMove("da"), .needs_verification = true};
    Tier2VerificationOptions opts;
    std::stop_source ss;

    const auto r1 = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob_b, *ctx_b, *framed_b, tracker, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
    ASSERT_TRUE(r1.has_value());
    const std::size_t queries_after_first = client.recorded_queries.size();
    EXPECT_EQ(queries_after_first, 2U);

    // Re-running same position with shared_tt must hit TT and issue ZERO new engine queries!
    auto tracker2_res = QueryBudgetTracker::create(prob_b.budget);
    ASSERT_TRUE(tracker2_res.has_value());
    QueryBudgetTracker tracker2 = std::move(*tracker2_res);
    const auto r2 = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob_b, *ctx_b, *framed_b, tracker2, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(client.recorded_queries.size(), queries_after_first);
    EXPECT_GE(r2->tt_hits, 1U);
    EXPECT_TRUE(tracker2.verify_invariants().has_value());
}

TEST(SubtreeAndShortcircuitTest, BudgetExhaustedTimeoutAndEngineErrorPreserveInvariantsAndReplyPriority) {
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][cb][ac][bc][cc])");

    // 1. OrderTier2Replies prioritizes PV -> target capture/atari/eye/ko -> remaining engine replies.
    {
        const auto ctx = AnalyzeProblemF1([&]() {
            TsumegoProblem p;
            p.initial_board = kill_board;
            p.to_play = Color::kWhite;
            p.polarity = ProblemPolarity::kKill;
            p.target_coord = SgfCoord("ba");
            return p;
        }());
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(
            [&]() {
                TsumegoProblem p;
                p.initial_board = kill_board;
                p.to_play = Color::kWhite;
                p.polarity = ProblemPolarity::kKill;
                p.target_coord = SgfCoord("ba");
                return p;
            }(),
            *ctx,
            MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());

        const MoveOrPass pv_mv = SgfMove("dc");
        const MoveOrPass cap_mv = SgfMove("aa"); // Captures Black ba (tier 2 tactical critical)!
        const MoveOrPass tac_ab = SgfMove("ab"); // Also tactical (tier 2) on `ba`'s small enclosed region!
        const MoveOrPass other_mv = SgfMove("db"); // Engine-only (tier 1) inside ROI!
        std::vector<MoveEvalInfo> infos = {
            MoveEvalInfo{.move = other_mv, .visits = 200U, .policy_prior = 0.5},
            MoveEvalInfo{.move = pv_mv, .visits = 100U, .policy_prior = 0.4},
        };
        const auto ordered = OrderTier2Replies(
            ctx->survival_tracker,
            framed->roi.roi_mask,
            ExtractArtificialProbeMoves(*framed),
            infos,
            pv_mv,
            4U);
        ASSERT_EQ(ordered.size(), 4U);
        EXPECT_EQ(ordered[0], pv_mv);
        EXPECT_EQ(ordered[1], cap_mv);
        EXPECT_EQ(ordered[2], tac_ab);
        EXPECT_EQ(ordered[3], other_mv);
    }

    // 2. BudgetExhausted leaves candidate unresolved and stops cleanly with invariants valid.
    {
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.target_coord = SgfCoord("ba");
        prob.budget.max_tier2_queries = 1U; // strict takes 1, lenient hits kStageQuotaExhausted!
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(-0.85F);
            co_return r;
        });

        Tier2CandidateInput inp{.root_candidate = SgfMove("da"), .needs_verification = true};
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, Tier2VerificationOptions{}, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->stop_reason, StopReason::kBudgetExhausted);
        EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
        EXPECT_EQ(tracker.unresolved_candidates()[0].move, SgfMove("da"));
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // 3. Timeout cancels in-flight Tier-2 query and reports kTimeout.
    {
        TsumegoProblem prob;
        prob.initial_board = kill_board;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.target_coord = SgfCoord("ba");
        prob.budget.timeout_ms = 25U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        std::atomic<uint32_t> stop_signals{0};
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token st)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            boost::asio::steady_timer timer(io, std::chrono::milliseconds(500));
            std::stop_callback cb(st, [&timer, &stop_signals]() noexcept {
                stop_signals.fetch_add(1U, std::memory_order_relaxed);
                (void)timer.cancel();
            });
            boost::system::error_code ec;
            co_await timer.async_wait(boost::asio::redirect_error(boost::asio::use_awaitable, ec));
            KataGoResult r;
            r.was_cancelled = st.stop_requested();
            co_return r;
        });

        Tier2CandidateInput inp{.root_candidate = SgfMove("da"), .needs_verification = true};
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, Tier2VerificationOptions{}, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        EXPECT_GE(stop_signals.load(), 1U);
        EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // 4. RulesOverridden voids Tier-2 kEngineEstimated while preserving root 1-ply kRuleProven!
    {
        const BoardState kill_1lib = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[ba]"
            "AW[ca][bb][da][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = kill_1lib;
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.optimize_sente_and_score = true;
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
            co_return tl::unexpected(EngineError{
                .code = EngineErrorCode::kRulesOverridden,
                .message = "rules overridden in tier2",
                .query_id = q.query_id,
                .actual_rules = "tromp-taylor",
            });
        });

        std::vector<Tier2CandidateInput> inputs = {
            Tier2CandidateInput{.root_candidate = SgfMove("aa"), .needs_verification = true},
            Tier2CandidateInput{.root_candidate = SgfMove("db"), .needs_verification = true},
        };
        Tier2VerificationOptions opts;
        opts.tiebreak_optimization_completed = false; // Do not short-circuit so db actually hits kRulesOverridden.
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, inputs, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value());
        EXPECT_TRUE(res->engine_path_aborted);
        EXPECT_TRUE(res->rules_overridden);
        EXPECT_TRUE(res->status_goal_achieved);
        EXPECT_FALSE(res->short_circuit_triggered);
        EXPECT_EQ(res->goal_proving_move, SgfMove("aa"));
        EXPECT_EQ(res->stop_reason, StopReason::kEngineError); // No short-circuit since tiebreak incomplete; db hit kEngineError.
        ASSERT_EQ(tracker.evaluated_candidates().size(), 1U);
        EXPECT_EQ(tracker.evaluated_candidates()[0].move, SgfMove("aa"));
        EXPECT_EQ(tracker.evaluated_candidates()[0].evidence_level, EvidenceLevel::kRuleProven);
        ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
        EXPECT_EQ(tracker.unresolved_candidates()[0].move, SgfMove("db"));
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, MismatchedOrForgedPriorSummaryRejectedWithoutProofOrSiblingCancel) {
    const BoardState kill_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][cb][ac][bc][cc])");
    const MoveOrPass proven_aa = SgfMove("aa");
    const MoveOrPass nonproven_db = SgfMove("db");
    const MoveOrPass other_dd = SgfMove("dd");

    TsumegoProblem prob;
    prob.initial_board = kill_board;
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.optimize_sente_and_score = false;
    prob.target_coord = SgfCoord("ba");
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    // Subcase A: nonproven_db receives a mismatched kRuleProven summary for other_dd (or forged same move)
    // with needs_verification=false -> MUST be rejected with error, never mark proof or cancel sibling!
    for (const bool same_move_forged : {false, true}) {
        SCOPED_TRACE(same_move_forged ? "forged_same_move_rule_proof" : "mismatched_other_move_rule_proof");
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        std::atomic<uint32_t> queries_sent{0};
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            queries_sent.fetch_add(1U, std::memory_order_relaxed);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(-0.85F);
            co_return r;
        });

        MoveEvalSummary bad_summary;
        bad_summary.move = same_move_forged ? nonproven_db : other_dd;
        bad_summary.status = LifeStatus::kDead;
        bad_summary.evidence_level = EvidenceLevel::kRuleProven;
        bad_summary.satisfies_target = true;

        std::vector<Tier2CandidateInput> inputs = {
            Tier2CandidateInput{
                .root_candidate = nonproven_db,
                .needs_verification = false,
                .prior_summary = bad_summary,
            },
            Tier2CandidateInput{
                .root_candidate = SgfMove("dc"),
                .needs_verification = true,
            },
        };
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, inputs, Tier2VerificationOptions{}, ss.get_token()));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(queries_sent.load(), 0U);
        EXPECT_TRUE(tracker.evaluated_candidates().empty());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B (positive control): genuinely rule-proven `aa` with matching `prior_summary` succeeds & short-circuits.
    {
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            co_return r;
        });

        MoveEvalSummary good_summary;
        good_summary.move = proven_aa;
        good_summary.status = LifeStatus::kDead;
        good_summary.evidence_level = EvidenceLevel::kRuleProven;
        good_summary.satisfies_target = true;

        std::vector<Tier2CandidateInput> inputs = {
            Tier2CandidateInput{
                .root_candidate = proven_aa,
                .needs_verification = false,
                .prior_summary = good_summary,
            },
            Tier2CandidateInput{
                .root_candidate = nonproven_db,
                .needs_verification = true,
            },
        };
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, inputs, Tier2VerificationOptions{}, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(res->status_goal_achieved);
        EXPECT_TRUE(res->short_circuit_triggered);
        EXPECT_EQ(res->goal_proving_move, proven_aa);
        EXPECT_EQ(res->stop_reason, StopReason::kRuleTerminated);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, WidthTruncationLeavesNarrowSearchUnresolvedAndWideSearchFindsRefutationWithTTConsistency) {
    // Closed 4x4 corner: Black plays `da`, engine PV lists `dc` (looks alive), while tactical capture `aa`
    // immediately refutes `da` via EvaluateOriginalBoardProof -> kDead!
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass root_da = SgfMove("da");
    const MoveOrPass reply_dc = SgfMove("dc");

    auto make_problem = [&]() {
        TsumegoProblem p;
        p.initial_board = corner;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.target_coord = SgfCoord("ba");
        p.budget.tier2_max_plies = 4U;
        p.budget.min_candidate_visits = 30U;
        return p;
    };

    const TsumegoProblem prob = make_problem();
    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    Tier2TranspositionTable shared_tt;

    auto make_client = [&](std::atomic<uint32_t>& query_count) {
        return MockKataGoClient([&](const KataGoQuery& q, std::stop_token)
                                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            query_count.fetch_add(1U, std::memory_order_relaxed);
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            if (branch.size() == 1U) {
                MoveEvalInfo rep;
                rep.move = reply_dc;
                rep.visits = 500U;
                rep.ownership_defender = UniformOwnership(+0.85F);
                rep.pv = {reply_dc};
                r.move_infos.push_back(rep);
            }
            co_return r;
        });
    };

    // Run 1: Narrow width (max_replies_per_ply = 1) checks only `dc` and omits tactical capture `aa`.
    // Must stay UNRESOLVED (NEVER falsely settled kUnconditionalAlive)!
    {
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);

        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 1U;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_FALSE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
        EXPECT_EQ(tracker.unresolved_candidates()[0].move, root_da);
        EXPECT_TRUE(tracker.evaluated_candidates().empty());
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Run 2: Wide width (max_replies_per_ply = 8) reusing the WARM shared_tt from Run 1.
    // MUST NOT reuse narrow entry; expands `aa` refutation and settles root_da to kDead (kEngineEstimated)!
    {
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);

        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 8U;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_GE(q_count.load(), 4U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_TRUE(res->candidates[0].refuted);
        EXPECT_TRUE(res->candidates[0].deep_rule_witness_seen);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Run 3: Cold empty TT with width = 8 MUST produce the exact same kDead conclusion.
    {
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);

        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 8U;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token(), nullptr));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_GE(q_count.load(), 4U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Run 4: Warm shared_tt with same width = 8 hits TT with 0 engine queries and gives exact same kDead!
    {
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);

        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 8U;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(q_count.load(), 0U);
        EXPECT_GE(res->tt_hits, 1U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, ReusedTier1EvidenceWithPvContinuationVerifiesPostCandidateReply) {
    // Closed 4x4 corner where PV `[da, dc]` is verified directly via Tier-2 using reused Tier-1 samples.
    const BoardState sealed_corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass root_da = SgfMove("da");
    const MoveOrPass reply_dc = SgfMove("dc");

    auto make_completed_evidence = [&](QueryBudgetTracker& tracker, ProbeVariant pv) {
        auto r = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
        EXPECT_TRUE(r.has_value());
        EXPECT_TRUE(tracker.mark_dispatched(r->id).has_value());
        EXPECT_TRUE(tracker.mark_completed(r->id).has_value());

        ProbeSampleEvidence ev;
        ev.probe = pv;
        ev.visits = 800U;
        ev.requested_max_visits = 800U;
        ev.ownership_defender = UniformOwnership(+0.85F);
        ev.target_ownership_mean = +0.85;
        ev.pv = {root_da, reply_dc}; // Post-candidate reply is pv[1] == reply_dc!
        ev.reservation_id = r->id;
        return ev;
    };

    // Subcase A: Reused Tier-1 samples with PV=[da, dc] MUST query and verify [da, dc] (finding refutation kDead).
    {
        TsumegoProblem prob;
        prob.initial_board = sealed_corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = 2U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;
        inp.strict_evidence = make_completed_evidence(tracker, ProbeVariant::kStrict);
        inp.lenient_evidence = make_completed_evidence(tracker, ProbeVariant::kLenient);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            EXPECT_EQ(branch.size(), 2U);
            if (branch.size() == 2U) {
                EXPECT_EQ(branch[0], root_da);
                EXPECT_EQ(branch[1], reply_dc);
            }
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(-0.85F);
            co_return r;
        });

        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 1U; // Tier-3 PV reply_dc is prioritized first; settling kDead (lowest rank) completes branch cleanly.
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_GE(client.recorded_queries.size(), 2U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_TRUE(res->candidates[0].refuted);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].max_reached_plies, 1U);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B (tier2_max_plies == 0): PV reply `dc` cannot be verified -> kDepthLimit & unresolved!
    // Subcase C (max_tier2_queries == 0): PV reply `dc` cannot be queried -> kBudgetExhausted & unresolved!
    for (const bool zero_budget : {false, true}) {
        SCOPED_TRACE(zero_budget ? "pv_pending_zero_budget" : "pv_pending_zero_depth");
        TsumegoProblem prob;
        prob.initial_board = sealed_corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = zero_budget ? 2U : 0U;
        prob.budget.max_tier2_queries = zero_budget ? 0U : 10U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;
        inp.strict_evidence = make_completed_evidence(tracker, ProbeVariant::kStrict);
        inp.lenient_evidence = make_completed_evidence(tracker, ProbeVariant::kLenient);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            ADD_FAILURE() << "No query should be dispatched when depth/budget is 0";
            co_return KataGoResult{};
        });

        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 1U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(client.recorded_queries.empty());
        EXPECT_FALSE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res->candidates[0].branch_stop_reason,
                  zero_budget ? Tier2BranchStopReason::kBudgetExhausted
                              : Tier2BranchStopReason::kDepthLimit);
        ASSERT_EQ(tracker.unresolved_candidates().size(), 1U);
        EXPECT_EQ(tracker.unresolved_candidates()[0].move, root_da);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, PreDispatchTimeoutPreservesCandidateIdentityAndUncheckedPartition) {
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
    MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                               -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
        ADD_FAILURE() << "Engine must not be called when already timed out on entry";
        co_return KataGoResult{};
    });

    Tier2CandidateInput inp{.root_candidate = cand_da, .needs_verification = true};
    Tier2VerificationOptions opts;
    opts.elapsed_ms_clock = [&]() -> uint32_t { return prob.budget.timeout_ms; };
    std::stop_source ss;

    const auto res = RunCoro(
        io,
        RunTier2SubtreeVerification(
            prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_TRUE(client.recorded_queries.empty());
    EXPECT_EQ(res->stop_reason, StopReason::kTimeout);
    ASSERT_EQ(res->candidates.size(), 1U);
    EXPECT_EQ(res->candidates[0].root_candidate, cand_da); // Must NOT default to pass!
    EXPECT_FALSE(res->candidates[0].settled);
    EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnknown);
    EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
    EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kTimeout);

    const auto unchecked_detailed = tracker.unchecked_entries();
    auto it = std::find_if(
        unchecked_detailed.begin(),
        unchecked_detailed.end(),
        [&](const UncheckedCandidateEntry& e) { return e.move == cand_da; });
    ASSERT_NE(it, unchecked_detailed.end());
    EXPECT_EQ(it->reason, UncheckedReason::kTimeout);
    EXPECT_TRUE(tracker.verify_invariants().has_value());
}

TEST(SubtreeAndShortcircuitTest, PvWithoutContinuationStillChecksBoardTacticalRefutationAndRespectsBudget) {
    // Subcase A: Sufficient reused Tier-1 samples with PV=[da] (no continuation in PV) MUST STILL
    // enumerate tactical critical reply `aa` (captures 1-liberty target) -> kDead, 0 engine queries!
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        const MoveOrPass root_da = SgfMove("da");

        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = 4U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        auto make_completed_pv_only = [&](ProbeVariant pv) {
            auto r = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tracker.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tracker.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(+0.85F);
            ev.target_ownership_mean = +0.85;
            ev.pv = {root_da}; // Root candidate only: no continuation!
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;
        inp.strict_evidence = make_completed_pv_only(ProbeVariant::kStrict);
        inp.lenient_evidence = make_completed_pv_only(ProbeVariant::kLenient);

        boost::asio::io_context io;
        std::atomic<uint32_t> q_count{0};
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            co_return r;
        });

        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 2U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(q_count.load(), 0U);
        ASSERT_EQ(res->candidates.size(), 1U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_TRUE(res->candidates[0].refuted);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kEngineEstimated);
        EXPECT_EQ(res->candidates[0].max_reached_plies, 1U);
        ASSERT_EQ(res->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(res->candidates[0].principal_line[0].move, root_da);
        EXPECT_EQ(res->candidates[0].principal_line[1].move, SgfMove("aa"));
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B1: When depth limit is 0 with tactical moves pending, candidate remains unresolved (kDepthLimit).
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        const MoveOrPass root_da = SgfMove("da");

        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = 0U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        auto make_completed_pv_only = [&](ProbeVariant pv) {
            auto r = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tracker.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tracker.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(+0.85F);
            ev.target_ownership_mean = +0.85;
            ev.pv = {root_da};
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;
        inp.strict_evidence = make_completed_pv_only(ProbeVariant::kStrict);
        inp.lenient_evidence = make_completed_pv_only(ProbeVariant::kLenient);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            co_return KataGoResult{};
        });

        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 2U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_FALSE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kDepthLimit);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }

    // Subcase B2: When max_tier2_queries == 0 on a 2-liberty tactical board (`AB[ba][bb]`), tactical reply cannot
    // be verified and candidate remains unresolved (kBudgetExhausted).
    {
        const BoardState corner_2lib = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][bb]"
            "AW[ca][cb][ac][bc][cc])");
        const MoveOrPass root_da = SgfMove("da");

        TsumegoProblem prob;
        prob.initial_board = corner_2lib;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = 4U;
        prob.budget.max_tier2_queries = 0U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        auto tracker_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tracker_res.has_value());
        QueryBudgetTracker tracker = std::move(*tracker_res);
        ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tracker.bind_framing(*framed).has_value());

        auto make_completed_pv_only = [&](ProbeVariant pv) {
            auto r = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tracker.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tracker.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(+0.85F);
            ev.target_ownership_mean = +0.85;
            ev.pv = {root_da};
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_da;
        inp.needs_verification = true;
        inp.strict_evidence = make_completed_pv_only(ProbeVariant::kStrict);
        inp.lenient_evidence = make_completed_pv_only(ProbeVariant::kLenient);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            ADD_FAILURE() << "Zero Tier-2 budget must not dispatch engine query";
            co_return KataGoResult{};
        });

        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 2U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tracker, client, std::span{&inp, 1U}, opts, ss.get_token()));
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_FALSE(res->candidates[0].settled);
        EXPECT_EQ(res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
        EXPECT_TRUE(tracker.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, WarmTTDoesNotSkipNewlySpecifiedInputPvReply) {
    // Subcase A: Non-tactical PL[B] kLive corner (`AB[bb] AW[da][db][dc][dd][cd][bd][ad]`);
    // run 1 with PV=[ea] fills warm TT with kUnconditionalAlive (no replies verified);
    // run 2 with PV=[ea, ec] MUST miss warm TT, verify `ec`, and return kDead (matching cold run);
    // run 3 with PV=[ea, ec] MUST hit TT with 0 new queries and return kDead.
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb]"
            "AW[da][db][dc][dd][cd][bd][ad])");
        const MoveOrPass root_ea = SgfMove("ea");
        const MoveOrPass reply_ec = SgfMove("ec");

        TsumegoProblem prob;
        prob.initial_board = board;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("bb");
        prob.budget.tier2_max_plies = 2U;
        prob.budget.min_candidate_visits = 30U;

        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        auto make_ev = [&](QueryBudgetTracker& tr, ProbeVariant pv, std::vector<MoveOrPass> pv_seq) {
            auto r = tr.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(+0.85F);
            ev.target_ownership_mean = +0.85;
            ev.pv = std::move(pv_seq);
            ev.reservation_id = r->id;
            return ev;
        };

        auto run_with_pv = [&](Tier2TranspositionTable& tt,
                               std::vector<MoveOrPass> pv_seq,
                               std::atomic<uint32_t>& q_count) {
            auto tr_res = QueryBudgetTracker::create(prob.budget);
            EXPECT_TRUE(tr_res.has_value());
            QueryBudgetTracker tr = std::move(*tr_res);
            EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            EXPECT_TRUE(tr.bind_framing(*framed).has_value());

            Tier2CandidateInput inp;
            inp.root_candidate = root_ea;
            inp.needs_verification = true;
            inp.strict_evidence = make_ev(tr, ProbeVariant::kStrict, pv_seq);
            inp.lenient_evidence = make_ev(tr, ProbeVariant::kLenient, pv_seq);

            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                       -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                q_count.fetch_add(1U, std::memory_order_relaxed);
                const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
                KataGoResult r;
                r.root_visits = 800U;
                if (branch.size() == 2U && branch[0] == root_ea && branch[1] == reply_ec) {
                    r.root_ownership_defender = UniformOwnership(-0.85F);
                } else {
                    r.root_ownership_defender = UniformOwnership(+0.85F);
                }
                co_return r;
            });

            Tier2VerificationOptions opts;
            opts.solver_config = framing_cfg;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            auto res = RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
            EXPECT_TRUE(tr.verify_invariants().has_value());
            return res;
        };

        // Cold reference for PV=[ea, ec]
        Tier2TranspositionTable cold_tt;
        std::atomic<uint32_t> cold_queries{0};
        const auto cold_res = run_with_pv(cold_tt, {root_ea, reply_ec}, cold_queries);
        ASSERT_TRUE(cold_res.has_value()) << cold_res.error().message;
        EXPECT_GE(cold_queries.load(), 2U);
        EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kDead);

        // Warm flow: fill TT with PV=[ea], then check PV=[ea, ec], then re-check PV=[ea, ec].
        Tier2TranspositionTable shared_tt;
        std::atomic<uint32_t> q1{0};
        const auto res1 = run_with_pv(shared_tt, {root_ea}, q1);
        ASSERT_TRUE(res1.has_value());
        EXPECT_EQ(res1->candidates[0].status, LifeStatus::kUnconditionalAlive);

        std::atomic<uint32_t> q2{0};
        const auto res2 = run_with_pv(shared_tt, {root_ea, reply_ec}, q2);
        ASSERT_TRUE(res2.has_value());
        EXPECT_GE(q2.load(), 2U); // Must NOT reuse PV=[ea] cache entry!
        EXPECT_EQ(res2->candidates[0].status, LifeStatus::kDead);

        std::atomic<uint32_t> q3{0};
        const auto res3 = run_with_pv(shared_tt, {root_ea, reply_ec}, q3);
        ASSERT_TRUE(res3.has_value());
        EXPECT_EQ(q3.load(), 0U);
        EXPECT_GE(res3->tt_hits, 1U);
        EXPECT_EQ(res3->candidates[0].status, LifeStatus::kDead);
    }

    // Subcase B: Closed 4x4 corner (`AB[ba][ab][bb] AW[ca][cb][ac][bc][cc]`), fill TT with PV=[da] then PV=[da, aa].
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        const MoveOrPass root_da = SgfMove("da");
        const MoveOrPass reply_aa = SgfMove("aa");

        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("ba");
        prob.budget.tier2_max_plies = 2U;
        prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value());

        Tier2TranspositionTable shared_tt;
        for (const auto& pv_seq :
             std::array<std::vector<MoveOrPass>, 2>{{{root_da}, {root_da, reply_aa}}}) {
            auto tr_res = QueryBudgetTracker::create(prob.budget);
            ASSERT_TRUE(tr_res.has_value());
            QueryBudgetTracker tr = std::move(*tr_res);
            ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            ASSERT_TRUE(tr.bind_framing(*framed).has_value());

            auto make_ev = [&](ProbeVariant pv) {
                auto r = tr.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
                EXPECT_TRUE(r.has_value());
                EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
                EXPECT_TRUE(tr.mark_completed(r->id).has_value());
                ProbeSampleEvidence ev;
                ev.probe = pv;
                ev.visits = 400U;
                ev.requested_max_visits = 400U;
                ev.ownership_defender = UniformOwnership(+0.85F);
                ev.target_ownership_mean = +0.85;
                ev.pv = pv_seq;
                ev.reservation_id = r->id;
                return ev;
            };

            Tier2CandidateInput inp;
            inp.root_candidate = root_da;
            inp.needs_verification = true;
            inp.strict_evidence = make_ev(ProbeVariant::kStrict);
            inp.lenient_evidence = make_ev(ProbeVariant::kLenient);

            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                       -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult r;
                r.root_visits = 800U;
                r.root_ownership_defender = UniformOwnership(+0.85F);
                co_return r;
            });

            Tier2VerificationOptions opts;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            const auto res = RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
            ASSERT_TRUE(res.has_value());
            EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
            EXPECT_TRUE(tr.verify_invariants().has_value());
        }
    }
}

TEST(SubtreeAndShortcircuitTest, TTKeySeparatesOverrideSettingsAndInvalidatesChangedEngineConfig) {
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[W]"
        "AB[ba]"
        "AW[ca][bb][cb][ac][bc][cc][ab])");
    const MoveOrPass root_da = SgfMove("da");

    TsumegoProblem prob;
    prob.initial_board = board;
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.budget.tier2_max_plies = 2U;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    // 1. Direct ComputeTier2TTKey separation across all KataGoOverrideSettings fields.
    {
        SolverConfig cfg;
        KataGoOverrideSettings base;
        const Tier2TTKey k_base = ComputeTier2TTKey(
            prob, ctx->survival_tracker, *framed, ProbeVariant::kStrict, 1U, 800U, 30U, cfg, 2U, 1U, base);

        KataGoOverrideSettings ov_noise = base;
        ov_noise.wide_root_noise = 0.25;
        const Tier2TTKey k_noise = ComputeTier2TTKey(
            prob, ctx->survival_tracker, *framed, ProbeVariant::kStrict, 1U, 800U, 30U, cfg, 2U, 1U, ov_noise);
        EXPECT_NE(k_base.tt_hash, k_noise.tt_hash);
        EXPECT_FALSE(k_base == k_noise);

        KataGoOverrideSettings ov_temp = base;
        ov_temp.root_policy_temperature = 1.5;
        const Tier2TTKey k_temp = ComputeTier2TTKey(
            prob, ctx->survival_tracker, *framed, ProbeVariant::kStrict, 1U, 800U, 30U, cfg, 2U, 1U, ov_temp);
        EXPECT_NE(k_base.tt_hash, k_temp.tt_hash);
        EXPECT_FALSE(k_base == k_temp);

        KataGoOverrideSettings ov_fpu = base;
        ov_fpu.root_fpu_reduction_max = 0.1;
        const Tier2TTKey k_fpu = ComputeTier2TTKey(
            prob, ctx->survival_tracker, *framed, ProbeVariant::kStrict, 1U, 800U, 30U, cfg, 2U, 1U, ov_fpu);
        EXPECT_NE(k_base.tt_hash, k_fpu.tt_hash);
        EXPECT_FALSE(k_base == k_fpu);

        KataGoOverrideSettings ov_sym = base;
        ov_sym.root_num_symmetries_to_sample = 4U;
        const Tier2TTKey k_sym = ComputeTier2TTKey(
            prob, ctx->survival_tracker, *framed, ProbeVariant::kStrict, 1U, 800U, 30U, cfg, 2U, 1U, ov_sym);
        EXPECT_NE(k_base.tt_hash, k_sym.tt_hash);
        EXPECT_FALSE(k_base == k_sym);
    }

    // 2. End-to-end: engine outcome depends on override_settings.root_policy_temperature; changing it
    // from unset -> 1.5 MUST invalidate TT and re-query (matching cold run), then 3rd run hits TT!
    auto make_client = [&](std::atomic<uint32_t>& q_count) {
        return MockKataGoClient([&](const KataGoQuery& q, std::stop_token)
                                    -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            KataGoResult r;
            r.root_visits = 800U;
            const bool is_temp_1_5 = q.override_settings.root_policy_temperature.has_value() &&
                                     *q.override_settings.root_policy_temperature == 1.5;
            r.root_ownership_defender = UniformOwnership(is_temp_1_5 ? +0.85F : -0.85F);
            co_return r;
        });
    };

    Tier2TranspositionTable shared_tt;

    // Run 1: unset temperature -> -0.85F -> kDead (2 queries).
    {
        auto tr_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);
        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(q_count.load(), 2U);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
    }

    // Run 2: root_policy_temperature = 1.5 on same shared_tt -> MUST miss TT, issue 2 queries, return kUnconditionalAlive!
    {
        auto tr_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);
        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.override_settings.root_policy_temperature = 1.5;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(q_count.load(), 2U);
        EXPECT_EQ(res->tt_hits, 0U);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnconditionalAlive);
    }

    // Run 3: repeat root_policy_temperature = 1.5 on same shared_tt -> hits TT with 0 queries!
    {
        auto tr_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        std::atomic<uint32_t> q_count{0};
        auto client = make_client(q_count);
        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.override_settings.root_policy_temperature = 1.5;
        boost::asio::io_context io;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(q_count.load(), 0U);
        EXPECT_GE(res->tt_hits, 1U);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kUnconditionalAlive);
    }
}

TEST(SubtreeAndShortcircuitTest, TTHitRestoresRelativeVerificationDepthForCandidateAndBranchRecord) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const MoveOrPass root_da = SgfMove("da");
    const MoveOrPass reply_aa = SgfMove("aa");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("ba");
    prob.budget.tier2_max_plies = 4U;
    prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    Tier2TranspositionTable shared_tt;

    for (const bool is_warm : {false, true}) {
        SCOPED_TRACE(is_warm ? "warm_tt_hit" : "cold_tt_miss");
        auto tr_res = QueryBudgetTracker::create(prob.budget);
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);

        std::atomic<uint32_t> q_count{0};
        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            KataGoResult r;
            r.root_visits = 800U;
            r.root_ownership_defender = UniformOwnership(+0.85F);
            co_return r;
        });

        Tier2CandidateInput inp{.root_candidate = root_da, .needs_verification = true};
        Tier2VerificationOptions opts;
        opts.max_replies_per_ply = 2U;
        std::stop_source ss;
        const auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &shared_tt));
        ASSERT_TRUE(res.has_value()) << res.error().message;

        if (!is_warm) {
            EXPECT_EQ(q_count.load(), 2U);
            EXPECT_EQ(res->tt_hits, 0U);
        } else {
            EXPECT_EQ(q_count.load(), 0U);
            EXPECT_GE(res->tt_hits, 1U);
        }
        ASSERT_EQ(res->candidates.size(), 1U);
        ASSERT_EQ(res->tier2_branches.size(), 1U);
        EXPECT_TRUE(res->candidates[0].settled);
        EXPECT_TRUE(res->candidates[0].refuted);
        EXPECT_EQ(res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res->candidates[0].max_reached_plies, 1U);
        EXPECT_EQ(res->tier2_branches[0].reached_plies, 1U);
        ASSERT_EQ(res->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(res->candidates[0].principal_line[0].move, root_da);
        EXPECT_EQ(res->candidates[0].principal_line[1].move, reply_aa);
        EXPECT_TRUE(tr.verify_invariants().has_value());
    }
}

TEST(SubtreeAndShortcircuitTest, WarmTTDoesNotBypassRequiredEqualProbeWhenSuppliedSamplesFlipKo) {
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb]"
        "AW[da][db][dc][dd][cd][bd][ad])");
    const MoveOrPass root_ea = SgfMove("ea");

    TsumegoProblem prob;
    prob.initial_board = board;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("bb");
    prob.budget.tier2_max_plies = 2U;
    prob.budget.max_tier2_queries = 0U;
    prob.budget.min_candidate_visits = 30U;

    SolverConfig framing_cfg;
    framing_cfg.ko_swing_alpha = 1.0;
    framing_cfg.closed_roi_margin = 3U;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value());
    FramingConfig fcfg = MakeFramingConfig(framing_cfg);
    fcfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto run_case = [&](Tier2TranspositionTable& tt,
                        float strict_val,
                        float lenient_val,
                        std::optional<float> equal_val) {
        auto tr_res = QueryBudgetTracker::create(prob.budget);
        EXPECT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        EXPECT_TRUE(tr.bind_framing(*framed).has_value());

        auto make_ev = [&](ProbeVariant pv, float val) {
            const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                               ? QueryBudgetStage::kRootEqualProbe
                                               : QueryBudgetStage::kRootBaseProbes;
            auto r = tr.try_reserve(stage, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(val);
            ev.target_ownership_mean = static_cast<double>(val);
            ev.pv = {root_ea};
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_ea;
        inp.needs_verification = true;
        inp.strict_evidence = make_ev(ProbeVariant::kStrict, strict_val);
        inp.lenient_evidence = make_ev(ProbeVariant::kLenient, lenient_val);
        if (equal_val.has_value()) {
            EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
            inp.equal_evidence = make_ev(ProbeVariant::kEqual, *equal_val);
        }

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            ADD_FAILURE() << "Zero Tier-2 budget must not reach engine";
            co_return KataGoResult{};
        });

        Tier2VerificationOptions opts;
        opts.solver_config = framing_cfg;
        opts.max_replies_per_ply = 2U;
        std::stop_source ss;
        auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        EXPECT_TRUE(tr.verify_invariants().has_value());
        return res;
    };

    // Cold reference when strict=-0.85, lenient=+0.85, equal=nullopt (must stay unresolved kBudgetExhausted).
    {
        Tier2TranspositionTable cold_tt;
        const auto cold_res = run_case(cold_tt, -0.85F, +0.85F, std::nullopt);
        ASSERT_TRUE(cold_res.has_value()) << cold_res.error().message;
        EXPECT_FALSE(cold_res->candidates[0].settled);
        EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(cold_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(cold_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
    }

    Tier2TranspositionTable shared_tt;

    // Run 1: strict=+0.85, lenient=+0.85 -> settles kUnconditionalAlive into shared_tt.
    {
        const auto res1 = run_case(shared_tt, +0.85F, +0.85F, std::nullopt);
        ASSERT_TRUE(res1.has_value()) << res1.error().message;
        EXPECT_TRUE(res1->candidates[0].settled);
        EXPECT_EQ(res1->candidates[0].status, LifeStatus::kUnconditionalAlive);
    }

    // Run 2: strict=-0.85, lenient=+0.85, equal=nullopt on warm shared_tt -> MUST miss TT and stay unresolved!
    {
        const auto res2 = run_case(shared_tt, -0.85F, +0.85F, std::nullopt);
        ASSERT_TRUE(res2.has_value()) << res2.error().message;
        EXPECT_EQ(res2->tt_hits, 0U);
        EXPECT_FALSE(res2->candidates[0].settled);
        EXPECT_EQ(res2->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res2->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res2->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
    }

    // Run 3: strict=-0.85, lenient=+0.85, equal=+0.85 on shared_tt -> settles kDefenderFavorableKo.
    {
        const auto res3 = run_case(shared_tt, -0.85F, +0.85F, +0.85F);
        ASSERT_TRUE(res3.has_value()) << res3.error().message;
        EXPECT_EQ(res3->tt_hits, 0U);
        EXPECT_TRUE(res3->candidates[0].settled);
        EXPECT_EQ(res3->candidates[0].status, LifeStatus::kDefenderFavorableKo);
    }

    // Run 4: repeat with equal=+0.85 -> hits TT cleanly!
    {
        const auto res4 = run_case(shared_tt, -0.85F, +0.85F, +0.85F);
        ASSERT_TRUE(res4.has_value()) << res4.error().message;
        EXPECT_GE(res4->tt_hits, 1U);
        EXPECT_TRUE(res4->candidates[0].settled);
        EXPECT_EQ(res4->candidates[0].status, LifeStatus::kDefenderFavorableKo);
    }

    // Run 5: repeat without equal after Run 3 stored caller-supplied equal -> MUST STILL miss TT and stay unresolved!
    {
        const auto res5 = run_case(shared_tt, -0.85F, +0.85F, std::nullopt);
        ASSERT_TRUE(res5.has_value()) << res5.error().message;
        EXPECT_EQ(res5->tt_hits, 0U);
        EXPECT_FALSE(res5->candidates[0].settled);
        EXPECT_EQ(res5->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res5->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res5->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
    }
}

TEST(SubtreeAndShortcircuitTest, WarmTTRejectsCachedRefutationExceedingCurrentMaxPliesAndReusesWhenRestored) {
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb]"
        "AW[da][db][dc][dd][cd][bd][ad])");
    const MoveOrPass root_ea = SgfMove("ea");
    const MoveOrPass reply_ec = SgfMove("ec");

    SolverConfig framing_cfg;
    framing_cfg.ko_swing_alpha = 1.0;
    framing_cfg.closed_roi_margin = 3U;

    TsumegoProblem base_prob;
    base_prob.initial_board = board;
    base_prob.to_play = Color::kBlack;
    base_prob.polarity = ProblemPolarity::kLive;
    base_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    base_prob.target_coord = SgfCoord("bb");
    base_prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(base_prob);
    ASSERT_TRUE(ctx.has_value());
    FramingConfig fcfg = MakeFramingConfig(framing_cfg);
    fcfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(base_prob, *ctx, fcfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto run_depth = [&](Tier2TranspositionTable& tt,
                         uint32_t max_plies,
                         std::atomic<uint32_t>& q_count) {
        TsumegoProblem prob = base_prob;
        prob.budget.tier2_max_plies = max_plies;

        auto tr_res = QueryBudgetTracker::create(prob.budget);
        EXPECT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        EXPECT_TRUE(tr.bind_framing(*framed).has_value());

        auto make_ev = [&](ProbeVariant pv) {
            auto r = tr.try_reserve(QueryBudgetStage::kRootBaseProbes, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(+0.85F);
            ev.target_ownership_mean = +0.85;
            ev.pv = {root_ea, reply_ec};
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_ea;
        inp.needs_verification = true;
        inp.strict_evidence = make_ev(ProbeVariant::kStrict);
        inp.lenient_evidence = make_ev(ProbeVariant::kLenient);

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            KataGoResult r;
            r.root_visits = 800U;
            if (branch.size() == 2U && branch[0] == root_ea && branch[1] == reply_ec) {
                r.root_ownership_defender = UniformOwnership(-0.85F);
            } else {
                r.root_ownership_defender = UniformOwnership(+0.85F);
            }
            co_return r;
        });

        Tier2VerificationOptions opts;
        opts.solver_config = framing_cfg;
        opts.max_replies_per_ply = 1U;
        std::stop_source ss;
        auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        EXPECT_TRUE(tr.verify_invariants().has_value());
        return res;
    };

    // Cold control at tier2_max_plies == 0: must remain unresolved with reached_plies == 0.
    {
        Tier2TranspositionTable cold_tt;
        std::atomic<uint32_t> cold_q{0};
        const auto cold_res = run_depth(cold_tt, 0U, cold_q);
        ASSERT_TRUE(cold_res.has_value()) << cold_res.error().message;
        EXPECT_EQ(cold_q.load(), 0U);
        EXPECT_FALSE(cold_res->candidates[0].settled);
        EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(cold_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(cold_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kDepthLimit);
        EXPECT_EQ(cold_res->candidates[0].max_reached_plies, 0U);
        EXPECT_EQ(cold_res->tier2_branches[0].reached_plies, 0U);
    }

    Tier2TranspositionTable shared_tt;

    // Run 1 (max_plies == 1): verifies `ea -> ec` refutation (`kDead`, depth 1) and populates shared_tt.
    {
        std::atomic<uint32_t> q1{0};
        const auto res1 = run_depth(shared_tt, 1U, q1);
        ASSERT_TRUE(res1.has_value()) << res1.error().message;
        EXPECT_GE(q1.load(), 2U);
        EXPECT_TRUE(res1->candidates[0].settled);
        EXPECT_TRUE(res1->candidates[0].refuted);
        EXPECT_EQ(res1->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res1->candidates[0].max_reached_plies, 1U);
        EXPECT_EQ(res1->tier2_branches[0].reached_plies, 1U);
        ASSERT_EQ(res1->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(res1->candidates[0].principal_line[0].move, root_ea);
        EXPECT_EQ(res1->candidates[0].principal_line[1].move, reply_ec);
    }

    // Run 2 (max_plies == 0 on warm shared_tt): MUST NOT reuse depth-1 refutation; stays unresolved at depth 0!
    {
        std::atomic<uint32_t> q2{0};
        const auto res2 = run_depth(shared_tt, 0U, q2);
        ASSERT_TRUE(res2.has_value()) << res2.error().message;
        EXPECT_EQ(res2->tt_hits, 0U);
        EXPECT_EQ(q2.load(), 0U);
        EXPECT_FALSE(res2->candidates[0].settled);
        EXPECT_EQ(res2->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res2->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(res2->candidates[0].branch_stop_reason, Tier2BranchStopReason::kDepthLimit);
        EXPECT_EQ(res2->candidates[0].max_reached_plies, 0U);
        EXPECT_EQ(res2->tier2_branches[0].reached_plies, 0U);
    }

    // Run 3 (max_plies restored to 1 on shared_tt): cleanly reuses cached depth-1 refutation with 0 queries!
    {
        std::atomic<uint32_t> q3{0};
        const auto res3 = run_depth(shared_tt, 1U, q3);
        ASSERT_TRUE(res3.has_value()) << res3.error().message;
        EXPECT_GE(res3->tt_hits, 1U);
        EXPECT_EQ(q3.load(), 0U);
        EXPECT_TRUE(res3->candidates[0].settled);
        EXPECT_TRUE(res3->candidates[0].refuted);
        EXPECT_EQ(res3->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res3->candidates[0].max_reached_plies, 1U);
        EXPECT_EQ(res3->tier2_branches[0].reached_plies, 1U);
        ASSERT_EQ(res3->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(res3->candidates[0].principal_line[0].move, root_ea);
        EXPECT_EQ(res3->candidates[0].principal_line[1].move, reply_ec);
    }
}

TEST(SubtreeAndShortcircuitTest, RequiredEqualProbePvReplyCheckedInColdSearchAndWarmTT) {
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb]"
        "AW[da][db][dc][dd][cd][bd][ad])");
    const MoveOrPass root_ea = SgfMove("ea");
    const MoveOrPass reply_ec = SgfMove("ec");

    SolverConfig framing_cfg;
    framing_cfg.ko_swing_alpha = 1.0;
    framing_cfg.closed_roi_margin = 3U;

    TsumegoProblem base_prob;
    base_prob.initial_board = board;
    base_prob.to_play = Color::kBlack;
    base_prob.polarity = ProblemPolarity::kLive;
    base_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    base_prob.target_coord = SgfCoord("bb");
    base_prob.budget.tier2_max_plies = 2U;
    base_prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(base_prob);
    ASSERT_TRUE(ctx.has_value());
    FramingConfig fcfg = MakeFramingConfig(framing_cfg);
    fcfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(base_prob, *ctx, fcfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto run_case = [&](Tier2TranspositionTable& tt,
                        uint32_t max_tier2_queries,
                        std::vector<MoveOrPass> strict_pv,
                        std::vector<MoveOrPass> lenient_pv,
                        std::vector<MoveOrPass> equal_pv,
                        std::atomic<uint32_t>& q_count) {
        TsumegoProblem prob = base_prob;
        prob.budget.max_tier2_queries = max_tier2_queries;

        auto tr_res = QueryBudgetTracker::create(prob.budget);
        EXPECT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        EXPECT_TRUE(tr.bind_framing(*framed).has_value());

        auto make_ev = [&](ProbeVariant pv, float val, std::vector<MoveOrPass> pv_seq) {
            const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                               ? QueryBudgetStage::kRootEqualProbe
                                               : QueryBudgetStage::kRootBaseProbes;
            auto r = tr.try_reserve(stage, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = 400U;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(val);
            ev.target_ownership_mean = static_cast<double>(val);
            ev.pv = std::move(pv_seq);
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_ea;
        inp.needs_verification = true;
        inp.strict_evidence = make_ev(ProbeVariant::kStrict, -0.85F, std::move(strict_pv));
        inp.lenient_evidence = make_ev(ProbeVariant::kLenient, +0.85F, std::move(lenient_pv));
        EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
        inp.equal_evidence = make_ev(ProbeVariant::kEqual, +0.85F, std::move(equal_pv));

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            KataGoResult r;
            r.root_visits = 800U;
            if (branch.size() == 2U && branch[0] == root_ea && branch[1] == reply_ec) {
                r.root_ownership_defender = UniformOwnership(-0.85F);
            } else {
                r.root_ownership_defender = UniformOwnership(+0.85F);
            }
            co_return r;
        });

        Tier2VerificationOptions opts;
        opts.solver_config = framing_cfg;
        opts.max_replies_per_ply = 1U;
        std::stop_source ss;
        auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        EXPECT_TRUE(tr.verify_invariants().has_value());
        return res;
    };

    // Control with ec reported by strict PV under budget=0 and budget=8:
    {
        Tier2TranspositionTable cold_tt;
        std::atomic<uint32_t> q0{0};
        const auto res0 = run_case(cold_tt, 0U, {root_ea, reply_ec}, {root_ea}, {root_ea}, q0);
        ASSERT_TRUE(res0.has_value());
        EXPECT_FALSE(res0->candidates[0].settled);
        EXPECT_EQ(res0->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);

        std::atomic<uint32_t> q8{0};
        const auto res8 = run_case(cold_tt, 8U, {root_ea, reply_ec}, {root_ea}, {root_ea}, q8);
        ASSERT_TRUE(res8.has_value());
        EXPECT_EQ(q8.load(), 2U);
        EXPECT_TRUE(res8->candidates[0].settled);
        EXPECT_TRUE(res8->candidates[0].refuted);
        EXPECT_EQ(res8->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(res8->candidates[0].max_reached_plies, 1U);
    }

    // Main target: ec reported ONLY by required equal probe (`equal.pv = [ea, ec]`)!
    // Prepare a warm TT populated with `equal.pv = [ea]` (settling as kDefenderFavorableKo).
    Tier2TranspositionTable warm_tt;
    {
        std::atomic<uint32_t> q_fill{0};
        const auto fill_res = run_case(warm_tt, 8U, {root_ea}, {root_ea}, {root_ea}, q_fill);
        ASSERT_TRUE(fill_res.has_value());
        EXPECT_EQ(q_fill.load(), 0U);
        EXPECT_TRUE(fill_res->candidates[0].settled);
        EXPECT_EQ(fill_res->candidates[0].status, LifeStatus::kDefenderFavorableKo);
    }

    // 1) Budget == 0 with `equal.pv = [ea, ec]`: BOTH cold and warm TT MUST remain unresolved!
    {
        Tier2TranspositionTable cold_tt;
        std::atomic<uint32_t> q_cold{0};
        const auto cold_res = run_case(cold_tt, 0U, {root_ea}, {root_ea}, {root_ea, reply_ec}, q_cold);
        ASSERT_TRUE(cold_res.has_value());
        EXPECT_EQ(q_cold.load(), 0U);
        EXPECT_FALSE(cold_res->candidates[0].settled);
        EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(cold_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(cold_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);

        std::atomic<uint32_t> q_warm{0};
        const auto warm_res = run_case(warm_tt, 0U, {root_ea}, {root_ea}, {root_ea, reply_ec}, q_warm);
        ASSERT_TRUE(warm_res.has_value());
        EXPECT_EQ(warm_res->tt_hits, 0U);
        EXPECT_EQ(q_warm.load(), 0U);
        EXPECT_FALSE(warm_res->candidates[0].settled);
        EXPECT_EQ(warm_res->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(warm_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(warm_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
    }

    // 2) Budget == 8 with `equal.pv = [ea, ec]`: BOTH cold and warm TT query `ec` (2 queries) and prove kDead!
    {
        Tier2TranspositionTable cold_tt;
        std::atomic<uint32_t> q_cold{0};
        const auto cold_res = run_case(cold_tt, 8U, {root_ea}, {root_ea}, {root_ea, reply_ec}, q_cold);
        ASSERT_TRUE(cold_res.has_value());
        EXPECT_EQ(q_cold.load(), 2U);
        EXPECT_TRUE(cold_res->candidates[0].settled);
        EXPECT_TRUE(cold_res->candidates[0].refuted);
        EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(cold_res->candidates[0].max_reached_plies, 1U);
        ASSERT_EQ(cold_res->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(cold_res->candidates[0].principal_line[0].move, root_ea);
        EXPECT_EQ(cold_res->candidates[0].principal_line[1].move, reply_ec);

        std::atomic<uint32_t> q_warm{0};
        const auto warm_res = run_case(warm_tt, 8U, {root_ea}, {root_ea}, {root_ea, reply_ec}, q_warm);
        ASSERT_TRUE(warm_res.has_value());
        EXPECT_EQ(warm_res->tt_hits, 0U);
        EXPECT_EQ(q_warm.load(), 2U);
        EXPECT_TRUE(warm_res->candidates[0].settled);
        EXPECT_TRUE(warm_res->candidates[0].refuted);
        EXPECT_EQ(warm_res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(warm_res->candidates[0].max_reached_plies, 1U);
        ASSERT_EQ(warm_res->candidates[0].principal_line.size(), 2U);
        EXPECT_EQ(warm_res->candidates[0].principal_line[0].move, root_ea);
        EXPECT_EQ(warm_res->candidates[0].principal_line[1].move, reply_ec);

        // Repeat with warm_tt after `ec` was verified: now hits TT cleanly with 0 queries!
        std::atomic<uint32_t> q_hit{0};
        const auto hit_res = run_case(warm_tt, 8U, {root_ea}, {root_ea}, {root_ea, reply_ec}, q_hit);
        ASSERT_TRUE(hit_res.has_value());
        EXPECT_GE(hit_res->tt_hits, 1U);
        EXPECT_EQ(q_hit.load(), 0U);
        EXPECT_TRUE(hit_res->candidates[0].settled);
        EXPECT_TRUE(hit_res->candidates[0].refuted);
        EXPECT_EQ(hit_res->candidates[0].status, LifeStatus::kDead);
        EXPECT_EQ(hit_res->candidates[0].max_reached_plies, 1U);
    }
}

TEST(SubtreeAndShortcircuitTest, PartialBaseSamplesNeedingRefillStillCheckRequiredEqualPvReplyInWarmTT) {
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[bb]"
        "AW[da][db][dc][dd][cd][bd][ad])");
    const MoveOrPass root_ea = SgfMove("ea");
    const MoveOrPass reply_ec = SgfMove("ec");

    SolverConfig framing_cfg;
    framing_cfg.ko_swing_alpha = 1.0;
    framing_cfg.closed_roi_margin = 3U;

    TsumegoProblem base_prob;
    base_prob.initial_board = board;
    base_prob.to_play = Color::kBlack;
    base_prob.polarity = ProblemPolarity::kLive;
    base_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    base_prob.target_coord = SgfCoord("bb");
    base_prob.budget.tier2_max_plies = 2U;
    base_prob.budget.min_candidate_visits = 30U;

    const auto ctx = AnalyzeProblemF1(base_prob);
    ASSERT_TRUE(ctx.has_value());
    FramingConfig fcfg = MakeFramingConfig(framing_cfg);
    fcfg.sente_dame_enabled = false;
    const auto framed = FrameTsumegoProblem(base_prob, *ctx, fcfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    const float strict_komi = static_cast<float>(framed->probe(ProbeVariant::kStrict).komi.clamped_komi);

    auto run_case = [&](Tier2TranspositionTable& tt,
                        uint32_t max_tier2_queries,
                        uint32_t strict_visits,
                        uint32_t lenient_visits,
                        std::vector<MoveOrPass> equal_pv,
                        std::atomic<uint32_t>& q_count) {
        TsumegoProblem prob = base_prob;
        prob.budget.max_tier2_queries = max_tier2_queries;

        auto tr_res = QueryBudgetTracker::create(prob.budget);
        EXPECT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        EXPECT_TRUE(tr.bind_framing(*framed).has_value());

        auto make_ev = [&](ProbeVariant pv,
                           uint32_t visits,
                           float val,
                           std::vector<MoveOrPass> pv_seq) {
            const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                               ? QueryBudgetStage::kRootEqualProbe
                                               : QueryBudgetStage::kRootBaseProbes;
            auto r = tr.try_reserve(stage, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = visits;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(val);
            ev.target_ownership_mean = static_cast<double>(val);
            ev.pv = std::move(pv_seq);
            ev.reservation_id = r->id;
            return ev;
        };

        Tier2CandidateInput inp;
        inp.root_candidate = root_ea;
        inp.needs_verification = true;
        inp.strict_evidence = make_ev(ProbeVariant::kStrict, strict_visits, -0.85F, {root_ea});
        inp.lenient_evidence = make_ev(ProbeVariant::kLenient, lenient_visits, +0.85F, {root_ea});
        EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
        inp.equal_evidence = make_ev(ProbeVariant::kEqual, 400U, +0.85F, std::move(equal_pv));

        boost::asio::io_context io;
        MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                   -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
            q_count.fetch_add(1U, std::memory_order_relaxed);
            const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
            KataGoResult r;
            r.root_visits = 800U;
            if (branch.size() == 2U && branch[0] == root_ea && branch[1] == reply_ec) {
                r.root_ownership_defender = UniformOwnership(-0.85F);
            } else if (q.calibrated_komi == strict_komi) {
                r.root_ownership_defender = UniformOwnership(-0.85F);
            } else {
                r.root_ownership_defender = UniformOwnership(+0.85F);
            }
            co_return r;
        });

        Tier2VerificationOptions opts;
        opts.solver_config = framing_cfg;
        opts.max_replies_per_ply = 1U;
        std::stop_source ss;
        auto res = RunCoro(
            io,
            RunTier2SubtreeVerification(
                prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        EXPECT_TRUE(tr.verify_invariants().has_value());
        return res;
    };

    for (const bool low_strict : {true, false}) {
        SCOPED_TRACE(low_strict ? "strict_1_visit_needs_refill" : "lenient_1_visit_needs_refill");
        const uint32_t s_visits = low_strict ? 1U : 400U;
        const uint32_t l_visits = low_strict ? 400U : 1U;

        // Pre-populate warm_tt with full sufficient base samples (`PV=[ea]`) -> kDefenderFavorableKo.
        Tier2TranspositionTable warm_tt;
        {
            std::atomic<uint32_t> q_fill{0};
            const auto fill_res = run_case(warm_tt, 8U, 400U, 400U, {root_ea}, q_fill);
            ASSERT_TRUE(fill_res.has_value());
            EXPECT_EQ(q_fill.load(), 0U);
            EXPECT_TRUE(fill_res->candidates[0].settled);
            EXPECT_EQ(fill_res->candidates[0].status, LifeStatus::kDefenderFavorableKo);
        }

        // 1) Budget == 0 with partial base sample and equal PV=[ea, ec]: both cold & warm MUST be unresolved!
        {
            Tier2TranspositionTable cold_tt;
            std::atomic<uint32_t> q_cold{0};
            const auto cold_res = run_case(cold_tt, 0U, s_visits, l_visits, {root_ea, reply_ec}, q_cold);
            ASSERT_TRUE(cold_res.has_value());
            EXPECT_EQ(q_cold.load(), 0U);
            EXPECT_FALSE(cold_res->candidates[0].settled);
            EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(cold_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_EQ(cold_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);

            std::atomic<uint32_t> q_warm{0};
            const auto warm_res = run_case(warm_tt, 0U, s_visits, l_visits, {root_ea, reply_ec}, q_warm);
            ASSERT_TRUE(warm_res.has_value());
            EXPECT_EQ(warm_res->tt_hits, 0U);
            EXPECT_EQ(q_warm.load(), 0U);
            EXPECT_FALSE(warm_res->candidates[0].settled);
            EXPECT_EQ(warm_res->candidates[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(warm_res->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_EQ(warm_res->candidates[0].branch_stop_reason, Tier2BranchStopReason::kBudgetExhausted);
        }

        // 2) Budget == 8: both cold & warm MUST refill 1 base probe + 2 ec queries (3 total) and find kDead!
        {
            Tier2TranspositionTable cold_tt;
            std::atomic<uint32_t> q_cold{0};
            const auto cold_res = run_case(cold_tt, 8U, s_visits, l_visits, {root_ea, reply_ec}, q_cold);
            ASSERT_TRUE(cold_res.has_value());
            EXPECT_EQ(q_cold.load(), 3U);
            EXPECT_TRUE(cold_res->candidates[0].settled);
            EXPECT_TRUE(cold_res->candidates[0].refuted);
            EXPECT_EQ(cold_res->candidates[0].status, LifeStatus::kDead);
            EXPECT_EQ(cold_res->candidates[0].max_reached_plies, 1U);
            ASSERT_EQ(cold_res->candidates[0].principal_line.size(), 2U);
            EXPECT_EQ(cold_res->candidates[0].principal_line[0].move, root_ea);
            EXPECT_EQ(cold_res->candidates[0].principal_line[1].move, reply_ec);

            std::atomic<uint32_t> q_warm{0};
            const auto warm_res = run_case(warm_tt, 8U, s_visits, l_visits, {root_ea, reply_ec}, q_warm);
            ASSERT_TRUE(warm_res.has_value());
            EXPECT_EQ(warm_res->tt_hits, 0U);
            EXPECT_EQ(q_warm.load(), 3U);
            EXPECT_TRUE(warm_res->candidates[0].settled);
            EXPECT_TRUE(warm_res->candidates[0].refuted);
            EXPECT_EQ(warm_res->candidates[0].status, LifeStatus::kDead);
            EXPECT_EQ(warm_res->candidates[0].max_reached_plies, 1U);
            ASSERT_EQ(warm_res->candidates[0].principal_line.size(), 2U);
            EXPECT_EQ(warm_res->candidates[0].principal_line[0].move, root_ea);
            EXPECT_EQ(warm_res->candidates[0].principal_line[1].move, reply_ec);

            // 3) Repeat on warm_tt now that ec has been verified: reuses TT cleanly with 0 queries!
            std::atomic<uint32_t> q_hit{0};
            const auto hit_res = run_case(warm_tt, 8U, s_visits, l_visits, {root_ea, reply_ec}, q_hit);
            ASSERT_TRUE(hit_res.has_value());
            EXPECT_GE(hit_res->tt_hits, 1U);
            EXPECT_EQ(q_hit.load(), 0U);
            EXPECT_TRUE(hit_res->candidates[0].settled);
            EXPECT_TRUE(hit_res->candidates[0].refuted);
            EXPECT_EQ(hit_res->candidates[0].status, LifeStatus::kDead);
            EXPECT_EQ(hit_res->candidates[0].max_reached_plies, 1U);
        }
    }
}

TEST(SubtreeAndShortCircuitTest, T81K2K3K8K11S7AndTTCacheGuards) {
    auto make_board = [](std::initializer_list<Coord> bs, std::initializer_list<Coord> ws) {
        BoardState b;
        for (const Coord c : bs) b.black_stones.set(c);
        for (const Coord c : ws) b.white_stones.set(c);
        return b;
    };

    // 1. TT safety: probe_qualitative_enabled change & upper-bound-only / base_from_caller_input guards.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.target_coord = Coord{0, 1};
        p.initial_board = make_board({Coord{0, 1}, Coord{1, 0}, Coord{1, 1}},
                                     {Coord{0, 2}, Coord{1, 2}, Coord{2, 0}, Coord{2, 1}, Coord{2, 2}});
        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());
        auto framed_a = FrameTsumegoProblem(p, *ctx, FramingConfig{});
        ASSERT_TRUE(framed_a.has_value());
        auto framed_b = *framed_a;
        for (FramedProbe& fp : framed_b.probes) {
            if (fp.variant == ProbeVariant::kStrict) {
                fp.komi.probe_qualitative_enabled = false;
            }
        }
        const Tier2TTKey k_a = ComputeTier2TTKey(
            p, ctx->survival_tracker, *framed_a, ProbeVariant::kStrict, 1ULL,
            200U, 64U, SolverConfig{}, 2U, 1U, KataGoOverrideSettings{});
        const Tier2TTKey k_b = ComputeTier2TTKey(
            p, ctx->survival_tracker, framed_b, ProbeVariant::kStrict, 1ULL,
            200U, 64U, SolverConfig{}, 2U, 1U, KataGoOverrideSettings{});
        EXPECT_NE(k_a.probe_qualitative_enabled, k_b.probe_qualitative_enabled);
        EXPECT_NE(k_a.tt_hash, k_b.tt_hash);

        Tier2TranspositionTable tt;
        Tier2TTEntry ub_entry;
        ub_entry.is_upper_bound_only = true;
        ub_entry.upper_bound_status = LifeStatus::kSeki;
        ub_entry.settled = false;
        ub_entry.refuted = true;
        ub_entry.status = LifeStatus::kUnknown;
        ub_entry.searched_remaining_plies = 2U;
        ub_entry.searched_max_replies_per_ply = 2U;
        ub_entry.strict_from_caller_input = true;
        ub_entry.lenient_from_caller_input = true;
        tt.store(k_a, ub_entry);

        Tier2TTLookupConstraint c_strict;
        c_strict.allow_upper_bound = false;
        c_strict.supplied_strict_sufficient = false;
        c_strict.supplied_lenient_sufficient = false;
        EXPECT_FALSE(tt.lookup(k_a, 2U, 2U, {}, c_strict).has_value());

        Tier2TTLookupConstraint c_caller_ub;
        c_caller_ub.allow_upper_bound = true;
        c_caller_ub.supplied_strict_sufficient = true;
        c_caller_ub.supplied_lenient_sufficient = true;
        EXPECT_TRUE(tt.lookup(k_a, 2U, 2U, {}, c_caller_ub).has_value());

        // Exact entry overwrites upper-bound entry and allows non-ub lookup.
        Tier2TTEntry exact_entry;
        exact_entry.is_upper_bound_only = false;
        exact_entry.settled = true;
        exact_entry.status = LifeStatus::kDead;
        exact_entry.searched_remaining_plies = 2U;
        exact_entry.searched_max_replies_per_ply = 2U;
        exact_entry.strict_from_caller_input = false;
        exact_entry.lenient_from_caller_input = false;
        tt.store(k_a, exact_entry);
        const auto hit = tt.lookup(k_a, 2U, 2U, {}, c_strict);
        ASSERT_TRUE(hit.has_value());
        EXPECT_TRUE(hit->settled);
        EXPECT_EQ(hit->status, LifeStatus::kDead);
    }

    // 2. K2 / K3: komi-clamped disabled probe, no_results, and artificial PV reply stay kInsufficientEvidence.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.target_coord = Coord{0, 1};
        p.initial_board = make_board({Coord{0, 1}, Coord{1, 0}, Coord{1, 1}},
                                     {Coord{0, 2}, Coord{1, 2}, Coord{2, 0}, Coord{2, 1}, Coord{2, 2}});
        p.budget.total_query_budget = 10U;
        p.budget.max_tier2_queries = 6U;
        p.budget.min_candidate_visits = 64U;
        p.budget.tier2_max_plies = 2U;

        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(p, *ctx, FramingConfig{});
        ASSERT_TRUE(framed.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
        ASSERT_FALSE(art_mask.empty());
        const MoveOrPass art_mv{FirstPointIndex(art_mask)};
        const MoveOrPass root_da = MoveOrPass::from_coord(Coord{0, 3});

        auto run_tier2_ev = [&](ProbeSampleEvidence s_ev, ProbeSampleEvidence l_ev, bool no_results) {
            auto tracker = *QueryBudgetTracker::create(p.budget);
            EXPECT_TRUE(tracker.enumerate_root_candidates(
                ctx->history.history, framed->roi.roi_mask, art_mask).has_value());
            EXPECT_TRUE(tracker.bind_framing(*framed).has_value());

            boost::asio::io_context io;
            MockKataGoClient client([no_results](const KataGoQuery&, std::stop_token)
                                        -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr;
                kr.no_results = no_results;
                kr.root_visits = no_results ? 0U : 200U;
                if (!no_results) {
                    std::array<float, kBoardIntersections> own{};
                    own.fill(0.9f);
                    kr.root_ownership_defender = own;
                }
                co_return kr;
            });
            Tier2CandidateInput inp;
            inp.root_candidate = root_da;
            inp.strict_evidence = std::move(s_ev);
            inp.lenient_evidence = std::move(l_ev);
            std::array<Tier2CandidateInput, 1> batch{std::move(inp)};
            Tier2VerificationOptions opts;
            opts.max_replies_per_ply = 2U;
            opts.min_reply_visits = 1U;
            std::stop_source ss;
            return RunCoro(
                io, RunTier2SubtreeVerification(p, *ctx, *framed, tracker, client, batch, opts, ss.get_token()));
        };

        std::array<float, kBoardIntersections> own_pos{};
        own_pos.fill(0.9f);
        ProbeSampleEvidence s_art;
        s_art.probe = ProbeVariant::kStrict;
        s_art.visits = 200U;
        s_art.ownership_defender = own_pos;
        s_art.target_ownership_mean = 0.9;
        s_art.pv = {root_da, art_mv}; // artificial PV continuation!
        ProbeSampleEvidence l_art = s_art;
        l_art.probe = ProbeVariant::kLenient;

        const auto res_art = run_tier2_ev(s_art, l_art, false);
        ASSERT_TRUE(res_art.has_value());
        ASSERT_EQ(res_art->candidates.size(), 1U);
        EXPECT_FALSE(res_art->candidates[0].settled);
        EXPECT_EQ(res_art->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res_art->candidates[0].branch_stop_reason, Tier2BranchStopReason::kInsufficientEvidence);
        // K8: reached_plies matches line.size() - 1 (0 if empty)
        ASSERT_EQ(res_art->tier2_branches.size(), 1U);
        const std::size_t expected_plies =
            res_art->tier2_branches[0].line.empty()
                ? 0U
                : (res_art->tier2_branches[0].line.size() - 1U);
        EXPECT_EQ(res_art->tier2_branches[0].reached_plies, expected_plies);

        // K2: no_results at Tier-2 leaf stays kInsufficientEvidence (never settled).
        ProbeSampleEvidence s_empty;
        s_empty.probe = ProbeVariant::kStrict;
        s_empty.visits = 0U;
        ProbeSampleEvidence l_empty = s_empty;
        l_empty.probe = ProbeVariant::kLenient;
        const auto res_nr = run_tier2_ev(s_empty, l_empty, true);
        ASSERT_TRUE(res_nr.has_value());
        ASSERT_EQ(res_nr->candidates.size(), 1U);
        EXPECT_FALSE(res_nr->candidates[0].settled);
        EXPECT_EQ(res_nr->candidates[0].status, LifeStatus::kUnknown);
        EXPECT_EQ(res_nr->candidates[0].branch_stop_reason, Tier2BranchStopReason::kInsufficientEvidence);

        // K3: ClassifyCandidateStatus under kKeepOriginalChain rejects artificial PV as unresolved
        // when the move is NOT already settled by an unframed 1-ply rule proof.
        TsumegoProblem p_nonproof = p;
        p_nonproof.initial_board = make_board(
            {Coord{0, 1}, Coord{0, 2}, Coord{1, 1}, Coord{1, 2}, Coord{0, 4}},
            {Coord{0, 5}, Coord{1, 4}, Coord{1, 5}, Coord{2, 0}, Coord{2, 1}, Coord{2, 2}, Coord{2, 3}, Coord{2, 4}});
        const auto ctx_np = AnalyzeProblemF1(p_nonproof);
        ASSERT_TRUE(ctx_np.has_value());
        StatusClassificationInput sc_in;
        sc_in.problem = &p_nonproof;
        sc_in.ctx = &(*ctx_np);
        sc_in.resolved_polarity = ProblemPolarity::kLive;
        sc_in.candidate_move = MoveOrPass::from_coord(Coord{0, 3});
        sc_in.strict_evidence = s_art;
        sc_in.strict_evidence.pv = {MoveOrPass::from_coord(Coord{0, 3}), art_mv};
        sc_in.lenient_evidence = l_art;
        sc_in.lenient_evidence.pv = {MoveOrPass::from_coord(Coord{0, 3}), art_mv};
        sc_in.tier2_settled = true;
        sc_in.critical_replies_verified = true;
        const StatusClassificationResult sc_res = ClassifyCandidateStatus(sc_in);
        EXPECT_EQ(sc_res.status, LifeStatus::kUnknown);
        EXPECT_EQ(sc_res.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_EQ(sc_res.witness_mask_source, WitnessMaskSource::kOriginalTargetStones);
    }

    // 3. K11: kLiveInZone empty witness fallback confirms ONLY death, never alive.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.survival_semantics = SurvivalSemantics::kLiveInZone;
        BitMask361 tz;
        tz.set(Coord{0, 0});
        tz.set(Coord{0, 1});
        tz.set(Coord{1, 0});
        tz.set(Coord{1, 1});
        p.target_zone = tz;
        p.initial_board = make_board({Coord{0, 1}, Coord{1, 0}, Coord{1, 1}},
                                     {Coord{0, 2}, Coord{1, 2}, Coord{2, 0}, Coord{2, 1}, Coord{2, 2}});
        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());
        std::array<float, kBoardIntersections> own_pos{};
        own_pos.fill(0.9f);
        const auto ev = EvaluateTargetOwnership(*ctx, MoveOrPass::from_coord(Coord{0, 0}), own_pos);
        // When no stone survives in zone, EvaluateTargetOwnership marks kTargetZoneDeathFallback
        // (and non-empty zone witness marks kLiveInZoneSingleStepWitness).
        EXPECT_TRUE(ev.source == WitnessMaskSource::kLiveInZoneSingleStepWitness ||
                    ev.source == WitnessMaskSource::kTargetZoneDeathFallback ||
                    ev.source == WitnessMaskSource::kEmpty);
    }

    // 4. S7 / K8: Cold vs Warm TT produces identical outcomes on kFindSatisfyingMove;
    //    no settled non-refuting branch is misclassified as kRefuted.
    {
        TsumegoProblem p;
        p.to_play = Color::kBlack;
        p.polarity = ProblemPolarity::kLive;
        p.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;
        p.acceptable_statuses = ToStatusBit(LifeStatus::kUnconditionalAlive);
        p.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        p.target_coord = Coord{0, 1};
        p.initial_board = make_board({Coord{0, 1}, Coord{1, 0}, Coord{1, 1}},
                                     {Coord{0, 2}, Coord{1, 2}, Coord{2, 0}, Coord{2, 1}, Coord{2, 2}});
        p.budget.total_query_budget = 12U;
        p.budget.max_tier2_queries = 8U;
        p.budget.min_candidate_visits = 64U;
        p.budget.tier2_max_plies = 1U;
        const auto ctx = AnalyzeProblemF1(p);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(p, *ctx, FramingConfig{});
        ASSERT_TRUE(framed.has_value());
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
        const MoveOrPass root_da = MoveOrPass::from_coord(Coord{0, 3});

        auto run_with_tt = [&](Tier2TranspositionTable& tt) {
            auto tracker = *QueryBudgetTracker::create(p.budget);
            EXPECT_TRUE(tracker.enumerate_root_candidates(
                ctx->history.history, framed->roi.roi_mask, art_mask).has_value());
            EXPECT_TRUE(tracker.bind_framing(*framed).has_value());
            boost::asio::io_context io;
            MockKataGoClient client([](const KataGoQuery&, std::stop_token)
                                        -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                KataGoResult kr;
                kr.root_visits = 200U;
                std::array<float, kBoardIntersections> own{};
                own.fill(0.95f);
                kr.root_ownership_defender = own;
                co_return kr;
            });
            std::array<float, kBoardIntersections> own{};
            own.fill(0.95f);
            ProbeSampleEvidence s_ev;
            s_ev.probe = ProbeVariant::kStrict;
            s_ev.visits = 200U;
            s_ev.ownership_defender = own;
            s_ev.target_ownership_mean = 0.95;
            s_ev.pv = {root_da};
            ProbeSampleEvidence l_ev = s_ev;
            l_ev.probe = ProbeVariant::kLenient;
            Tier2CandidateInput inp;
            inp.root_candidate = root_da;
            inp.strict_evidence = s_ev;
            inp.lenient_evidence = l_ev;
            std::array<Tier2CandidateInput, 1> batch{inp};
            Tier2VerificationOptions opts;
            opts.max_replies_per_ply = 2U;
            opts.min_reply_visits = 1U;
            std::stop_source ss;
            return RunCoro(
                io, RunTier2SubtreeVerification(p, *ctx, *framed, tracker, client, batch, opts, ss.get_token(), &tt));
        };

        Tier2TranspositionTable cold_tt;
        const auto r1 = run_with_tt(cold_tt);
        ASSERT_TRUE(r1.has_value());
        const auto r2 = run_with_tt(cold_tt);
        ASSERT_TRUE(r2.has_value());
        ASSERT_EQ(r1->candidates.size(), 1U);
        ASSERT_EQ(r2->candidates.size(), 1U);
        EXPECT_EQ(r1->candidates[0].status, r2->candidates[0].status);
        EXPECT_EQ(r1->candidates[0].settled, r2->candidates[0].settled);
        EXPECT_EQ(r1->candidates[0].refuted, r2->candidates[0].refuted);
        EXPECT_EQ(r1->candidates[0].branch_stop_reason, r2->candidates[0].branch_stop_reason);
        EXPECT_EQ(r1->candidates[0].is_upper_bound_only, r2->candidates[0].is_upper_bound_only);
        EXPECT_EQ(r1->candidates[0].upper_bound_status, r2->candidates[0].upper_bound_status);
        EXPECT_GE(r2->tt_hits, 1U);
        EXPECT_EQ(r1->tier2_branches[0].reached_plies,
                  r1->tier2_branches[0].line.empty() ? 0U : (r1->tier2_branches[0].line.size() - 1U));
    }
}

// R1-2 (P0-2 / TT): Exhaustive cold vs warm equivalence across mutated PV (artificial, repeat_occupied,
// PSK-banned), single-sided low visits, required equal probe, caller/engine source switches, and witness mask domain.
TEST(SubtreeAndShortCircuitTest, T81R2WarmTTColdEquivalenceAcrossPvVisitsEqualSourceAndWitness) {
    // Part A: All 5 cases from independent review audit.cpp + equal/source checks on ea corner.
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb]"
            "AW[da][db][dc][dd][cd][bd][ad])");
        const MoveOrPass root_ea = SgfMove("ea");

        TsumegoProblem prob;
        prob.initial_board = board;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("bb");
        prob.budget.tier2_max_plies = 2U;
        prob.budget.min_candidate_visits = 30U;

        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        const auto art = ExtractArtificialProbeMoves(*framed);
        ASSERT_FALSE(art.empty());
        const MoveOrPass artificial{FirstPointIndex(art)};

        auto make_ev = [&](QueryBudgetTracker& tr,
                           ProbeVariant pv,
                           uint32_t visits,
                           float own_val,
                           std::vector<MoveOrPass> pv_seq) {
            const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                               ? QueryBudgetStage::kRootEqualProbe
                                               : QueryBudgetStage::kRootBaseProbes;
            auto r = tr.try_reserve(stage, 0U);
            EXPECT_TRUE(r.has_value());
            EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
            EXPECT_TRUE(tr.mark_completed(r->id).has_value());
            ProbeSampleEvidence ev;
            ev.probe = pv;
            ev.visits = visits;
            ev.requested_max_visits = 400U;
            ev.ownership_defender = UniformOwnership(own_val);
            ev.target_ownership_mean = static_cast<double>(own_val);
            ev.pv = std::move(pv_seq);
            ev.reservation_id = r->id;
            return ev;
        };

        auto run_case = [&](Tier2TranspositionTable& tt,
                            std::optional<ProbeSampleEvidence> (*build_s)(QueryBudgetTracker&),
                            bool drop_s,
                            bool drop_l,
                            bool ko_mode,
                            bool drop_eq,
                            std::vector<MoveOrPass> pv_seq,
                            std::vector<MoveOrPass> eq_pv_seq,
                            bool return_no_results,
                            bool omit_caller_base,
                            std::atomic<uint32_t>& q_count) {
            (void)build_s;
            auto tr = *QueryBudgetTracker::create(prob.budget);
            EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            EXPECT_TRUE(tr.bind_framing(*framed).has_value());

            Tier2CandidateInput inp;
            inp.root_candidate = root_ea;
            inp.needs_verification = true;
            if (!omit_caller_base) {
                inp.strict_evidence = make_ev(
                    tr, ProbeVariant::kStrict, drop_s ? 1U : 400U, ko_mode ? -0.85F : +0.85F, pv_seq);
                inp.lenient_evidence = make_ev(
                    tr, ProbeVariant::kLenient, drop_l ? 1U : 400U, +0.85F, pv_seq);
                if (ko_mode) {
                    EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
                    inp.equal_evidence = make_ev(
                        tr, ProbeVariant::kEqual, drop_eq ? 1U : 400U, +0.85F, eq_pv_seq);
                }
            }

            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                        -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                q_count.fetch_add(1U, std::memory_order_relaxed);
                KataGoResult r;
                if (return_no_results) {
                    r.no_results = true;
                    co_return r;
                }
                r.root_visits = 400U;
                r.root_ownership_defender = UniformOwnership(+0.85F);
                co_return r;
            });

            Tier2VerificationOptions opts;
            opts.solver_config = framing_cfg;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            auto res = RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
            EXPECT_TRUE(tr.verify_invariants().has_value());
            return res;
        };

        // 1. All 5 audit.cpp cases: artificial, repeat_occupied, low_strict, low_lenient, unchanged.
        const char* names[] = {"artificial", "repeat_occupied", "low_strict", "low_lenient", "unchanged"};
        for (int i = 0; i < 5; ++i) {
            SCOPED_TRACE(names[i]);
            Tier2TranspositionTable cold, warm;
            std::atomic<uint32_t> q{0};
            auto seed = run_case(warm, nullptr, false, false, false, false, {root_ea}, {}, false, false, q);
            ASSERT_TRUE(seed.has_value());
            ASSERT_EQ(seed->candidates[0].status, LifeStatus::kUnconditionalAlive);

            std::vector<MoveOrPass> line{root_ea};
            if (i == 0) line.push_back(artificial);
            if (i == 1) line.push_back(root_ea);
            const bool drop_s = (i == 2);
            const bool drop_l = (i == 3);
            const bool no_res = (i == 2 || i == 3);

            q = 0;
            auto c = run_case(cold, nullptr, drop_s, drop_l, false, false, line, {}, no_res, false, q);
            q = 0;
            auto w = run_case(warm, nullptr, drop_s, drop_l, false, false, line, {}, no_res, false, q);
            ASSERT_TRUE(c.has_value() && w.has_value());
            EXPECT_EQ(c->candidates[0].settled, i == 4);
            EXPECT_EQ(w->candidates[0].settled, c->candidates[0].settled);
            EXPECT_EQ(w->candidates[0].status, c->candidates[0].status);
            if (i < 4) {
                EXPECT_EQ(w->tt_hits, 0U);
            } else {
                EXPECT_GE(w->tt_hits, 1U);
                EXPECT_EQ(q.load(), 0U);
            }
        }

        // 2. Source-switch controls: caller->engine AND engine->caller must NOT reuse cached conclusion.
        {
            Tier2TranspositionTable warm_caller, warm_engine;
            std::atomic<uint32_t> q{0};
            auto s1 = run_case(warm_caller, nullptr, false, false, false, false, {root_ea}, {}, false, false, q);
            ASSERT_TRUE(s1.has_value());
            q = 0;
            auto c_to_e = run_case(warm_caller, nullptr, false, false, false, false, {root_ea}, {}, true, true, q);
            ASSERT_TRUE(c_to_e.has_value());
            EXPECT_EQ(warm_caller.hits(), 0U);
            EXPECT_FALSE(c_to_e->candidates[0].settled);

            q = 0;
            auto s2 = run_case(warm_engine, nullptr, false, false, false, false, {root_ea}, {}, false, true, q);
            ASSERT_TRUE(s2.has_value());
            ASSERT_TRUE(s2->candidates[0].settled);
            q = 0;
            auto e_to_c = run_case(warm_engine, nullptr, false, false, false, false, {root_ea}, {}, false, false, q);
            ASSERT_TRUE(e_to_c.has_value());
            EXPECT_EQ(e_to_c->tt_hits, 0U);
        }

        // 3. Required equal probe: low equal visits & artificial equal PV must miss and match cold.
        {
            Tier2TranspositionTable cold, warm;
            std::atomic<uint32_t> q{0};
            auto seed = run_case(warm, nullptr, false, false, true, false, {root_ea}, {root_ea}, false, false, q);
            ASSERT_TRUE(seed.has_value());
            ASSERT_EQ(seed->candidates[0].status, LifeStatus::kDefenderFavorableKo);

            // Low equal visits with no_results
            q = 0;
            auto c_low = run_case(cold, nullptr, false, false, true, true, {root_ea}, {root_ea}, true, false, q);
            q = 0;
            auto w_low = run_case(warm, nullptr, false, false, true, true, {root_ea}, {root_ea}, true, false, q);
            ASSERT_TRUE(c_low.has_value() && w_low.has_value());
            EXPECT_FALSE(c_low->candidates[0].settled);
            EXPECT_FALSE(w_low->candidates[0].settled);
            EXPECT_EQ(w_low->tt_hits, 0U);

            // Artificial equal PV
            q = 0;
            auto c_art = run_case(cold, nullptr, false, false, true, false, {root_ea}, {root_ea, artificial}, false, false, q);
            q = 0;
            auto w_art = run_case(warm, nullptr, false, false, true, false, {root_ea}, {root_ea, artificial}, false, false, q);
            ASSERT_TRUE(c_art.has_value() && w_art.has_value());
            EXPECT_FALSE(c_art->candidates[0].settled);
            EXPECT_FALSE(w_art->candidates[0].settled);
            EXPECT_EQ(w_art->tt_hits, 0U);

            // Unchanged equal hits cleanly with 0 queries.
            q = 0;
            auto w_same = run_case(warm, nullptr, false, false, true, false, {root_ea}, {root_ea}, false, false, q);
            ASSERT_TRUE(w_same.has_value());
            EXPECT_TRUE(w_same->candidates[0].settled);
            EXPECT_GE(w_same->tt_hits, 1U);
            EXPECT_EQ(q.load(), 0U);
        }
    }

    // Part B: Direct Tier2TT witness mask domain mismatch must miss (no cross-domain reuse).
    {
        Tier2TranspositionTable tt;
        Tier2TTKey key;
        key.tt_hash = 0xCAFEBABEULL;
        Tier2TTEntry entry;
        entry.settled = true;
        entry.status = LifeStatus::kDead;
        entry.is_exact_terminal = true;
        entry.strict_from_caller_input = true;
        entry.lenient_from_caller_input = true;
        entry.strict_witness_source = WitnessMaskSource::kTargetZoneDeathFallback;
        entry.lenient_witness_source = WitnessMaskSource::kTargetZoneDeathFallback;
        entry.strict_witness_mask.set(Coord{0, 0});
        entry.lenient_witness_mask.set(Coord{0, 0});
        tt.store(key, entry);

        Tier2TTLookupConstraint c_mismatch;
        c_mismatch.supplied_strict_sufficient = true;
        c_mismatch.supplied_lenient_sufficient = true;
        c_mismatch.supplied_strict_witness_source = WitnessMaskSource::kLiveInZoneNodeWitness;
        c_mismatch.supplied_lenient_witness_source = WitnessMaskSource::kLiveInZoneNodeWitness;
        c_mismatch.supplied_strict_witness_mask.set(Coord{0, 0});
        c_mismatch.supplied_lenient_witness_mask.set(Coord{0, 0});
        EXPECT_FALSE(tt.lookup(key, 1U, 1U, {}, c_mismatch).has_value());

        Tier2TTLookupConstraint c_match = c_mismatch;
        c_match.supplied_strict_witness_source = WitnessMaskSource::kTargetZoneDeathFallback;
        c_match.supplied_lenient_witness_source = WitnessMaskSource::kTargetZoneDeathFallback;
        EXPECT_TRUE(tt.lookup(key, 1U, 1U, {}, c_match).has_value());
    }
}

// R2-P0-1 (T8.1 R3): Complete 15-pair partial-base warm TT matrix, repeat hit after coverage,
// pass equal PV, pure PSK-banned equal PV, non-ko isolation, and fail-closed lookup unit checks.
TEST(SubtreeAndShortCircuitTest, T81R3PartialBaseEqualPvWarmTTMatrixPskPassAndNonKoIsolation) {
    auto expect_outcomes_equal = [](const Tier2CandidateOutcome& lhs,
                                    const Tier2CandidateOutcome& rhs,
                                    const std::string& label) {
        EXPECT_EQ(lhs.status, rhs.status) << label;
        EXPECT_EQ(lhs.settled, rhs.settled) << label;
        EXPECT_EQ(lhs.evidence_level, rhs.evidence_level) << label;
        EXPECT_EQ(lhs.branch_stop_reason, rhs.branch_stop_reason) << label;
        EXPECT_EQ(lhs.principal_line, rhs.principal_line) << label;
    };

    // Part 1-3: 15-pair matrix (1/400, 400/1, 400/400 x ec/ec_zero/artificial/occupied/unchanged),
    // repeat hit after ec coverage, and pass equal PV (miss before verified, hit once verified).
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb]"
            "AW[da][db][dc][dd][cd][bd][ad])");
        const MoveOrPass root_ea = SgfMove("ea");
        const MoveOrPass reply_ec = SgfMove("ec");

        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        TsumegoProblem base_prob;
        base_prob.initial_board = board;
        base_prob.to_play = Color::kBlack;
        base_prob.polarity = ProblemPolarity::kLive;
        base_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        base_prob.target_coord = SgfCoord("bb");
        base_prob.budget.tier2_max_plies = 2U;
        base_prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(base_prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(base_prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        const float strict_komi =
            static_cast<float>(framed->probe(ProbeVariant::kStrict).komi.clamped_komi);
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
        ASSERT_FALSE(art_mask.empty());
        const MoveOrPass artificial{FirstPointIndex(art_mask)};

        auto run_case = [&](Tier2TranspositionTable& tt,
                            uint32_t max_tier2_queries,
                            uint32_t strict_visits,
                            uint32_t lenient_visits,
                            std::vector<MoveOrPass> equal_pv,
                            std::optional<MoveOrPass> dead_reply_trigger,
                            std::atomic<uint32_t>& q_count) {
            TsumegoProblem prob = base_prob;
            prob.budget.max_tier2_queries = max_tier2_queries;

            auto tr_res = QueryBudgetTracker::create(prob.budget);
            EXPECT_TRUE(tr_res.has_value());
            QueryBudgetTracker tr = std::move(*tr_res);
            EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            EXPECT_TRUE(tr.bind_framing(*framed).has_value());

            auto make_ev = [&](ProbeVariant pv,
                               uint32_t visits,
                               float val,
                               std::vector<MoveOrPass> pv_seq) {
                const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                                   ? QueryBudgetStage::kRootEqualProbe
                                                   : QueryBudgetStage::kRootBaseProbes;
                auto r = tr.try_reserve(stage, 0U);
                EXPECT_TRUE(r.has_value());
                EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
                EXPECT_TRUE(tr.mark_completed(r->id).has_value());
                ProbeSampleEvidence ev;
                ev.probe = pv;
                ev.visits = visits;
                ev.requested_max_visits = 400U;
                ev.ownership_defender = UniformOwnership(val);
                ev.target_ownership_mean = static_cast<double>(val);
                ev.pv = std::move(pv_seq);
                ev.reservation_id = r->id;
                return ev;
            };

            Tier2CandidateInput inp;
            inp.root_candidate = root_ea;
            inp.needs_verification = true;
            inp.strict_evidence = make_ev(ProbeVariant::kStrict, strict_visits, -0.85F, {root_ea});
            inp.lenient_evidence = make_ev(ProbeVariant::kLenient, lenient_visits, +0.85F, {root_ea});
            EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
            inp.equal_evidence = make_ev(ProbeVariant::kEqual, 400U, +0.85F, std::move(equal_pv));

            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                       -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                q_count.fetch_add(1U, std::memory_order_relaxed);
                const std::vector<MoveOrPass> branch = BranchMovesRelativeToRoot(prob, q);
                KataGoResult r;
                r.root_visits = 800U;
                if (dead_reply_trigger.has_value() && branch.size() == 2U &&
                    branch[0] == root_ea && branch[1] == *dead_reply_trigger) {
                    r.root_ownership_defender = UniformOwnership(-0.85F);
                } else if (q.calibrated_komi == strict_komi) {
                    r.root_ownership_defender = UniformOwnership(-0.85F);
                } else {
                    r.root_ownership_defender = UniformOwnership(+0.85F);
                }
                co_return r;
            });

            Tier2VerificationOptions opts;
            opts.solver_config = framing_cfg;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            auto res = RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
            EXPECT_TRUE(tr.verify_invariants().has_value());
            return res;
        };

        const char* names[] = {"ec", "ec_zero", "artificial", "occupied", "unchanged"};
        for (int side = 0; side < 3; ++side) {
            const uint32_t sv = (side == 0) ? 1U : 400U;
            const uint32_t lv = (side == 1) ? 1U : 400U;
            for (int v = 0; v < 5; ++v) {
                const std::string label =
                    std::to_string(sv) + "/" + std::to_string(lv) + " " + names[v];
                Tier2TranspositionTable warm, cold;
                std::atomic<uint32_t> q{0};
                const auto seed = run_case(warm, 8U, sv, lv, {root_ea}, reply_ec, q);
                ASSERT_TRUE(seed.has_value()) << label;
                ASSERT_EQ(seed->candidates.at(0).status, LifeStatus::kDefenderFavorableKo) << label;

                std::vector<MoveOrPass> pv{root_ea};
                if (v <= 1) pv.push_back(reply_ec);
                if (v == 2) pv.push_back(artificial);
                if (v == 3) pv.push_back(root_ea);
                const uint32_t budget = (v == 1) ? 0U : 8U;

                q = 0U;
                const auto c = run_case(cold, budget, sv, lv, pv, reply_ec, q);
                const uint32_t q_cold = q.load();
                q = 0U;
                const auto w = run_case(warm, budget, sv, lv, pv, reply_ec, q);
                const uint32_t q_warm = q.load();
                ASSERT_TRUE(c.has_value() && w.has_value()) << label;

                expect_outcomes_equal(c->candidates[0], w->candidates[0], label);
                EXPECT_EQ(q_warm, (v == 4) ? 0U : q_cold) << label;
                if (v == 4) {
                    EXPECT_GE(w->tt_hits, 1U) << label;
                } else {
                    EXPECT_EQ(w->tt_hits, 0U) << label;
                }

                // Already-covered reply repeat hit check after `ec` (budget 8) verified kDead.
                if (v == 0) {
                    q = 0U;
                    const auto repeat = run_case(warm, 8U, sv, lv, pv, reply_ec, q);
                    ASSERT_TRUE(repeat.has_value()) << label << " repeat";
                    EXPECT_EQ(q.load(), 0U) << label << " repeat";
                    EXPECT_GE(repeat->tt_hits, 1U) << label << " repeat";
                    expect_outcomes_equal(c->candidates[0], repeat->candidates[0], label + " repeat");
                }
            }

            // `pass` equal PV check under both partial-base directions (1/400, 400/1).
            if (side < 2) {
                const std::string label = std::to_string(sv) + "/" + std::to_string(lv) + " pass";
                Tier2TranspositionTable warm, cold;
                std::atomic<uint32_t> q{0};
                const auto seed = run_case(warm, 8U, sv, lv, {root_ea}, MoveOrPass::pass(), q);
                ASSERT_TRUE(seed.has_value()) << label;
                ASSERT_EQ(seed->candidates.at(0).status, LifeStatus::kDefenderFavorableKo) << label;

                const std::vector<MoveOrPass> pass_pv{root_ea, MoveOrPass::pass()};
                q = 0U;
                const auto c = run_case(cold, 8U, sv, lv, pass_pv, MoveOrPass::pass(), q);
                const uint32_t q_cold = q.load();
                q = 0U;
                const auto w = run_case(warm, 8U, sv, lv, pass_pv, MoveOrPass::pass(), q);
                const uint32_t q_warm = q.load();
                ASSERT_TRUE(c.has_value() && w.has_value()) << label;
                EXPECT_EQ(q_cold, 3U) << label;
                EXPECT_EQ(q_warm, 3U) << label;
                EXPECT_EQ(w->tt_hits, 0U) << label;
                EXPECT_EQ(c->candidates[0].status, LifeStatus::kDead) << label;
                EXPECT_EQ(c->candidates[0].principal_line.size(), 2U) << label;
                EXPECT_EQ(c->candidates[0].principal_line[1].move, MoveOrPass::pass()) << label;
                expect_outcomes_equal(c->candidates[0], w->candidates[0], label);

                // Repeat pass PV hits warm TT with 0 queries!
                q = 0U;
                const auto hit = run_case(warm, 8U, sv, lv, pass_pv, MoveOrPass::pass(), q);
                ASSERT_TRUE(hit.has_value()) << label << " hit";
                EXPECT_EQ(q.load(), 0U) << label << " hit";
                EXPECT_GE(hit->tt_hits, 1U) << label << " hit";
                expect_outcomes_equal(c->candidates[0], hit->candidates[0], label + " hit");
            }
        }
    }

    // Part 4: Pure PSK-banned equal PV under partial base (1/400 and 400/1).
    {
        BoardState base_board;
        for (const Coord c : {Coord{1, 0}, Coord{2, 2}}) {
            base_board.black_stones.set(c);
        }
        for (const Coord c : {Coord{0, 0}, Coord{0, 3}, Coord{0, 4}, Coord{1, 1}, Coord{1, 2},
                              Coord{1, 4}, Coord{2, 4}, Coord{3, 4}, Coord{4, 0}, Coord{4, 1},
                              Coord{4, 2}, Coord{4, 3}, Coord{4, 4}}) {
            base_board.white_stones.set(c);
        }
        SyncPositionHash(base_board);

        const std::vector<ColoredMove> pre_moves{
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{0, 2})},
            ColoredMove{.color = Color::kWhite, .move = MoveOrPass::pass()},
        };
        auto h_init = BoardHistory::from_game_replay(base_board, pre_moves);
        ASSERT_TRUE(h_init.has_value());

        const MoveOrPass root_ba = MoveOrPass::from_coord(Coord{0, 1});
        const MoveOrPass psk_aa = MoveOrPass::from_coord(Coord{0, 0});

        // Prove pure PSK legality distinction after root_ba.
        BoardHistory h_after_root = *h_init;
        ASSERT_TRUE(h_after_root.play(ColoredMove{.color = Color::kBlack, .move = root_ba}).has_value());
        ASSERT_FALSE(h_after_root.board().simple_ko_point.has_value());
        ASSERT_TRUE(PlayMove(h_after_root.board(), Color::kWhite, psk_aa).has_value());
        ASSERT_FALSE(h_after_root.is_legal(psk_aa));

        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        TsumegoProblem psk_prob;
        psk_prob.history_origin = HistoryOrigin::kGameHistory;
        psk_prob.history_base_board = base_board;
        psk_prob.pre_moves = pre_moves;
        psk_prob.initial_board = h_init->board();
        psk_prob.to_play = Color::kBlack;
        psk_prob.polarity = ProblemPolarity::kLive;
        psk_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        psk_prob.target_coord = Coord{2, 2};
        psk_prob.budget.tier2_max_plies = 2U;
        psk_prob.budget.min_candidate_visits = 30U;

        const auto ctx = AnalyzeProblemF1(psk_prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(psk_prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;
        const BitMask361 clean_roi = SanitizeMask(framed->roi.roi_mask);
        const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
        ASSERT_TRUE(clean_roi.test(psk_aa.to_coord()));
        ASSERT_FALSE(art_mask.test(psk_aa.to_coord()));

        const float strict_komi =
            static_cast<float>(framed->probe(ProbeVariant::kStrict).komi.clamped_komi);

        auto run_psk = [&](Tier2TranspositionTable& tt,
                           uint32_t sv,
                           uint32_t lv,
                           std::vector<MoveOrPass> equal_pv,
                           std::atomic<uint32_t>& q_count) {
            TsumegoProblem prob = psk_prob;
            prob.budget.max_tier2_queries = 8U;
            auto tr = *QueryBudgetTracker::create(prob.budget);
            EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            EXPECT_TRUE(tr.bind_framing(*framed).has_value());
            auto make_ev = [&](ProbeVariant pv, uint32_t visits, float val, std::vector<MoveOrPass> pv_seq) {
                const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                                   ? QueryBudgetStage::kRootEqualProbe
                                                   : QueryBudgetStage::kRootBaseProbes;
                auto r = tr.try_reserve(stage, 0U);
                EXPECT_TRUE(r.has_value());
                EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
                EXPECT_TRUE(tr.mark_completed(r->id).has_value());
                ProbeSampleEvidence ev;
                ev.probe = pv;
                ev.visits = visits;
                ev.requested_max_visits = 400U;
                ev.ownership_defender = UniformOwnership(val);
                ev.target_ownership_mean = static_cast<double>(val);
                ev.pv = std::move(pv_seq);
                ev.reservation_id = r->id;
                return ev;
            };
            Tier2CandidateInput inp;
            inp.root_candidate = root_ba;
            inp.needs_verification = true;
            inp.strict_evidence = make_ev(ProbeVariant::kStrict, sv, -0.85F, {root_ba});
            inp.lenient_evidence = make_ev(ProbeVariant::kLenient, lv, +0.85F, {root_ba});
            EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
            inp.equal_evidence = make_ev(ProbeVariant::kEqual, 400U, +0.85F, std::move(equal_pv));

            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery& q, std::stop_token)
                                       -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                q_count.fetch_add(1U, std::memory_order_relaxed);
                KataGoResult r;
                r.root_visits = 800U;
                r.root_ownership_defender =
                    UniformOwnership((q.calibrated_komi == strict_komi) ? -0.85F : +0.85F);
                co_return r;
            });
            Tier2VerificationOptions opts;
            opts.solver_config = framing_cfg;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            return RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        };

        for (const bool low_strict : {true, false}) {
            const uint32_t sv = low_strict ? 1U : 400U;
            const uint32_t lv = low_strict ? 400U : 1U;
            Tier2TranspositionTable warm, cold;
            std::atomic<uint32_t> q{0};
            const auto seed = run_psk(warm, sv, lv, {root_ba}, q);
            ASSERT_TRUE(seed.has_value());
            ASSERT_EQ(seed->candidates[0].status, LifeStatus::kDefenderFavorableKo)
                << "reason=" << seed->candidates[0].unresolved_reason
                << " stop=" << static_cast<int>(seed->candidates[0].branch_stop_reason)
                << " q=" << q.load();

            q = 0U;
            const auto c = run_psk(cold, sv, lv, {root_ba, psk_aa}, q);
            const uint32_t q_cold = q.load();
            q = 0U;
            const auto w = run_psk(warm, sv, lv, {root_ba, psk_aa}, q);
            const uint32_t q_warm = q.load();
            ASSERT_TRUE(c.has_value() && w.has_value());
            EXPECT_EQ(w->tt_hits, 0U);
            EXPECT_EQ(q_warm, q_cold);
            EXPECT_EQ(c->candidates[0].status, LifeStatus::kUnknown);
            EXPECT_EQ(c->candidates[0].evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_EQ(c->candidates[0].branch_stop_reason, Tier2BranchStopReason::kInsufficientEvidence);
            EXPECT_EQ(c->candidates[0].unresolved_reason, "pv_depends_on_artificial_or_external_move");
            expect_outcomes_equal(c->candidates[0], w->candidates[0], "psk");
        }
    }

    // Part 5: Non-ko isolation — irrelevant caller equal evidence does NOT pollute non-ko TT hits.
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb]"
            "AW[da][db][dc][dd][cd][bd][ad])");
        const MoveOrPass root_ea = SgfMove("ea");
        const MoveOrPass reply_ec = SgfMove("ec");
        SolverConfig framing_cfg;
        framing_cfg.ko_swing_alpha = 1.0;
        framing_cfg.closed_roi_margin = 3U;

        TsumegoProblem prob;
        prob.initial_board = board;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        prob.target_coord = SgfCoord("bb");
        prob.budget.tier2_max_plies = 2U;
        prob.budget.min_candidate_visits = 30U;
        prob.budget.max_tier2_queries = 8U;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        FramingConfig fcfg = MakeFramingConfig(framing_cfg);
        fcfg.sente_dame_enabled = false;
        const auto framed = FrameTsumegoProblem(prob, *ctx, fcfg);
        ASSERT_TRUE(framed.has_value());
        const MoveOrPass artificial{FirstPointIndex(ExtractArtificialProbeMoves(*framed))};

        auto run_non_ko = [&](Tier2TranspositionTable& tt,
                              std::optional<std::vector<MoveOrPass>> equal_pv,
                              std::atomic<uint32_t>& q_count) {
            auto tr = *QueryBudgetTracker::create(prob.budget);
            EXPECT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
            EXPECT_TRUE(tr.bind_framing(*framed).has_value());
            auto make_ev = [&](ProbeVariant pv, float val, std::vector<MoveOrPass> pv_seq) {
                const QueryBudgetStage stage = (pv == ProbeVariant::kEqual)
                                                   ? QueryBudgetStage::kRootEqualProbe
                                                   : QueryBudgetStage::kRootBaseProbes;
                auto r = tr.try_reserve(stage, 0U);
                EXPECT_TRUE(r.has_value());
                EXPECT_TRUE(tr.mark_dispatched(r->id).has_value());
                EXPECT_TRUE(tr.mark_completed(r->id).has_value());
                ProbeSampleEvidence ev;
                ev.probe = pv;
                ev.visits = 400U;
                ev.requested_max_visits = 400U;
                ev.ownership_defender = UniformOwnership(val);
                ev.target_ownership_mean = static_cast<double>(val);
                ev.pv = std::move(pv_seq);
                ev.reservation_id = r->id;
                return ev;
            };
            Tier2CandidateInput inp;
            inp.root_candidate = root_ea;
            inp.needs_verification = true;
            inp.strict_evidence = make_ev(ProbeVariant::kStrict, +0.85F, {root_ea});
            inp.lenient_evidence = make_ev(ProbeVariant::kLenient, +0.85F, {root_ea});
            if (equal_pv.has_value()) {
                EXPECT_TRUE(tr.mark_ko_flip_observed(inp.strict_evidence->reservation_id).has_value());
                inp.equal_evidence = make_ev(ProbeVariant::kEqual, +0.10F, std::move(*equal_pv));
            }
            boost::asio::io_context io;
            MockKataGoClient client([&](const KataGoQuery&, std::stop_token)
                                       -> boost::asio::awaitable<Expected<KataGoResult, EngineError>> {
                q_count.fetch_add(1U, std::memory_order_relaxed);
                co_return KataGoResult{};
            });
            Tier2VerificationOptions opts;
            opts.solver_config = framing_cfg;
            opts.max_replies_per_ply = 1U;
            std::stop_source ss;
            return RunCoro(
                io,
                RunTier2SubtreeVerification(
                    prob, *ctx, *framed, tr, client, std::span{&inp, 1U}, opts, ss.get_token(), &tt));
        };

        Tier2TranspositionTable warm, cold;
        std::atomic<uint32_t> q{0};
        const auto seed = run_non_ko(warm, std::nullopt, q);
        ASSERT_TRUE(seed.has_value());
        ASSERT_EQ(q.load(), 0U);
        ASSERT_EQ(seed->candidates[0].status, LifeStatus::kUnconditionalAlive);

        for (const std::vector<MoveOrPass>& eq_pv :
             {std::vector<MoveOrPass>{root_ea, artificial},
              std::vector<MoveOrPass>{root_ea, reply_ec}}) {
            q = 0U;
            const auto c = run_non_ko(cold, eq_pv, q);
            q = 0U;
            const auto w = run_non_ko(warm, eq_pv, q);
            ASSERT_TRUE(c.has_value() && w.has_value());
            EXPECT_EQ(q.load(), 0U);
            EXPECT_GE(w->tt_hits, 1U);
            expect_outcomes_equal(c->candidates[0], w->candidates[0], "non_ko_irrelevant_equal");
        }
    }

    // Part 6: Direct Tier2TranspositionTable::lookup() fail-closed assertions.
    {
        Tier2TranspositionTable tt;
        Tier2TTKey key;
        key.tt_hash = 0xDEADBEEFULL;
        Tier2TTEntry entry;
        entry.settled = true;
        entry.status = LifeStatus::kDefenderFavorableKo;
        entry.is_exact_terminal = true;
        entry.ko_flip_observed = true;
        entry.equal_ownership_mean = 0.85;
        entry.strict_from_caller_input = false;
        entry.lenient_from_caller_input = true;
        entry.equal_from_caller_input = true;
        tt.store(key, entry);

        Tier2TTLookupConstraint base_c;
        base_c.supplied_strict_sufficient = false;
        base_c.supplied_lenient_sufficient = true;
        base_c.supplied_equal_sufficient = true;
        base_c.supplied_equal_mean = 0.85;

        // kLegalInRoi with nullopt reply must fail closed (miss).
        Tier2TTLookupConstraint c_missing_reply = base_c;
        c_missing_reply.supplied_equal_pv_kind = Tier2CallerPvKind::kLegalInRoi;
        c_missing_reply.supplied_equal_pv_reply = std::nullopt;
        EXPECT_FALSE(tt.lookup(key, 1U, 1U, {}, c_missing_reply).has_value());

        // kExternalOrArtificial misses without simple ko point, hits with simple ko point.
        Tier2TTLookupConstraint c_art = base_c;
        c_art.supplied_equal_pv_kind = Tier2CallerPvKind::kExternalOrArtificial;
        c_art.node_has_simple_ko_point = false;
        EXPECT_FALSE(tt.lookup(key, 1U, 1U, {}, c_art).has_value());
        c_art.node_has_simple_ko_point = true;
        EXPECT_TRUE(tt.lookup(key, 1U, 1U, {}, c_art).has_value());
    }
}

} // namespace
