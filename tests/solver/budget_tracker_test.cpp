#include <algorithm>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/tsumego_framer.hpp"
#include "solver/budget_tracker.hpp"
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

MoveEvalSummary MakeEvalSummary(
    MoveOrPass mv,
    LifeStatus status,
    EvidenceLevel evidence = EvidenceLevel::kEngineEstimated,
    bool satisfies = false) {
    MoveEvalSummary s;
    s.move = mv;
    s.status = status;
    s.evidence_level = evidence;
    s.satisfies_target = satisfies;
    return s;
}

MoveEvalSummary MakeUnresolvedSummary(MoveOrPass mv) {
    MoveEvalSummary s;
    s.move = mv;
    s.status = LifeStatus::kUnknown;
    s.evidence_level = EvidenceLevel::kUnresolved;
    s.satisfies_target = false;
    return s;
}

TEST(BudgetTrackerTest, ConfigValidationAndHighDanPresetWriteSameTotalField) {
    const QueryBudgetConfig def_cfg;
    EXPECT_EQ(def_cfg.total_query_budget, 32U);
    EXPECT_EQ(def_cfg.max_focus_queries, 4U);
    EXPECT_EQ(def_cfg.max_tier2_queries, 20U);
    EXPECT_EQ(def_cfg.max_fallback_queries, 18U);
    EXPECT_TRUE(ValidateQueryBudgetConfig(def_cfg).has_value());

    const QueryBudgetConfig high_dan = MakeHighDanBudgetConfig(def_cfg);
    EXPECT_EQ(high_dan.total_query_budget, 64U);
    EXPECT_EQ(high_dan.max_focus_queries, def_cfg.max_focus_queries);
    EXPECT_EQ(high_dan.max_tier2_queries, def_cfg.max_tier2_queries);
    EXPECT_EQ(high_dan.max_fallback_queries, def_cfg.max_fallback_queries);
    EXPECT_TRUE(QueryBudgetTracker::create(high_dan).has_value());

    // Boundary checks aligned strictly with frozen schema / manifest bounds
    QueryBudgetConfig bad_total_zero = def_cfg;
    bad_total_zero.total_query_budget = 0U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_total_zero).has_value());

    QueryBudgetConfig ok_total_one = def_cfg;
    ok_total_one.total_query_budget = 1U;
    EXPECT_TRUE(QueryBudgetTracker::create(ok_total_one).has_value());

    QueryBudgetConfig ok_total_max = def_cfg;
    ok_total_max.total_query_budget = 64U;
    ok_total_max.max_tier2_queries = 64U;
    EXPECT_TRUE(QueryBudgetTracker::create(ok_total_max).has_value());

    QueryBudgetConfig bad_total_over = ok_total_max;
    bad_total_over.total_query_budget = 65U;
    const auto over_total_err = QueryBudgetTracker::create(bad_total_over);
    ASSERT_FALSE(over_total_err.has_value());
    EXPECT_EQ(over_total_err.error().code, BudgetTrackerErrorCode::kInvalidConfig);

    for (const uint32_t edge_stage_cap : {0U, 64U}) {
        QueryBudgetConfig stage_ok = def_cfg;
        stage_ok.max_focus_queries = edge_stage_cap;
        stage_ok.max_tier2_queries = edge_stage_cap;
        stage_ok.max_fallback_queries = edge_stage_cap;
        EXPECT_TRUE(QueryBudgetTracker::create(stage_ok).has_value());
    }
    {
        QueryBudgetConfig bad_focus = def_cfg;
        bad_focus.max_focus_queries = 65U;
        EXPECT_FALSE(QueryBudgetTracker::create(bad_focus).has_value());

        QueryBudgetConfig bad_tier2 = def_cfg;
        bad_tier2.max_tier2_queries = 65U;
        EXPECT_FALSE(QueryBudgetTracker::create(bad_tier2).has_value());

        QueryBudgetConfig bad_fallback = def_cfg;
        bad_fallback.max_fallback_queries = 65U;
        EXPECT_FALSE(QueryBudgetTracker::create(bad_fallback).has_value());
    }

    QueryBudgetConfig bad_visits_low = def_cfg;
    bad_visits_low.min_candidate_visits = 0U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_visits_low).has_value());

    for (const uint32_t edge_visits : {1U, 100000U}) {
        QueryBudgetConfig visits_ok = def_cfg;
        visits_ok.min_candidate_visits = edge_visits;
        EXPECT_TRUE(QueryBudgetTracker::create(visits_ok).has_value());
    }
    QueryBudgetConfig bad_visits_high = def_cfg;
    bad_visits_high.min_candidate_visits = 100001U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_visits_high).has_value());

    for (const uint32_t edge_plies : {0U, 256U}) {
        QueryBudgetConfig plies_ok = def_cfg;
        plies_ok.tier2_max_plies = edge_plies;
        EXPECT_TRUE(QueryBudgetTracker::create(plies_ok).has_value());
    }
    QueryBudgetConfig bad_plies_high = def_cfg;
    bad_plies_high.tier2_max_plies = 257U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_plies_high).has_value());

    QueryBudgetConfig bad_timeout_low = def_cfg;
    bad_timeout_low.timeout_ms = 0U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_timeout_low).has_value());

    for (const uint32_t edge_timeout : {1U, 3600000U}) {
        QueryBudgetConfig timeout_ok = def_cfg;
        timeout_ok.timeout_ms = edge_timeout;
        EXPECT_TRUE(QueryBudgetTracker::create(timeout_ok).has_value());
    }
    QueryBudgetConfig bad_timeout_high = def_cfg;
    bad_timeout_high.timeout_ms = 3600001U;
    EXPECT_FALSE(QueryBudgetTracker::create(bad_timeout_high).has_value());
}

TEST(BudgetTrackerTest, CrossStageBorrowingBlockedDispatchedCancelNoRefundAndSingleCandidateThreeProbeShortage) {
    // 1. Cross-stage borrowing is strictly forbidden:
    //    default: total=32, focus=4, tier2=20, fallback=18
    auto tracker_res = QueryBudgetTracker::create(QueryBudgetConfig{});
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    // kRootEqualProbe requires ko_flip_observed() precondition
    const auto eq_pre = tracker.try_reserve(QueryBudgetStage::kRootEqualProbe);
    ASSERT_FALSE(eq_pre.has_value());
    EXPECT_EQ(eq_pre.error().code, BudgetTrackerErrorCode::kPreconditionNotMet);

    // Reserve both base root probes (max 2) and block a 3rd base probe
    const auto r1 = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes);
    const auto r2 = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes);
    ASSERT_TRUE(r1.has_value());
    ASSERT_TRUE(r2.has_value());
    EXPECT_TRUE(tracker.mark_dispatched(r1->id).has_value());
    EXPECT_TRUE(tracker.mark_dispatched(r2->id).has_value());
    const auto r3_err = tracker.try_reserve(QueryBudgetStage::kRootBaseProbes);
    ASSERT_FALSE(r3_err.has_value());
    EXPECT_EQ(r3_err.error().code, BudgetTrackerErrorCode::kStageQuotaExhausted);

    // Observe ko flip -> kRootEqualProbe allows at most 1
    ASSERT_TRUE(tracker.mark_ko_flip_observed().has_value());
    const auto eq1 = tracker.try_reserve(QueryBudgetStage::kRootEqualProbe);
    ASSERT_TRUE(eq1.has_value());
    EXPECT_TRUE(tracker.mark_dispatched(eq1->id).has_value());
    const auto eq2_err = tracker.try_reserve(QueryBudgetStage::kRootEqualProbe);
    ASSERT_FALSE(eq2_err.has_value());
    EXPECT_EQ(eq2_err.error().code, BudgetTrackerErrorCode::kStageQuotaExhausted);

    // Exhaust kFocusAndRefill (cap = 4); total used is 2 + 1 + 4 = 7 << 32, yet 5th must fail
    for (uint32_t i = 0; i < 4U; ++i) {
        const auto fr = tracker.try_reserve(QueryBudgetStage::kFocusAndRefill);
        ASSERT_TRUE(fr.has_value());
        EXPECT_TRUE(tracker.mark_dispatched(fr->id).has_value());
        EXPECT_TRUE(tracker.mark_completed(fr->id).has_value());
    }
    EXPECT_EQ(tracker.used_total(), 7U);
    EXPECT_EQ(tracker.remaining_total(), 25U);
    const auto f5_err = tracker.try_reserve(QueryBudgetStage::kFocusAndRefill);
    ASSERT_FALSE(f5_err.has_value());
    EXPECT_EQ(f5_err.error().code, BudgetTrackerErrorCode::kStageQuotaExhausted);

    // Dispatched cancel MUST NOT refund; release_undispatched MUST fail on dispatched/cancelled
    const auto t1 = tracker.try_reserve(QueryBudgetStage::kTier2);
    ASSERT_TRUE(t1.has_value());
    EXPECT_TRUE(tracker.mark_dispatched(t1->id).has_value());
    EXPECT_TRUE(tracker.mark_cancelled(t1->id).has_value());
    EXPECT_EQ(tracker.stage_used(QueryBudgetStage::kTier2), 1U);
    EXPECT_EQ(tracker.used_total(), 8U);
    const auto bad_refund = tracker.release_undispatched(t1->id);
    ASSERT_FALSE(bad_refund.has_value());
    EXPECT_EQ(bad_refund.error().code, BudgetTrackerErrorCode::kAlreadyDispatched);

    // Release BEFORE dispatch refunds cleanly once, and cannot be released twice
    const auto t_un = tracker.try_reserve(QueryBudgetStage::kTier2);
    ASSERT_TRUE(t_un.has_value());
    EXPECT_EQ(tracker.used_total(), 9U);
    EXPECT_TRUE(tracker.release_undispatched(t_un->id).has_value());
    EXPECT_EQ(tracker.used_total(), 8U);
    EXPECT_EQ(tracker.stage_used(QueryBudgetStage::kTier2), 1U);
    EXPECT_FALSE(tracker.release_undispatched(t_un->id).has_value());

    // Remaining tier2=19, total=24 -> exhaust tier2 cap (20) while total is still < 32
    for (uint32_t i = 1; i < 20U; ++i) {
        const auto tr = tracker.try_reserve(QueryBudgetStage::kTier2);
        ASSERT_TRUE(tr.has_value());
        EXPECT_TRUE(tracker.mark_dispatched(tr->id).has_value());
    }
    EXPECT_EQ(tracker.stage_used(QueryBudgetStage::kTier2), 20U);
    EXPECT_EQ(tracker.used_total(), 27U);
    EXPECT_EQ(tracker.remaining_total(), 5U);
    const auto t21_err = tracker.try_reserve(QueryBudgetStage::kTier2);
    ASSERT_FALSE(t21_err.has_value());
    EXPECT_EQ(t21_err.error().code, BudgetTrackerErrorCode::kStageQuotaExhausted);

    // Fallback can use only remaining 5 of total=32 (even though fallback stage cap is 18)
    for (uint32_t i = 0; i < 5U; ++i) {
        const auto fb = tracker.try_reserve(QueryBudgetStage::kFallbackSweep);
        ASSERT_TRUE(fb.has_value());
        EXPECT_TRUE(tracker.mark_dispatched(fb->id).has_value());
    }
    EXPECT_EQ(tracker.used_total(), 32U);
    EXPECT_EQ(tracker.remaining_total(), 0U);
    const auto fb6_err = tracker.try_reserve(QueryBudgetStage::kFallbackSweep);
    ASSERT_FALSE(fb6_err.has_value());
    EXPECT_EQ(fb6_err.error().code, BudgetTrackerErrorCode::kTotalQuotaExhausted);
    EXPECT_TRUE(tracker.verify_invariants().has_value());

    // 2. Timeout enforcement on reservation
    const auto timed_out = tracker.try_reserve(QueryBudgetStage::kFallbackSweep, 5000U);
    ASSERT_FALSE(timed_out.has_value());
    EXPECT_EQ(timed_out.error().code, BudgetTrackerErrorCode::kTimeoutExceeded);

    // 3. L1 Regression: Single candidate needs 3 probes, remaining total budget == 2
    //    strict + lenient consume the 2 units; ko flip occurs -> equal fails total quota -> candidate unresolved,
    //    other ROI candidates stay unchecked, and sum never exceeds total_query_budget.
    QueryBudgetConfig tight_cfg;
    tight_cfg.total_query_budget = 2U;
    tight_cfg.max_focus_queries = 4U;
    tight_cfg.max_tier2_queries = 4U;
    tight_cfg.max_fallback_queries = 4U;
    auto tight_res = QueryBudgetTracker::create(tight_cfg);
    ASSERT_TRUE(tight_res.has_value());
    QueryBudgetTracker tight = std::move(*tight_res);

    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");
    const auto hist = BoardHistory::from_setup(corner, Color::kBlack);
    ASSERT_TRUE(hist.has_value());
    BitMask361 corner_roi;
    for (uint8_t r = 0; r < 4U; ++r) {
        for (uint8_t c = 0; c < 4U; ++c) {
            corner_roi.set(Coord{r, c});
        }
    }
    ASSERT_TRUE(tight.enumerate_root_candidates(*hist, corner_roi).has_value());
    EXPECT_TRUE(tight.entered_move_selection());

    const auto p_strict = tight.try_reserve(QueryBudgetStage::kRootBaseProbes);
    const auto p_lenient = tight.try_reserve(QueryBudgetStage::kRootBaseProbes);
    ASSERT_TRUE(p_strict.has_value());
    ASSERT_TRUE(p_lenient.has_value());
    EXPECT_TRUE(tight.mark_dispatched(p_strict->id).has_value());
    EXPECT_TRUE(tight.mark_dispatched(p_lenient->id).has_value());
    ASSERT_TRUE(tight.mark_ko_flip_observed().has_value());

    const auto p_equal = tight.try_reserve(QueryBudgetStage::kRootEqualProbe);
    ASSERT_FALSE(p_equal.has_value());
    EXPECT_EQ(p_equal.error().code, BudgetTrackerErrorCode::kTotalQuotaExhausted);

    const MoveOrPass cand_da = SgfMove("da");
    ASSERT_TRUE(tight.is_legal_root_move(cand_da));
    EXPECT_TRUE(tight.mark_unresolved(MakeUnresolvedSummary(cand_da), CandidateEvalOrigin::kFramedProbe).has_value());
    tight.finalize_unchecked_reasons(StopReason::kBudgetExhausted);

    EXPECT_EQ(tight.used_total(), 2U);
    EXPECT_EQ(tight.evaluated_candidates().size(), 0U);
    ASSERT_EQ(tight.unresolved_candidates().size(), 1U);
    EXPECT_EQ(tight.unresolved_candidates()[0].move, cand_da);
    EXPECT_FALSE(tight.all_candidates_evaluated());
    EXPECT_GT(tight.unchecked_candidates().size(), 1U);
    EXPECT_TRUE(tight.verify_invariants().has_value());

    const BudgetUsageStats stats = tight.export_budget_stats(42U);
    EXPECT_EQ(stats.root_probe_queries, 2U);
    EXPECT_EQ(stats.focus_and_refill_queries, 0U);
    EXPECT_EQ(stats.tier2_queries, 0U);
    EXPECT_EQ(stats.fallback_queries, 0U);
    EXPECT_EQ(stats.total_wall_ms, 42U);
    EXPECT_EQ(stats.unchecked_candidates.size(), tight.unchecked_candidates().size());
}

TEST(BudgetTrackerTest, GlobalLegalRootSetUThreeWayPartitionAndL1EngineOmissionRegression) {
    // Part A: Verify U respects kGameHistory simple ko exclusion & includes pass, and bind_framing never shrinks U.
    {
        const BoardState ko_base = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[bb][ca]"
            "AW[ba][ab][ac][bc][cc][da][db])");
        const std::vector<ColoredMove> pre_moves = {
            ColoredMove{Color::kBlack, SgfMove("aa")},
        };
        const auto replayed = BoardHistory::from_game_replay(ko_base, pre_moves);
        ASSERT_TRUE(replayed.has_value());

        TsumegoProblem ko_prob;
        ko_prob.initial_board = replayed->board();
        ko_prob.to_play = replayed->to_play(); // White to play; simple ko ban at ba
        ko_prob.polarity = ProblemPolarity::kKill;
        ko_prob.target_coord = SgfCoord("aa");
        ko_prob.history_origin = HistoryOrigin::kGameHistory;
        ko_prob.history_base_board = ko_base;
        ko_prob.pre_moves = pre_moves;

        const auto ko_ctx = AnalyzeProblemF1(ko_prob);
        ASSERT_TRUE(ko_ctx.has_value()) << ko_ctx.error().detail.reason;
        const auto ko_framed = FrameTsumegoProblem(ko_prob, *ko_ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(ko_framed.has_value()) << ko_framed.error().detail;

        auto ko_tracker_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(ko_tracker_res.has_value());
        QueryBudgetTracker ko_tracker = std::move(*ko_tracker_res);
        ASSERT_TRUE(ko_tracker.enumerate_root_candidates(ko_ctx->history.history).has_value());
        const std::size_t u_before = ko_tracker.legal_root_moves().size();
        EXPECT_TRUE(ko_tracker.is_legal_root_move(MoveOrPass::pass()));
        EXPECT_FALSE(ko_tracker.is_legal_root_move(SgfMove("ba")));
        EXPECT_FALSE(ko_tracker.is_legal_root_move(SgfMove("aa")));
        ASSERT_TRUE(ko_tracker.bind_framing(*ko_framed).has_value());
        EXPECT_EQ(ko_tracker.legal_root_moves().size(), u_before);
    }

    // Part B: Frame 4x4 closed corner problem to verify:
    // - Framing failure leaves entered_move_selection == false && all_candidates_evaluated == false
    // - Engine only reporting A while omitting legal ROI move B and pass preserves B & pass in unchecked_candidates
    // - Artificial probe points cannot enter priority queue, best_moves, or unresolved_moves
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ab][bb]"
        "AW[ca][cb][ac][bc][cc])");

    TsumegoProblem prob;
    prob.initial_board = corner;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.target_coord = SgfCoord("ba");
    prob.history_origin = HistoryOrigin::kSetupPosition;

    const auto ctx = AnalyzeProblemF1(prob);
    ASSERT_TRUE(ctx.has_value()) << ctx.error().detail.reason;

    const FramingConfig cfg = MakeFramingConfig(SolverConfig{});
    const auto framed = FrameTsumegoProblem(prob, *ctx, cfg);
    ASSERT_TRUE(framed.has_value()) << framed.error().detail;

    auto tracker_res = QueryBudgetTracker::create(QueryBudgetConfig{});
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);

    // Before move selection (e.g. if framing failed), entered_move_selection and coverage must stay false
    EXPECT_FALSE(tracker.entered_move_selection());
    EXPECT_FALSE(tracker.all_candidates_evaluated());
    EXPECT_FALSE(tracker.mark_evaluated(
        MakeEvalSummary(MoveOrPass::pass(), LifeStatus::kUnconditionalAlive),
        CandidateEvalOrigin::kFramedProbe).has_value());

    ASSERT_TRUE(tracker.enumerate_root_candidates(ctx->history.history).has_value());
    EXPECT_TRUE(tracker.entered_move_selection());
    const std::size_t u_size_before = tracker.legal_root_moves().size();
    EXPECT_TRUE(tracker.is_legal_root_move(MoveOrPass::pass()));

    ASSERT_TRUE(tracker.bind_framing(*framed).has_value());
    EXPECT_EQ(tracker.legal_root_moves().size(), u_size_before);

    // Pick two legal ROI coordinates inside framed->roi.roi_mask (4x4 corner has `ad`, `bd`, `da`, `db`, ...)
    const MoveOrPass move_a = SgfMove("ad");
    const MoveOrPass move_b = SgfMove("bd");
    ASSERT_TRUE(framed->roi.roi_mask.test(move_a.to_coord()));
    ASSERT_TRUE(framed->roi.roi_mask.test(move_b.to_coord()));
    ASSERT_TRUE(tracker.is_legal_root_move(move_a));
    ASSERT_TRUE(tracker.is_legal_root_move(move_b));

    // L1 regression: Engine only reports move A (estimated), omitting legal ROI move B and pass
    ASSERT_TRUE(tracker.mark_evaluated(
        MakeEvalSummary(move_a, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
        CandidateEvalOrigin::kFramedProbe).has_value());

    // kFramedProbe CANNOT grant kRuleProven directly (must go through unframed F1 rule proof)
    const auto illegal_probe_proof = tracker.mark_evaluated(
        MakeEvalSummary(move_b, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
        CandidateEvalOrigin::kFramedProbe);
    ASSERT_FALSE(illegal_probe_proof.has_value());
    EXPECT_EQ(illegal_probe_proof.error().code, BudgetTrackerErrorCode::kInvalidEvidenceForOrigin);

    // Move B and pass must remain in unchecked_candidates; all_candidates_evaluated must be false
    tracker.finalize_unchecked_reasons(StopReason::kSearchConverged);
    const std::vector<MoveOrPass> unchecked = tracker.unchecked_candidates();
    EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), move_b), unchecked.end());
    EXPECT_NE(std::find(unchecked.begin(), unchecked.end(), MoveOrPass::pass()), unchecked.end());
    EXPECT_FALSE(tracker.all_candidates_evaluated());
    EXPECT_TRUE(tracker.verify_invariants().has_value());

    // Outside-ROI unchecked moves keep kOutsideRoi reason, while inside-ROI B & pass keep kNotSelectedInSearch
    const MoveOrPass outer_move = SgfMove("jj");
    ASSERT_FALSE(framed->roi.roi_mask.test(outer_move.to_coord()));
    const auto entries = tracker.unchecked_entries();
    auto find_reason = [&](MoveOrPass target) -> UncheckedReason {
        for (const auto& e : entries) {
            if (e.move == target) {
                return e.reason;
            }
        }
        ADD_FAILURE() << "Missing unchecked entry for move index " << target.index;
        return UncheckedReason::kInitialUnchecked;
    };
    EXPECT_EQ(find_reason(outer_move), UncheckedReason::kOutsideRoi);
    EXPECT_EQ(find_reason(move_b), UncheckedReason::kNotSelectedInSearch);
    EXPECT_EQ(find_reason(MoveOrPass::pass()), UncheckedReason::kNotSelectedInSearch);

    // Framed probe cannot evaluate outside-ROI move even though it is in U
    const auto out_err = tracker.mark_evaluated(
        MakeEvalSummary(outer_move, LifeStatus::kDead),
        CandidateEvalOrigin::kFramedProbe);
    ASSERT_FALSE(out_err.has_value());
    EXPECT_EQ(out_err.error().code, BudgetTrackerErrorCode::kOutsideRoiForProbe);

    // Artificial probe moves (ko threat slot / sente dame / iron wall) MUST be rejected from queues, best_moves, unresolved_moves
    const FramedProbe& strict_p = framed->probe(ProbeVariant::kStrict);
    ASSERT_FALSE(strict_p.ko_bank.slots.empty());
    const std::vector<MoveOrPass> artificial_samples = {
        MoveOrPass::from_coord(strict_p.ko_bank.slots[0].trigger_move),
        MoveOrPass::from_coord(strict_p.ko_bank.slots[0].response_move),
        MoveOrPass::from_coord(strict_p.ko_bank.slots[0].ignore_cashin_move),
        MoveOrPass::from_coord(MoveOrPass{FirstPointIndex(strict_p.iron_wall_footprint)}.to_coord()),
    };
    for (const MoveOrPass art_mv : artificial_samples) {
        const auto enq_art = tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, art_mv);
        ASSERT_FALSE(enq_art.has_value());
        EXPECT_EQ(enq_art.error().code, BudgetTrackerErrorCode::kArtificialProbeMove);

        const auto prior_art = tracker.record_base_probe_prior(art_mv, ProbeVariant::kStrict, 0.5);
        ASSERT_FALSE(prior_art.has_value());
        EXPECT_EQ(prior_art.error().code, BudgetTrackerErrorCode::kArtificialProbeMove);

        const auto eval_art = tracker.mark_evaluated(
            MakeEvalSummary(art_mv, LifeStatus::kDead),
            CandidateEvalOrigin::kFramedProbe);
        ASSERT_FALSE(eval_art.has_value());
        EXPECT_EQ(eval_art.error().code, BudgetTrackerErrorCode::kArtificialProbeMove);
    }

    // Also test void_engine_estimates_on_engine_error preserves kRuleProven & demotes kEngineEstimated
    ASSERT_TRUE(tracker.mark_evaluated(
        MakeEvalSummary(move_b, LifeStatus::kDead, EvidenceLevel::kRuleProven),
        CandidateEvalOrigin::kOriginalBoardRuleProof).has_value());
    tracker.void_engine_estimates_on_engine_error();
    const auto best_after_err = tracker.evaluated_candidates();
    const auto unresolved_after_err = tracker.unresolved_candidates();
    ASSERT_EQ(best_after_err.size(), 1U);
    EXPECT_EQ(best_after_err[0].move, move_b);
    EXPECT_EQ(best_after_err[0].evidence_level, EvidenceLevel::kRuleProven);
    ASSERT_EQ(unresolved_after_err.size(), 1U);
    EXPECT_EQ(unresolved_after_err[0].move, move_a);
    EXPECT_TRUE(tracker.verify_invariants().has_value());

    // Standalone partition invariant verification catches duplicates, overlaps, omissions, & artificial moves
    const BitMask361 art_mask = ExtractArtificialProbeMoves(*framed);
    std::vector<MoveEvalSummary> forged_best = best_after_err;
    forged_best.push_back(MakeEvalSummary(artificial_samples[0], LifeStatus::kDead));
    const auto forged_err = VerifyCandidatePartitionInvariant(
        ctx->history.history, forged_best, unresolved_after_err, tracker.unchecked_candidates(), art_mask);
    ASSERT_FALSE(forged_err.has_value());
    EXPECT_EQ(forged_err.error().code, BudgetTrackerErrorCode::kArtificialProbeMove);

    std::vector<MoveOrPass> missing_unchecked = tracker.unchecked_candidates();
    ASSERT_FALSE(missing_unchecked.empty());
    missing_unchecked.pop_back();
    const auto missing_err = VerifyCandidatePartitionInvariant(
        ctx->history.history, best_after_err, unresolved_after_err, missing_unchecked, art_mask);
    ASSERT_FALSE(missing_err.has_value());
    EXPECT_EQ(missing_err.error().code, BudgetTrackerErrorCode::kPartitionInvariantViolated);

    // Also verify all_candidates_evaluated becomes true when every move in non-empty U is evaluated.
    BoardState tiny_u_board;
    for (uint16_t i = 0; i < kBoardIntersections - 1U; ++i) {
        tiny_u_board.black_stones.set(i);
    }
    SyncPositionHash(tiny_u_board);
    const auto tiny_hist = BoardHistory::from_setup(tiny_u_board, Color::kBlack);
    ASSERT_TRUE(tiny_hist.has_value());
    auto full_cov_res = QueryBudgetTracker::create(QueryBudgetConfig{});
    ASSERT_TRUE(full_cov_res.has_value());
    QueryBudgetTracker full_cov = std::move(*full_cov_res);
    ASSERT_TRUE(full_cov.enumerate_root_candidates(*tiny_hist).has_value());
    // Single Black chain has 1 liberty at (18,18) -> (18,18) would be self-atari suicide, so legal U == {pass}!
    ASSERT_EQ(full_cov.legal_root_moves().size(), 1U);
    ASSERT_EQ(full_cov.legal_root_moves()[0], MoveOrPass::pass());
    EXPECT_FALSE(full_cov.all_candidates_evaluated());
    ASSERT_TRUE(full_cov.mark_evaluated(
        MakeEvalSummary(MoveOrPass::pass(), LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
        CandidateEvalOrigin::kOriginalBoardRuleProof).has_value());
    EXPECT_TRUE(full_cov.all_candidates_evaluated());
    EXPECT_TRUE(full_cov.verify_invariants().has_value());
}

TEST(BudgetTrackerTest, PriorityQueueDeterministicOrderDeduplicationAndFallbackPopulation) {
    const BoardState corner = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][bb]"
        "AW[ea][eb][ec][ed][ee][ae][be][ce][de])");
    const auto hist = BoardHistory::from_setup(corner, Color::kBlack);
    ASSERT_TRUE(hist.has_value());

    BitMask361 roi;
    for (uint8_t r = 0; r < 4U; ++r) {
        for (uint8_t c = 0; c < 4U; ++c) {
            roi.set(Coord{r, c});
        }
    }

    auto tracker_res = QueryBudgetTracker::create(QueryBudgetConfig{});
    ASSERT_TRUE(tracker_res.has_value());
    QueryBudgetTracker tracker = std::move(*tracker_res);
    ASSERT_TRUE(tracker.enumerate_root_candidates(*hist, roi).has_value());

    const MoveOrPass m_aa = SgfMove("aa"); // index 0
    const MoveOrPass m_da = SgfMove("da"); // (0, 3) index 3
    const MoveOrPass m_ad = SgfMove("ad"); // (3, 0) index 57
    const MoveOrPass m_dd = SgfMove("dd"); // (3, 3) index 60
    const MoveOrPass m_pass = MoveOrPass::pass();

    // Register focus scores
    const std::vector<FocusMoveCandidate> focus_list = {
        FocusMoveCandidate{.move = m_dd, .score = 100, .features = kEyeVitalNakade},
        FocusMoveCandidate{.move = m_ad, .score = 50, .features = kTigerMouthFirstSecondLine},
        FocusMoveCandidate{.move = m_da, .score = 50, .features = kAtariOrRescueTactic},
        FocusMoveCandidate{.move = m_aa, .score = 0, .features = kFocusNone},
    };
    ASSERT_TRUE(tracker.register_focus_candidates(focus_list).has_value());

    // Record base probe priors (max across strict/lenient; pass has highest prior but focus=0)
    ASSERT_TRUE(tracker.record_base_probe_prior(m_ad, ProbeVariant::kStrict, 0.25).has_value());
    ASSERT_TRUE(tracker.record_base_probe_prior(m_ad, ProbeVariant::kLenient, 0.60).has_value());
    ASSERT_TRUE(tracker.record_base_probe_prior(m_da, ProbeVariant::kStrict, 0.60).has_value());
    ASSERT_TRUE(tracker.record_base_probe_prior(m_aa, ProbeVariant::kStrict, 0.90).has_value());
    ASSERT_TRUE(tracker.record_base_probe_prior(m_pass, ProbeVariant::kLenient, 0.95).has_value());

    // Invalid base probe / negative prior rejected
    EXPECT_FALSE(tracker.record_base_probe_prior(m_aa, ProbeVariant::kEqual, 0.5).has_value());
    EXPECT_FALSE(tracker.record_base_probe_prior(m_aa, ProbeVariant::kStrict, -0.1).has_value());
    EXPECT_FALSE(tracker.record_base_probe_prior(
        m_aa, ProbeVariant::kStrict, std::numeric_limits<double>::quiet_NaN()).has_value());

    // Enqueue in scrambled order + duplicate enqueue upgrading priority on m_pass -> only Stage/Order governs pop order
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_pass, 0).has_value());
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_aa, 0).has_value());
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_ad, 0).has_value());
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_da, 0).has_value());
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_dd, 0).has_value());
    // Duplicate same (stage, move) deduplicates without adding a second slot
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, m_dd, 0).has_value());
    // Higher explicit stage beats FocusAndRefill regardless of lower focus_score
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kRootEqualProbe, m_aa, 0).has_value());
    // Lower explicit stage loses to FocusAndRefill even with priority=255
    ASSERT_TRUE(tracker.enqueue_candidate(QueryBudgetStage::kTier2, m_da, 255).has_value());

    EXPECT_EQ(tracker.queued_count(), 7U);

    // Expected global pop order:
    // 1. kRootEqualProbe: m_aa
    // 2. kFocusAndRefill: m_dd (focus=100)
    // 3. kFocusAndRefill: m_da (focus=50, max_prior=0.60, index=3 < index=57)
    // 4. kFocusAndRefill: m_ad (focus=50, max_prior=0.60, index=57)
    // 5. kFocusAndRefill: m_pass (focus=0, max_prior=0.95)
    // 6. kFocusAndRefill: m_aa (focus=0, max_prior=0.90)
    // 7. kTier2: m_da
    const std::vector<std::pair<QueryBudgetStage, MoveOrPass>> expected_order = {
        {QueryBudgetStage::kRootEqualProbe, m_aa},
        {QueryBudgetStage::kFocusAndRefill, m_dd},
        {QueryBudgetStage::kFocusAndRefill, m_da},
        {QueryBudgetStage::kFocusAndRefill, m_ad},
        {QueryBudgetStage::kFocusAndRefill, m_pass},
        {QueryBudgetStage::kFocusAndRefill, m_aa},
        {QueryBudgetStage::kTier2, m_da},
    };
    for (const auto& [exp_stage, exp_move] : expected_order) {
        const auto peeked = tracker.peek_next();
        ASSERT_TRUE(peeked.has_value());
        EXPECT_EQ(peeked->stage, exp_stage);
        EXPECT_EQ(peeked->move, exp_move);

        const auto popped = tracker.pop_next();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->stage, exp_stage);
        EXPECT_EQ(popped->move, exp_move);
    }
    EXPECT_FALSE(tracker.pop_next().has_value());

    // Populate fallback queue: mark m_dd evaluated -> fallback queue contains remaining ROI moves + pass, excludes m_dd and outside-ROI
    ASSERT_TRUE(tracker.mark_evaluated(
        MakeEvalSummary(m_dd, LifeStatus::kDead),
        CandidateEvalOrigin::kFramedProbe).has_value());
    ASSERT_TRUE(tracker.populate_fallback_queue().has_value());
    bool saw_pass = false;
    bool saw_evaluated_dd = false;
    bool saw_outside_jj = false;
    while (const auto item = tracker.pop_next(QueryBudgetStage::kFallbackSweep)) {
        if (item->move == MoveOrPass::pass()) {
            saw_pass = true;
        }
        if (item->move == m_dd) {
            saw_evaluated_dd = true;
        }
        if (item->move == SgfMove("jj")) {
            saw_outside_jj = true;
        }
    }
    EXPECT_TRUE(saw_pass);
    EXPECT_FALSE(saw_evaluated_dd);
    EXPECT_FALSE(saw_outside_jj);
}

TEST(BudgetTrackerTest, FallbackSweepTriggerEvaluatesPerMoveAgainstTheoreticalLowestDefinedRank) {
    const MoveOrPass a = SgfMove("aa");
    const MoveOrPass b = SgfMove("ab");

    // 1. kFindBestStatus + kLive (theoretical lowest = kDead):
    //    Empty -> true; all kDead -> true; even 1 candidate kDefenderUnfavorableKo (> kDead) -> false
    const std::vector<MoveEvalSummary> empty_evals;
    const auto live_empty = ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U, empty_evals);
    ASSERT_TRUE(live_empty.has_value());
    EXPECT_TRUE(*live_empty);

    const std::vector<MoveEvalSummary> live_all_dead = {
        MakeEvalSummary(a, LifeStatus::kDead),
        MakeEvalSummary(b, LifeStatus::kDead),
    };
    const auto live_dead_res = ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U, live_all_dead);
    ASSERT_TRUE(live_dead_res.has_value());
    EXPECT_TRUE(*live_dead_res);

    const std::vector<MoveEvalSummary> live_one_ko = {
        MakeEvalSummary(a, LifeStatus::kDead),
        MakeEvalSummary(b, LifeStatus::kDefenderUnfavorableKo),
    };
    const auto live_ko_res = ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U, live_one_ko);
    ASSERT_TRUE(live_ko_res.has_value());
    EXPECT_FALSE(*live_ko_res);

    // 2. kFindBestStatus + kKill (theoretical lowest for attacker = kUnconditionalAlive):
    //    All kUnconditionalAlive -> true; 1 candidate kDefenderFavorableKo (< kUnconditionalAlive for defender -> better for attacker) -> false
    const std::vector<MoveEvalSummary> kill_all_alive = {
        MakeEvalSummary(a, LifeStatus::kUnconditionalAlive),
    };
    const auto kill_alive_res = ShouldTriggerFallbackSweep(
        ProblemPolarity::kKill, QueryObjectiveMode::kFindBestStatus, 0U, kill_all_alive);
    ASSERT_TRUE(kill_alive_res.has_value());
    EXPECT_TRUE(*kill_alive_res);

    const std::vector<MoveEvalSummary> kill_one_ko = {
        MakeEvalSummary(a, LifeStatus::kUnconditionalAlive),
        MakeEvalSummary(b, LifeStatus::kDefenderFavorableKo),
    };
    const auto kill_ko_res = ShouldTriggerFallbackSweep(
        ProblemPolarity::kKill, QueryObjectiveMode::kFindBestStatus, 0U, kill_one_ko);
    ASSERT_TRUE(kill_ko_res.has_value());
    EXPECT_FALSE(*kill_ko_res);

    // 3. kFindSatisfyingMove: triggers iff ZERO evaluated candidates satisfy acceptable_statuses
    const LifeStatusMask accept_alive_or_seki =
        ToStatusBit(LifeStatus::kUnconditionalAlive) | ToStatusBit(LifeStatus::kSeki);
    const std::vector<MoveEvalSummary> miss_target = {
        MakeEvalSummary(a, LifeStatus::kDefenderFavorableKo),
    };
    const auto sat_miss = ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindSatisfyingMove, accept_alive_or_seki, miss_target);
    ASSERT_TRUE(sat_miss.has_value());
    EXPECT_TRUE(*sat_miss);

    const std::vector<MoveEvalSummary> hit_target = {
        MakeEvalSummary(a, LifeStatus::kDefenderFavorableKo),
        MakeEvalSummary(b, LifeStatus::kSeki),
    };
    const auto sat_hit = ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindSatisfyingMove, accept_alive_or_seki, hit_target);
    ASSERT_TRUE(sat_hit.has_value());
    EXPECT_FALSE(*sat_hit);

    // Invalid polarity, acceptable_statuses, or unresolved entry in evaluated span rejected
    EXPECT_FALSE(ShouldTriggerFallbackSweep(
        ProblemPolarity::kAuto, QueryObjectiveMode::kFindBestStatus, 0U, empty_evals).has_value());
    EXPECT_FALSE(ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindSatisfyingMove, 0U, empty_evals).has_value());
    EXPECT_FALSE(ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive,
        QueryObjectiveMode::kFindSatisfyingMove,
        ToStatusBit(LifeStatus::kUnknown),
        empty_evals).has_value());
    const std::vector<MoveEvalSummary> bad_eval = {MakeUnresolvedSummary(a)};
    EXPECT_FALSE(ShouldTriggerFallbackSweep(
        ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U, bad_eval).has_value());
}

TEST(BudgetTrackerTest, ReviewRegressionsAndPositiveControls) {
    const auto hist = BoardHistory::from_setup(BoardState{}, Color::kBlack);
    ASSERT_TRUE(hist.has_value());

    const MoveOrPass mv_aa = SgfMove("aa");
    const MoveOrPass mv_ba = SgfMove("ba");
    const MoveOrPass mv_cc = SgfMove("cc");
    const MoveOrPass mv_jj = SgfMove("jj");

    BitMask361 roi_aa;
    roi_aa.set(mv_aa.to_coord());
    BitMask361 roi_aa_ba = roi_aa;
    roi_aa_ba.set(mv_ba.to_coord());
    BitMask361 art_ba;
    art_ba.set(mv_ba.to_coord());

    // P1 #2: Bidirectional (CandidateEvalOrigin, EvidenceLevel) validation + genuine rule proof control
    {
        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(*hist, roi_aa).has_value());

        // Outside-ROI engine estimate MUST NOT sneak in via kOriginalBoardRuleProof
        const auto spoofed = tr.mark_evaluated(
            MakeEvalSummary(mv_jj, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
            CandidateEvalOrigin::kOriginalBoardRuleProof);
        ASSERT_FALSE(spoofed.has_value());
        EXPECT_EQ(spoofed.error().code, BudgetTrackerErrorCode::kInvalidEvidenceForOrigin);
        EXPECT_TRUE(tr.evaluated_candidates().empty());
        const auto fb_still_true = tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U);
        ASSERT_TRUE(fb_still_true.has_value());
        EXPECT_TRUE(*fb_still_true);

        // Positive control: genuine unframed kRuleProven via kOriginalBoardRuleProof succeeds
        const auto real_proof = tr.mark_evaluated(
            MakeEvalSummary(mv_aa, LifeStatus::kUnconditionalAlive, EvidenceLevel::kRuleProven),
            CandidateEvalOrigin::kOriginalBoardRuleProof);
        ASSERT_TRUE(real_proof.has_value());
        EXPECT_EQ(tr.evaluated_candidates().size(), 1U);
        EXPECT_TRUE(tr.verify_invariants().has_value());
        const auto fb_false = tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U);
        ASSERT_TRUE(fb_false.has_value());
        EXPECT_FALSE(*fb_false);
    }

    // P1 #3: Reject bind_roi_and_artificial_mask before enumerate_root_candidates; preserve post-enum artificial filter
    {
        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);

        const auto pre_bind = tr.bind_roi_and_artificial_mask(roi_aa, art_ba);
        ASSERT_FALSE(pre_bind.has_value());
        EXPECT_EQ(pre_bind.error().code, BudgetTrackerErrorCode::kMoveSelectionNotEntered);

        ASSERT_TRUE(tr.enumerate_root_candidates(*hist).has_value());
        ASSERT_TRUE(tr.bind_roi_and_artificial_mask(roi_aa, art_ba).has_value());

        // ba is legal on the unframed board so it stays in U, but is blocked from queues / probe eval / fallback
        EXPECT_TRUE(tr.is_legal_root_move(mv_ba));
        ASSERT_TRUE(tr.populate_fallback_queue().has_value());
        while (const auto q = tr.pop_next(QueryBudgetStage::kFallbackSweep)) {
            EXPECT_NE(q->move, mv_ba);
        }
        const auto enq_art = tr.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, mv_ba);
        ASSERT_FALSE(enq_art.has_value());
        EXPECT_EQ(enq_art.error().code, BudgetTrackerErrorCode::kArtificialProbeMove);
        EXPECT_TRUE(tr.verify_invariants().has_value());
    }

    // P2 #4: Undispatched cancel must use release_undispatched (refunds quota); mark_cancelled requires kDispatched
    {
        QueryBudgetConfig one_cfg;
        one_cfg.total_query_budget = 1U;
        auto tr_res = QueryBudgetTracker::create(one_cfg);
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);

        const auto r1 = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(r1.has_value());

        // Calling mark_cancelled on undispatched kReserved must be rejected without burning quota
        const auto bad_cancel = tr.mark_cancelled(r1->id);
        ASSERT_FALSE(bad_cancel.has_value());
        EXPECT_EQ(bad_cancel.error().code, BudgetTrackerErrorCode::kInvalidReservation);
        EXPECT_EQ(tr.used_total(), 1U);

        // Releasing before dispatch refunds both stage and global quota cleanly
        ASSERT_TRUE(tr.release_undispatched(r1->id).has_value());
        EXPECT_EQ(tr.used_total(), 0U);
        EXPECT_EQ(tr.export_budget_stats().root_probe_queries, 0U);

        // Replacement reservation succeeds, dispatches, cancels cleanly, and stays billed
        const auto r2 = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(r2.has_value());
        ASSERT_TRUE(tr.mark_dispatched(r2->id).has_value());
        ASSERT_TRUE(tr.mark_cancelled(r2->id).has_value());
        EXPECT_EQ(tr.used_total(), 1U);
        EXPECT_EQ(tr.export_budget_stats().root_probe_queries, 1U);
        const auto r3 = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_FALSE(r3.has_value());
        EXPECT_EQ(r3.error().code, BudgetTrackerErrorCode::kTotalQuotaExhausted);
    }

    // P2 #5: Rebinding ROI expands {aa} -> {aa, ba} clears stale kOutsideRoi on ba so real stop reason is recorded
    {
        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(*hist).has_value());

        ASSERT_TRUE(tr.bind_roi_and_artificial_mask(roi_aa, BitMask361{}).has_value());
        ASSERT_TRUE(tr.bind_roi_and_artificial_mask(roi_aa_ba, BitMask361{}).has_value());

        tr.finalize_unchecked_reasons(StopReason::kBudgetExhausted);
        const auto entries = tr.unchecked_entries();
        auto find_reason = [&](MoveOrPass mv) -> UncheckedReason {
            for (const auto& e : entries) {
                if (e.move == mv) {
                    return e.reason;
                }
            }
            ADD_FAILURE() << "Missing unchecked entry";
            return UncheckedReason::kInitialUnchecked;
        };
        EXPECT_EQ(find_reason(mv_aa), UncheckedReason::kBudgetExhausted);
        EXPECT_EQ(find_reason(mv_ba), UncheckedReason::kBudgetExhausted);
        EXPECT_EQ(find_reason(mv_cc), UncheckedReason::kOutsideRoi);
    }

    // P1 (New #1): Before ROI binding, kFramedProbe estimates must be rejected (even for outside-ROI jj),
    // leaving candidates unchecked and allowing subsequent bind_framing, while kOriginalBoardRuleProof works independently.
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto framed = FrameTsumegoProblem(prob, *ctx, MakeFramingConfig(SolverConfig{}));
        ASSERT_TRUE(framed.has_value()) << framed.error().detail;

        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());

        // Attempting kFramedProbe mark_evaluated before binding ROI must fail with kPreconditionNotMet
        const auto pre_roi_eval = tr.mark_evaluated(
            MakeEvalSummary(mv_jj, LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
            CandidateEvalOrigin::kFramedProbe);
        ASSERT_FALSE(pre_roi_eval.has_value());
        EXPECT_EQ(pre_roi_eval.error().code, BudgetTrackerErrorCode::kPreconditionNotMet);
        EXPECT_EQ(tr.candidate_bucket(mv_jj), CandidateBucket::kUnchecked);
        EXPECT_TRUE(tr.evaluated_candidates().empty());
        const auto fb_before = tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U);
        ASSERT_TRUE(fb_before.has_value());
        EXPECT_TRUE(*fb_before);

        // Independent unframed rule proof works without ROI bound
        const MoveOrPass mv_da = SgfMove("da");
        ASSERT_TRUE(tr.mark_evaluated(
            MakeEvalSummary(mv_da, LifeStatus::kDead, EvidenceLevel::kRuleProven),
            CandidateEvalOrigin::kOriginalBoardRuleProof).has_value());

        // Subsequent bind_framing succeeds cleanly, preserves kRuleProven, and sets jj to kOutsideRoi
        ASSERT_TRUE(tr.bind_framing(*framed).has_value());
        EXPECT_EQ(tr.evaluated_candidates().size(), 1U);
        EXPECT_EQ(tr.evaluated_candidates()[0].move, mv_da);
        EXPECT_TRUE(tr.verify_invariants().has_value());
    }

    // P1 (New #2): Rebinding a framing with different komi_alpha/komi invalidates stale kFramedProbe
    // estimates while preserving independent kOriginalBoardRuleProof results.
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        FramingConfig cfg1 = MakeFramingConfig(SolverConfig{}, 64U, 0.55);
        FramingConfig cfg2 = MakeFramingConfig(SolverConfig{}, 64U, 0.20);
        const auto framed1 = FrameTsumegoProblem(prob, *ctx, cfg1);
        const auto framed2 = FrameTsumegoProblem(prob, *ctx, cfg2);
        ASSERT_TRUE(framed1.has_value()) << framed1.error().detail;
        ASSERT_TRUE(framed2.has_value()) << framed2.error().detail;
        ASSERT_NE(framed1->probe(ProbeVariant::kStrict).komi.clamped_komi,
                  framed2->probe(ProbeVariant::kStrict).komi.clamped_komi);

        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tr.bind_framing(*framed1).has_value());

        // Record pass via kFramedProbe and da via independent kOriginalBoardRuleProof
        const MoveOrPass mv_da = SgfMove("da");
        ASSERT_TRUE(tr.mark_evaluated(
            MakeEvalSummary(MoveOrPass::pass(), LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated),
            CandidateEvalOrigin::kFramedProbe).has_value());
        ASSERT_TRUE(tr.mark_evaluated(
            MakeEvalSummary(mv_da, LifeStatus::kDead, EvidenceLevel::kRuleProven),
            CandidateEvalOrigin::kOriginalBoardRuleProof).has_value());
        EXPECT_FALSE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));

        // Positive control: rebinding the exact same framed1 is idempotent and keeps pass estimate
        ASSERT_TRUE(tr.bind_framing(*framed1).has_value());
        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kEvaluated);
        EXPECT_FALSE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));

        // Rebinding framed2 (changed komi_alpha -> changed calibrated komi) invalidates stale pass estimate
        // while keeping independent kRuleProven on da
        ASSERT_TRUE(tr.bind_framing(*framed2).has_value());
        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kUnchecked);
        EXPECT_EQ(tr.candidate_bucket(mv_da), CandidateBucket::kEvaluated);
        ASSERT_EQ(tr.evaluated_candidates().size(), 1U);
        EXPECT_EQ(tr.evaluated_candidates()[0].move, mv_da);
        EXPECT_EQ(tr.evaluated_candidates()[0].evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_TRUE(tr.verify_invariants().has_value());
        // With only kDead(kRuleProven) left, fallback sweep must trigger again
        EXPECT_TRUE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
    }

    // P1 (In-flight dispatch across framing switch): Dispatch on framing A -> switch to framing B ->
    // late completion / probe eval / prior writes from A must be rejected while A stays billed.
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        const auto framedA = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.55));
        const auto framedB = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.20));
        ASSERT_TRUE(framedA.has_value()) << framedA.error().detail;
        ASSERT_TRUE(framedB.has_value()) << framedB.error().detail;
        ASSERT_NE(framedA->probe(ProbeVariant::kStrict).komi.clamped_komi,
                  framedB->probe(ProbeVariant::kStrict).komi.clamped_komi);

        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tr.bind_framing(*framedA).has_value());
        const uint64_t genA = tr.framing_generation();

        const auto rA = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(rA.has_value());
        EXPECT_EQ(rA->framing_generation, genA);
        ASSERT_TRUE(tr.mark_dispatched(rA->id).has_value());

        // Switch from framing A to framing B before rA returns
        ASSERT_TRUE(tr.bind_framing(*framedB).has_value());
        const uint64_t genB = tr.framing_generation();
        EXPECT_GT(genB, genA);
        EXPECT_EQ(tr.used_total(), 1U);
        EXPECT_EQ(tr.export_budget_stats().root_probe_queries, 1U);
        EXPECT_TRUE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));

        // Late result from A arrives: mark_completed, mark_evaluated (attributed & unattributed), and priors must reject
        const auto compA = tr.mark_completed(rA->id);
        ASSERT_FALSE(compA.has_value());
        EXPECT_EQ(compA.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

        const MoveEvalSummary pass_alive =
            MakeEvalSummary(MoveOrPass::pass(), LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated);
        const auto evalA_unattr = tr.mark_evaluated(pass_alive, CandidateEvalOrigin::kFramedProbe);
        ASSERT_FALSE(evalA_unattr.has_value());
        EXPECT_EQ(evalA_unattr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

        const auto evalA_attr = tr.mark_evaluated(pass_alive, CandidateEvalOrigin::kFramedProbe, rA->id);
        ASSERT_FALSE(evalA_attr.has_value());
        EXPECT_EQ(evalA_attr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

        const auto priorA_unattr = tr.record_base_probe_prior(MoveOrPass::pass(), ProbeVariant::kStrict, 0.9);
        ASSERT_FALSE(priorA_unattr.has_value());
        EXPECT_EQ(priorA_unattr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

        const auto priorA_attr = tr.record_base_probe_prior(MoveOrPass::pass(), ProbeVariant::kStrict, 0.9, rA->id);
        ASSERT_FALSE(priorA_attr.has_value());
        EXPECT_EQ(priorA_attr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kUnchecked);
        EXPECT_TRUE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
        EXPECT_TRUE(tr.verify_invariants().has_value());

        // Drain stale A via mark_cancelled (no refund), then dispatch & complete B cleanly as positive control
        ASSERT_TRUE(tr.mark_cancelled(rA->id).has_value());
        EXPECT_EQ(tr.used_total(), 1U);
        const auto rB = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(rB.has_value());
        EXPECT_EQ(rB->framing_generation, genB);
        ASSERT_TRUE(tr.mark_dispatched(rB->id).has_value());
        ASSERT_TRUE(tr.mark_completed(rB->id).has_value());
        ASSERT_TRUE(tr.record_base_probe_prior(MoveOrPass::pass(), ProbeVariant::kStrict, 0.9, rB->id).has_value());
        ASSERT_TRUE(tr.mark_evaluated(pass_alive, CandidateEvalOrigin::kFramedProbe, rB->id).has_value());
        EXPECT_EQ(tr.used_total(), 2U);
        EXPECT_FALSE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
    }

    // P2 (Ko flip reset across framing switch): ko flip on framing A clears when switching to framing B,
    // is preserved on idempotent rebind of A, and late A result cannot re-set ko_flip_observed.
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        const auto framedA = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.55));
        const auto framedB = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.20));
        ASSERT_TRUE(framedA.has_value()) << framedA.error().detail;
        ASSERT_TRUE(framedB.has_value()) << framedB.error().detail;

        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tr.bind_framing(*framedA).has_value());

        const auto r1 = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(r1.has_value());
        ASSERT_TRUE(tr.mark_dispatched(r1->id).has_value());
        ASSERT_TRUE(tr.mark_ko_flip_observed(r1->id).has_value());
        EXPECT_TRUE(tr.ko_flip_observed());

        // Idempotent rebind of A preserves ko_flip_observed()
        const uint64_t genA = tr.framing_generation();
        ASSERT_TRUE(tr.bind_framing(*framedA).has_value());
        EXPECT_EQ(tr.framing_generation(), genA);
        EXPECT_TRUE(tr.ko_flip_observed());

        // Switch to B resets ko_flip_observed(), keeps r1 billed, and blocks kRootEqualProbe & stale flip re-arming
        ASSERT_TRUE(tr.bind_framing(*framedB).has_value());
        EXPECT_FALSE(tr.ko_flip_observed());
        EXPECT_EQ(tr.used_total(), 1U);
        EXPECT_EQ(tr.export_budget_stats().root_probe_queries, 1U);

        const auto eq_err = tr.try_reserve(QueryBudgetStage::kRootEqualProbe);
        ASSERT_FALSE(eq_err.has_value());
        EXPECT_EQ(eq_err.error().code, BudgetTrackerErrorCode::kPreconditionNotMet);

        const auto stale_flip_attr = tr.mark_ko_flip_observed(r1->id);
        ASSERT_FALSE(stale_flip_attr.has_value());
        EXPECT_EQ(stale_flip_attr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);
        EXPECT_FALSE(tr.ko_flip_observed());

        const auto stale_flip_unattr = tr.mark_ko_flip_observed();
        ASSERT_FALSE(stale_flip_unattr.has_value());
        EXPECT_EQ(stale_flip_unattr.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);
        EXPECT_FALSE(tr.ko_flip_observed());

        // Positive control on B: cancel r1, dispatch base probe rB on B, observe flip -> equal probe unlocks
        ASSERT_TRUE(tr.mark_cancelled(r1->id).has_value());
        const auto rB = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(rB.has_value());
        ASSERT_TRUE(tr.mark_dispatched(rB->id).has_value());
        ASSERT_TRUE(tr.mark_ko_flip_observed(rB->id).has_value());
        EXPECT_TRUE(tr.ko_flip_observed());
        const auto eq_ok = tr.try_reserve(QueryBudgetStage::kRootEqualProbe);
        ASSERT_TRUE(eq_ok.has_value());
        EXPECT_EQ(tr.used_total(), 3U);
        EXPECT_EQ(tr.export_budget_stats().root_probe_queries, 3U);
    }

    // P1 (Completed A -> switch to B -> dispatch B -> unattributed late A results MUST fail):
    // When A already completed (no longer active) and B has already been dispatched, unattributed
    // writes without reservation_id cannot be assumed to come from B and must be rejected.
    {
        const BoardState corner = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ab][bb]"
            "AW[ca][cb][ac][bc][cc])");
        TsumegoProblem prob;
        prob.initial_board = corner;
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kLive;
        prob.target_coord = SgfCoord("ba");
        prob.history_origin = HistoryOrigin::kSetupPosition;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        const auto framedA = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.55));
        const auto framedB = FrameTsumegoProblem(
            prob, *ctx, MakeFramingConfig(SolverConfig{}, 64U, 0.20));
        ASSERT_TRUE(framedA.has_value()) << framedA.error().detail;
        ASSERT_TRUE(framedB.has_value()) << framedB.error().detail;
        ASSERT_NE(framedA->probe(ProbeVariant::kStrict).komi.clamped_komi,
                  framedB->probe(ProbeVariant::kStrict).komi.clamped_komi);

        auto tr_res = QueryBudgetTracker::create(QueryBudgetConfig{});
        ASSERT_TRUE(tr_res.has_value());
        QueryBudgetTracker tr = std::move(*tr_res);
        ASSERT_TRUE(tr.enumerate_root_candidates(ctx->history.history).has_value());
        ASSERT_TRUE(tr.bind_framing(*framedA).has_value());

        // 1. Reserve, dispatch, and mark_completed on A without yet recording its pass estimate
        const auto rA = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(rA.has_value());
        ASSERT_TRUE(tr.mark_dispatched(rA->id).has_value());
        ASSERT_TRUE(tr.mark_completed(rA->id).has_value());

        // 2. Switch to framing B, queue pass for observation, and reserve + dispatch rB on B
        ASSERT_TRUE(tr.bind_framing(*framedB).has_value());
        ASSERT_TRUE(tr.enqueue_candidate(QueryBudgetStage::kFocusAndRefill, MoveOrPass::pass()).has_value());
        const auto rB = tr.try_reserve(QueryBudgetStage::kRootBaseProbes);
        ASSERT_TRUE(rB.has_value());
        ASSERT_TRUE(tr.mark_dispatched(rB->id).has_value());
        EXPECT_TRUE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kUnchecked);
        EXPECT_FALSE(tr.ko_flip_observed());

        // 3. Even though A is completed and B is already dispatched, ALL unattributed updates (and rA.id updates)
        //    must fail with kStaleFramingGeneration and leave candidate, prior, flip, and fallback unchanged.
        const MoveEvalSummary pass_alive =
            MakeEvalSummary(MoveOrPass::pass(), LifeStatus::kUnconditionalAlive, EvidenceLevel::kEngineEstimated);
        const MoveEvalSummary pass_unres = MakeUnresolvedSummary(MoveOrPass::pass());

        for (const std::optional<uint64_t> stale_or_missing_id :
             std::array<std::optional<uint64_t>, 2>{std::nullopt, rA->id}) {
            const auto eval_res = tr.mark_evaluated(
                pass_alive, CandidateEvalOrigin::kFramedProbe, stale_or_missing_id);
            ASSERT_FALSE(eval_res.has_value());
            EXPECT_EQ(eval_res.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

            const auto unres_res = tr.mark_unresolved(
                pass_unres, CandidateEvalOrigin::kFramedProbe, stale_or_missing_id);
            ASSERT_FALSE(unres_res.has_value());
            EXPECT_EQ(unres_res.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

            const auto prior_res = tr.record_base_probe_prior(
                MoveOrPass::pass(), ProbeVariant::kStrict, 0.9, stale_or_missing_id);
            ASSERT_FALSE(prior_res.has_value());
            EXPECT_EQ(prior_res.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);

            const auto flip_res = tr.mark_ko_flip_observed(stale_or_missing_id);
            ASSERT_FALSE(flip_res.has_value());
            EXPECT_EQ(flip_res.error().code, BudgetTrackerErrorCode::kStaleFramingGeneration);
        }

        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kUnchecked);
        ASSERT_TRUE(tr.peek_next(QueryBudgetStage::kFocusAndRefill).has_value());
        EXPECT_DOUBLE_EQ(tr.peek_next(QueryBudgetStage::kFocusAndRefill)->strict_policy_prior, 0.0);
        EXPECT_FALSE(tr.ko_flip_observed());
        const auto eq_blocked = tr.try_reserve(QueryBudgetStage::kRootEqualProbe);
        ASSERT_FALSE(eq_blocked.has_value());
        EXPECT_EQ(eq_blocked.error().code, BudgetTrackerErrorCode::kPreconditionNotMet);
        EXPECT_TRUE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
        EXPECT_TRUE(tr.verify_invariants().has_value());

        // 4. Positive control: explicitly attributed updates carrying B's valid rB.id succeed
        ASSERT_TRUE(tr.record_base_probe_prior(
            MoveOrPass::pass(), ProbeVariant::kStrict, 0.9, rB->id).has_value());
        ASSERT_TRUE(tr.peek_next(QueryBudgetStage::kFocusAndRefill).has_value());
        EXPECT_DOUBLE_EQ(tr.peek_next(QueryBudgetStage::kFocusAndRefill)->strict_policy_prior, 0.9);
        ASSERT_TRUE(tr.mark_ko_flip_observed(rB->id).has_value());
        EXPECT_TRUE(tr.ko_flip_observed());
        ASSERT_TRUE(tr.try_reserve(QueryBudgetStage::kRootEqualProbe).has_value());
        ASSERT_TRUE(tr.mark_completed(rB->id).has_value());
        ASSERT_TRUE(tr.mark_evaluated(
            pass_alive, CandidateEvalOrigin::kFramedProbe, rB->id).has_value());
        EXPECT_EQ(tr.candidate_bucket(MoveOrPass::pass()), CandidateBucket::kEvaluated);
        EXPECT_FALSE(*tr.should_trigger_fallback_sweep(
            ProblemPolarity::kLive, QueryObjectiveMode::kFindBestStatus, 0U));
        EXPECT_TRUE(tr.verify_invariants().has_value());
    }
}

} // namespace
