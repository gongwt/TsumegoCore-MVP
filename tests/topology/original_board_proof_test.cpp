#include <algorithm>
#include <initializer_list>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "topology/benson.hpp"
#include "topology/focus_scanner.hpp"
#include "topology/topology_analyzer.hpp"

namespace {

using namespace tsumego::v1;

Coord SgfCoord(std::string_view text) {
    const auto c = ParseSgfCoord(text);
    EXPECT_TRUE(c.has_value()) << text;
    return c.value_or(Coord{0, 0});
}

BitMask361 MaskFromSgf(std::initializer_list<std::string_view> coords) {
    BitMask361 mask;
    for (const std::string_view s : coords) {
        mask.set(SgfCoord(s));
    }
    return mask;
}

BoardState BoardFromSgfSetup(std::string_view sgf, Color* out_to_play = nullptr) {
    const auto tree = ParseSgf(sgf);
    EXPECT_TRUE(tree.has_value()) << sgf;
    const auto setup = ExtractSgfRootSetup(*tree);
    EXPECT_TRUE(setup.has_value()) << sgf;
    if (out_to_play != nullptr && setup->player_to_move.has_value()) {
        *out_to_play = *setup->player_to_move;
    }
    return setup->board;
}

BoardState BoardFromStones(
    std::initializer_list<Coord> black_pts,
    std::initializer_list<Coord> white_pts) {
    BoardState b;
    for (const Coord c : black_pts) {
        b.black_stones.set(c);
    }
    for (const Coord c : white_pts) {
        b.white_stones.set(c);
    }
    SyncPositionHash(b);
    return b;
}

TEST(OriginalBoardProofTest, BensonPassAliveHandlesTrueEyesFalseEyesTwoHeadedDragonAndInteriorEnemyStones) {
    // 1. Standard two-eye corner group: pass-alive with 2 vital regions (bb and db)
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])");
        const auto benson = ComputeBensonPassAlive(board, Color::kBlack);
        ASSERT_TRUE(benson.has_value());
        EXPECT_EQ(benson->vital_regions.size(), 2U);
        EXPECT_EQ(benson->alive_stones, SanitizeMask(board.black_stones));
        EXPECT_TRUE(benson->are_all_stones_alive(board.black_stones));
    }

    // 2. Two-headed dragon: 2 disconnected Black chains sharing 2 one-point eyes (bb and cc)
    {
        const BoardState dragon = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][ca][ab][cb][bc][bd][cd][dd][dc])");
        const auto benson = ComputeBensonPassAlive(dragon, Color::kBlack);
        ASSERT_TRUE(benson.has_value());
        EXPECT_EQ(benson->vital_regions.size(), 2U);
        EXPECT_EQ(benson->alive_chains.size(), 2U);
        EXPECT_EQ(benson->alive_stones, SanitizeMask(dragon.black_stones));
    }

    // 3. False-eye trap: eye ba(0,1) enclosed by C1, while pocket db(1,3) borders C2={eb(1,4)}
    // which touches open exterior -> C2 dies, eliminating db, leaving C1 with only 1 vital eye.
    {
        const BoardState false_eye = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ab][bb][cb][cc][dc][ca][da][eb])");
        const auto benson = ComputeBensonPassAlive(false_eye, Color::kBlack);
        ASSERT_TRUE(benson.has_value());
        EXPECT_TRUE(benson->alive_stones.empty());
        EXPECT_TRUE(benson->vital_regions.empty());
    }

    // 4. Dead interior enemy stone inside one true eye does NOT defeat pass-alive
    {
        const BoardState with_dead_white = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][ca][da][ea][fa][ab][cb][fb][ac][bc][cc][dc][ec][fc]"
            "AW[eb])");
        const auto benson = ComputeBensonPassAlive(with_dead_white, Color::kBlack);
        ASSERT_TRUE(benson.has_value());
        EXPECT_EQ(benson->vital_regions.size(), 2U);
        EXPECT_EQ(benson->alive_stones, SanitizeMask(with_dead_white.black_stones));

        const auto white_benson = ComputeBensonPassAlive(with_dead_white, Color::kWhite);
        ASSERT_TRUE(white_benson.has_value());
        EXPECT_TRUE(white_benson->alive_stones.empty());
    }
}

TEST(OriginalBoardProofTest, RootAlreadyAliveReturnsRuleTerminatedWithEmptyBestMovesAndNeverFabricatesPass) {
    // Design spec fixture: `corner-two-eyes`
    TsumegoProblem prob;
    prob.initial_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])",
        &prob.to_play);
    prob.target_coord = SgfCoord("cb");
    prob.polarity = ProblemPolarity::kLive;
    prob.history_origin = HistoryOrigin::kSetupPosition;

    const auto root_check = EvaluateRootProblem(prob);
    ASSERT_TRUE(root_check.has_value());
    EXPECT_TRUE(root_check->root_proof.proven);
    EXPECT_EQ(root_check->root_proof.status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(root_check->root_proof.evidence_level, EvidenceLevel::kRuleProven);
    ASSERT_TRUE(root_check->terminal_report.has_value());

    const SolveReport& r = *root_check->terminal_report;
    EXPECT_EQ(r.resolved_polarity, ProblemPolarity::kLive);
    EXPECT_EQ(r.best_status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(r.evidence_level, EvidenceLevel::kRuleProven);
    EXPECT_EQ(r.stop_reason, StopReason::kRuleTerminated);
    EXPECT_EQ(r.history_assumption, HistoryAssumption::kFreshSetup);
    EXPECT_TRUE(r.best_moves.empty());
    EXPECT_TRUE(r.unresolved_moves.empty());
    EXPECT_FALSE(r.goal_proving_move.has_value()); // Strictly never fabricates `pass`
    EXPECT_FALSE(r.status_goal_achieved);
    EXPECT_FALSE(r.tiebreak_optimization_completed);
    EXPECT_FALSE(r.all_candidates_evaluated);
    EXPECT_FALSE(r.root_optimality_confirmed);

    EXPECT_TRUE(r.solution_sgf.root.children.empty());
    EXPECT_EQ(r.solution_sgf.root.squares.size(), 13U);

    // Same root-alive target posed with White to play (`kKill`): still settles as `kRuleTerminated`
    prob.to_play = Color::kWhite;
    prob.polarity = ProblemPolarity::kKill;
    const auto kill_root = EvaluateRootProblem(prob);
    ASSERT_TRUE(kill_root.has_value());
    ASSERT_TRUE(kill_root->terminal_report.has_value());
    EXPECT_EQ(kill_root->terminal_report->resolved_polarity, ProblemPolarity::kKill);
    EXPECT_EQ(kill_root->terminal_report->best_status, LifeStatus::kUnconditionalAlive);
    EXPECT_EQ(kill_root->terminal_report->stop_reason, StopReason::kRuleTerminated);
    EXPECT_TRUE(kill_root->terminal_report->best_moves.empty());
    EXPECT_FALSE(kill_root->terminal_report->goal_proving_move.has_value());

    // Unsettled root (missing `cb` stone): NOT root-terminated
    TsumegoProblem unsettled = prob;
    unsettled.initial_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][da][ea][ab][eb][ac][bc][cc][dc][ec])",
        &unsettled.to_play);
    unsettled.target_coord = SgfCoord("aa");
    unsettled.polarity = ProblemPolarity::kLive;
    const auto unsettled_check = EvaluateRootProblem(unsettled);
    ASSERT_TRUE(unsettled_check.has_value());
    EXPECT_FALSE(unsettled_check->root_proof.proven);
    EXPECT_EQ(unsettled_check->root_proof.status, LifeStatus::kUnknown);
    EXPECT_EQ(unsettled_check->root_proof.evidence_level, EvidenceLevel::kUnresolved);
    EXPECT_FALSE(unsettled_check->terminal_report.has_value());
}

TEST(OriginalBoardProofTest, OnePlyCandidateProvesAliveViaEyeMakingAndOneMoveExternalConnection) {
    // 1. Eye-making move `cb` creates two true eyes -> kRuleProven(kUnconditionalAlive)
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][da][ea][ab][eb][ac][bc][cc][dc][ec])");
        prob.to_play = Color::kBlack;
        prob.target_coord = SgfCoord("aa");
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        const auto proof_win =
            EvaluateCandidateMoveProof(ctx->survival_tracker, MoveOrPass::from_coord(SgfCoord("cb")));
        ASSERT_TRUE(proof_win.has_value());
        EXPECT_TRUE(proof_win->proven);
        EXPECT_EQ(proof_win->status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(proof_win->evidence_level, EvidenceLevel::kRuleProven);

        const auto proof_lose =
            EvaluateCandidateMoveProof(ctx->survival_tracker, MoveOrPass::from_coord(SgfCoord("fc")));
        ASSERT_TRUE(proof_lose.has_value());
        EXPECT_FALSE(proof_lose->proven);
        EXPECT_EQ(proof_lose->evidence_level, EvidenceLevel::kUnresolved);
    }

    // 2. Spec L1 required case: `"区内仅一手接回外部活棋"`
    // Target {ba, ca} inside target_zone connects out at `da` in 1 move to external two-eye alive group {ea..ic}.
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ca][ea][fa][ga][ha][ia][eb][gb][ib][ec][fc][gc][hc][ic]"
            "AW[ab][bb][cb][db][aa])");
        // Wait: `aa` is White surrounded by `ba`[B] and `ab`[W] -> wait: aa is next to ba[B] and ab[W], so White `aa` connects to `ab`!
        prob.to_play = Color::kBlack;
        prob.target_coord = SgfCoord("ca");
        prob.target_zone = MaskFromSgf({"ba", "ca", "da"});
        prob.polarity = ProblemPolarity::kLive;

        for (const SurvivalSemantics sem :
             std::array<SurvivalSemantics, 2>{SurvivalSemantics::kLiveInZone, SurvivalSemantics::kKeepOriginalChain}) {
            prob.survival_semantics = sem;
            const auto root_check = EvaluateRootProblem(prob);
            ASSERT_TRUE(root_check.has_value());
            EXPECT_FALSE(root_check->root_proof.proven); // Not alive until connected!

            const auto connect_proof = EvaluateCandidateMoveProof(
                root_check->context.survival_tracker,
                MoveOrPass::from_coord(SgfCoord("da")));
            ASSERT_TRUE(connect_proof.has_value());
            EXPECT_TRUE(connect_proof->proven);
            EXPECT_EQ(connect_proof->status, LifeStatus::kUnconditionalAlive);
            EXPECT_EQ(connect_proof->evidence_level, EvidenceLevel::kRuleProven);
            EXPECT_TRUE(connect_proof->witness_stones.test(SgfCoord("ea")));
        }
    }
}

TEST(OriginalBoardProofTest, BensonExcludesSharedEnclosedRegionNotVitalToAnySurvivingChain) {
    // Two separate pass-alive Black chains:
    // - C1 (rows a..c, cols a..i) with two 1-point eyes `fb` and `hb`
    // - C2 (rows d..g, cols b..f) with two 1-point eyes `cf` and `ef`
    // Separating them is a dead-end White bridge `AW[bc][cc][dc]` forming a shared enclosed
    // component {cb, bc, cc, dc, cd} whose empty points {cb, cd} border ONLY C1 (at cb) and
    // ONLY C2 (at cd). Neither chain gets vitality from it, so it must NOT appear in `vital_regions`.
    const BoardState board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][ca][da][ea][fa][ga][ha][ia]"
        "[ab][bb][db][eb][gb][ib]"
        "[ac][ec][fc][gc][hc][ic]"
        "[bd][dd][be][ce][de][ee][fe][bf][df][ff][bg][cg][dg][eg][fg]"
        "AW[bc][cc][dc])");
    ASSERT_TRUE(ValidateBoardState(board).has_value());

    const auto benson = ComputeBensonPassAlive(board, Color::kBlack);
    ASSERT_TRUE(benson.has_value());

    const BitMask361 c1 = FloodFillComponent(
        SinglePointMask(SgfCoord("aa")), SanitizeMask(board.black_stones));
    const BitMask361 c2 = FloodFillComponent(
        SinglePointMask(SgfCoord("bd")), SanitizeMask(board.black_stones));
    ASSERT_FALSE((c1 & c2).count() > 0U);
    EXPECT_TRUE(benson->is_chain_alive(c1));
    EXPECT_TRUE(benson->is_chain_alive(c2));
    EXPECT_EQ(benson->alive_chains.size(), 2U);
    EXPECT_EQ(benson->alive_stones, SanitizeMask(board.black_stones));

    // Only the 4 genuine 1-point eyes {fb, hb, cf, ef} are vital regions; {cb, bc, cc, dc, cd} is excluded.
    EXPECT_EQ(benson->vital_regions.size(), 4U);
    const BitMask361 shared_non_vital = MaskFromSgf({"cb", "bc", "cc", "dc", "cd"});
    const BitMask361 empty = ~(SanitizeMask(board.black_stones) | SanitizeMask(board.white_stones));
    BitMask361 collected_vital_empty;
    for (const BensonVitalRegion& vr : benson->vital_regions) {
        EXPECT_TRUE((vr.region_points & shared_non_vital).empty());
        ASSERT_FALSE(vr.bordering_chain_ids.empty());
        bool vital_to_some_alive_chain = false;
        for (const uint16_t cid : vr.bordering_chain_ids) {
            ASSERT_LT(cid, benson->alive_chains.size());
            const BitMask361 libs = OrthogonalNeighbors(benson->alive_chains[cid]) & empty;
            if ((vr.empty_points & ~libs).empty()) {
                vital_to_some_alive_chain = true;
            }
        }
        EXPECT_TRUE(vital_to_some_alive_chain);
        collected_vital_empty = collected_vital_empty | vr.empty_points;
    }
    EXPECT_EQ(collected_vital_empty, MaskFromSgf({"fb", "hb", "cf", "ef"}));
}

TEST(OriginalBoardProofTest, UnrelatedPreExistingAliveGroupNeverGrantsRuleProven) {
    // Spec L1 required case: `"原有无关活块不作证"`
    // Group P in the top-right corner ({oa..sc}) has TWO genuine 1-point eyes at `pb` and `rb`,
    // verified directly via ComputeBensonPassAlive. Even when target_zone overlaps P (`oa`, `pa`),
    // neither root nor non-connecting local moves inherit `kRuleProven` from `P`.
    TsumegoProblem prob;
    prob.initial_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][oa][pa][qa][ra][sa][ob][qb][sb][oc][pc][qc][rc][sc]"
        "AW[ca][bb][ac][db][cb])");
    prob.to_play = Color::kBlack;
    prob.target_coord = SgfCoord("aa");
    prob.polarity = ProblemPolarity::kLive;

    const BitMask361 unrelated_p = MaskFromSgf({
        "oa", "pa", "qa", "ra", "sa",
        "ob", "qb", "sb",
        "oc", "pc", "qc", "rc", "sc",
    });
    const auto board_benson = ComputeBensonPassAlive(prob.initial_board, Color::kBlack);
    ASSERT_TRUE(board_benson.has_value());
    EXPECT_TRUE(board_benson->is_chain_alive(unrelated_p));
    EXPECT_EQ(board_benson->alive_stones, unrelated_p);
    EXPECT_FALSE(board_benson->is_chain_alive(MaskFromSgf({"aa"})));

    for (const SurvivalSemantics sem :
         std::array<SurvivalSemantics, 2>{SurvivalSemantics::kLiveInZone, SurvivalSemantics::kKeepOriginalChain}) {
        for (const BitMask361& zone : std::array<BitMask361, 2>{
                 MaskFromSgf({"aa", "ba", "ab"}),
                 MaskFromSgf({"aa", "ba", "ab", "oa", "pa"}),
             }) {
            prob.survival_semantics = sem;
            prob.target_zone = zone;

            const auto root_check = EvaluateRootProblem(prob);
            ASSERT_TRUE(root_check.has_value());
            EXPECT_FALSE(root_check->root_proof.proven);
            EXPECT_EQ(root_check->root_proof.status, LifeStatus::kUnknown);
            EXPECT_EQ(root_check->root_proof.evidence_level, EvidenceLevel::kUnresolved);
            EXPECT_FALSE(root_check->terminal_report.has_value());

            // Playing legal `ba` inside zone does not form two eyes and does not connect to P -> unresolved
            const auto cand_proof = EvaluateCandidateMoveProof(
                root_check->context.survival_tracker,
                MoveOrPass::from_coord(SgfCoord("ba")));
            ASSERT_TRUE(cand_proof.has_value());
            EXPECT_FALSE(cand_proof->proven);
            EXPECT_EQ(cand_proof->status, LifeStatus::kUnknown);
            EXPECT_EQ(cand_proof->evidence_level, EvidenceLevel::kUnresolved);
        }
    }
}

TEST(OriginalBoardProofTest, BuildRootTerminalReportRejectsChildSubBoardProofAndAdvancedContext) {
    // 1. 1-ply kUnconditionalAlive child proof cannot produce a root kRuleTerminated report
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][da][ea][ab][eb][ac][bc][cc][dc][ec])",
            &prob.to_play);
        prob.target_coord = SgfCoord("aa");
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;

        const auto root_ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(root_ctx.has_value());

        const auto child_alive_proof = EvaluateCandidateMoveProof(
            root_ctx->survival_tracker, MoveOrPass::from_coord(SgfCoord("cb")));
        ASSERT_TRUE(child_alive_proof.has_value());
        ASSERT_TRUE(child_alive_proof->proven);
        ASSERT_EQ(child_alive_proof->status, LifeStatus::kUnconditionalAlive);

        EXPECT_FALSE(BuildRootTerminalReport(prob, *root_ctx, *child_alive_proof).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, *root_ctx).has_value());

        ResolvedProblemContext advanced_ctx = *root_ctx;
        ASSERT_TRUE(advanced_ctx.survival_tracker.play(MoveOrPass::from_coord(SgfCoord("cb"))).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, advanced_ctx, *child_alive_proof).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, advanced_ctx).has_value());
    }

    // 2. 1-ply kDead child proof cannot produce a root kRuleTerminated report
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ba]"
            "AW[ab][bb][cb])",
            &prob.to_play);
        prob.target_coord = SgfCoord("aa");
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;

        const auto root_ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(root_ctx.has_value());

        const auto child_dead_proof = EvaluateCandidateMoveProof(
            root_ctx->survival_tracker, MoveOrPass::from_coord(SgfCoord("ca")));
        ASSERT_TRUE(child_dead_proof.has_value());
        ASSERT_TRUE(child_dead_proof->proven);
        ASSERT_EQ(child_dead_proof->status, LifeStatus::kDead);

        EXPECT_FALSE(BuildRootTerminalReport(prob, *root_ctx, *child_dead_proof).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, *root_ctx).has_value());

        ResolvedProblemContext advanced_ctx = *root_ctx;
        ASSERT_TRUE(advanced_ctx.survival_tracker.play(MoveOrPass::from_coord(SgfCoord("ca"))).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, advanced_ctx, *child_dead_proof).has_value());
        EXPECT_FALSE(BuildRootTerminalReport(prob, advanced_ctx).has_value());
    }

    // 3. Settled root accepts matching root proof (and rejects forged/unproven proofs)
    {
        TsumegoProblem settled;
        settled.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])",
            &settled.to_play);
        settled.target_coord = SgfCoord("cb");
        settled.polarity = ProblemPolarity::kLive;

        const auto root_check = EvaluateRootProblem(settled);
        ASSERT_TRUE(root_check.has_value());
        ASSERT_TRUE(root_check->root_proof.proven);

        const auto ok_with_proof =
            BuildRootTerminalReport(settled, root_check->context, root_check->root_proof);
        ASSERT_TRUE(ok_with_proof.has_value());
        EXPECT_EQ(ok_with_proof->stop_reason, StopReason::kRuleTerminated);
        EXPECT_EQ(ok_with_proof->best_status, LifeStatus::kUnconditionalAlive);
        EXPECT_TRUE(ok_with_proof->best_moves.empty());

        const auto ok_direct = BuildRootTerminalReport(settled, root_check->context);
        ASSERT_TRUE(ok_direct.has_value());
        EXPECT_EQ(ok_direct->stop_reason, StopReason::kRuleTerminated);
        EXPECT_EQ(ok_direct->best_status, LifeStatus::kUnconditionalAlive);

        OriginalBoardProof unproven_proof;
        EXPECT_FALSE(BuildRootTerminalReport(settled, root_check->context, unproven_proof).has_value());

        OriginalBoardProof forged_dead = root_check->root_proof;
        forged_dead.status = LifeStatus::kDead;
        EXPECT_FALSE(BuildRootTerminalReport(settled, root_check->context, forged_dead).has_value());

        OriginalBoardProof cleared_source = root_check->root_proof;
        cleared_source.proof_source.clear();
        EXPECT_FALSE(BuildRootTerminalReport(settled, root_check->context, cleared_source).has_value());
    }
}

TEST(OriginalBoardProofTest, BuildRootTerminalReportRejectsCrossedPskHistoryWithSameFinalBoardAndMoveSequence) {
    // Two root-alive two-eye problems whose base boards differ only at (5,5) [White present vs absent],
    // followed by identical pre_moves [B(5,6), W(pass), B(pass)]. Both reach identical initial_board,
    // simple_ko_point, to_play, and move_history, yet White(5,5) is legal in A and PSK-banned in B.
    const BoardState corner_two_eyes = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])");
    BoardState ko_base_a = corner_two_eyes;
    ko_base_a.black_stones.set(Coord{4, 5});
    ko_base_a.black_stones.set(Coord{6, 5});
    ko_base_a.black_stones.set(Coord{5, 4});
    ko_base_a.white_stones.set(Coord{4, 6});
    ko_base_a.white_stones.set(Coord{6, 6});
    ko_base_a.white_stones.set(Coord{5, 7});
    SyncPositionHash(ko_base_a);

    BoardState ko_base_b = ko_base_a;
    ko_base_b.white_stones.set(Coord{5, 5});
    SyncPositionHash(ko_base_b);

    const std::vector<ColoredMove> shared_moves = {
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
        ColoredMove{.color = Color::kWhite, .move = MoveOrPass::pass()},
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()},
    };

    const auto replay_a = BoardHistory::from_game_replay(ko_base_a, shared_moves);
    const auto replay_b = BoardHistory::from_game_replay(ko_base_b, shared_moves);
    ASSERT_TRUE(replay_a.has_value());
    ASSERT_TRUE(replay_b.has_value());
    ASSERT_EQ(SanitizeMask(replay_a->board().black_stones), SanitizeMask(replay_b->board().black_stones));
    ASSERT_EQ(SanitizeMask(replay_a->board().white_stones), SanitizeMask(replay_b->board().white_stones));
    ASSERT_EQ(replay_a->board().simple_ko_point, replay_b->board().simple_ko_point);
    ASSERT_EQ(replay_a->to_play(), Color::kWhite);
    ASSERT_EQ(replay_b->to_play(), Color::kWhite);

    TsumegoProblem prob_a;
    prob_a.history_origin = HistoryOrigin::kGameHistory;
    prob_a.history_base_board = ko_base_a;
    prob_a.pre_moves = shared_moves;
    prob_a.initial_board = replay_a->board();
    prob_a.to_play = Color::kWhite;
    prob_a.target_coord = SgfCoord("cb");
    prob_a.polarity = ProblemPolarity::kKill;

    TsumegoProblem prob_b = prob_a;
    prob_b.history_base_board = ko_base_b;
    prob_b.initial_board = replay_b->board();

    const auto res_a = EvaluateRootProblem(prob_a);
    const auto res_b = EvaluateRootProblem(prob_b);
    ASSERT_TRUE(res_a.has_value());
    ASSERT_TRUE(res_b.has_value());
    ASSERT_TRUE(res_a->root_proof.proven);
    ASSERT_TRUE(res_b->root_proof.proven);
    ASSERT_EQ(res_a->root_proof.status, LifeStatus::kUnconditionalAlive);
    ASSERT_EQ(res_b->root_proof.status, LifeStatus::kUnconditionalAlive);

    // Distinct PSK legality on White(5,5) despite identical final layout, to_play, ko point, and moves
    const MoveOrPass recapture_55 = MoveOrPass::from_coord(Coord{5, 5});
    EXPECT_TRUE(res_a->context.history.history.is_legal(recapture_55));
    EXPECT_TRUE(res_a->context.survival_tracker.is_legal(recapture_55));
    EXPECT_FALSE(res_b->context.history.history.is_legal(recapture_55));
    EXPECT_FALSE(res_b->context.survival_tracker.is_legal(recapture_55));

    // Matching contexts succeed on both 2-arg and 3-arg overloads
    EXPECT_TRUE(BuildRootTerminalReport(prob_a, res_a->context).has_value());
    EXPECT_TRUE(BuildRootTerminalReport(prob_a, res_a->context, res_a->root_proof).has_value());
    EXPECT_TRUE(BuildRootTerminalReport(prob_b, res_b->context).has_value());
    EXPECT_TRUE(BuildRootTerminalReport(prob_b, res_b->context, res_b->root_proof).has_value());

    // Crossed full contexts fail on both overloads
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, res_b->context).has_value());
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, res_b->context, res_a->root_proof).has_value());
    EXPECT_FALSE(BuildRootTerminalReport(prob_b, res_a->context).has_value());
    EXPECT_FALSE(BuildRootTerminalReport(prob_b, res_a->context, res_b->root_proof).has_value());

    // Mismatching either ctx.history OR ctx.survival_tracker alone also fails on both overloads
    ResolvedProblemContext swapped_history_only = res_a->context;
    swapped_history_only.history.history = res_b->context.history.history;
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, swapped_history_only).has_value());
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, swapped_history_only, res_a->root_proof).has_value());

    ResolvedProblemContext swapped_tracker_only = res_a->context;
    swapped_tracker_only.survival_tracker = res_b->context.survival_tracker;
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, swapped_tracker_only).has_value());
    EXPECT_FALSE(BuildRootTerminalReport(prob_a, swapped_tracker_only, res_a->root_proof).has_value());
}

TEST(OriginalBoardProofTest, LiveInZoneNeverTriggersStaticProvenDeadOnCounterexamples) {
    // 1. Spec L1 counterexample: `"区内 1 空点紧邻区外两眼活棋"`
    // `target_zone` contains only 1 empty point `ba`, adjacent to external two-eye Black group `{ca..gc}`.
    // Under `kLiveInZone`, root must NEVER be statically marked ProvenDead (`kDead` + `kRuleProven`);
    // and playing `ba` proves unconditional life by connecting to the external two-eye group.
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ca][da][ea][fa][ga][cb][eb][gb][cc][dc][ec][fc][gc]"
            "AW[aa][ab][bb])");
        prob.to_play = Color::kBlack;
        prob.target_zone = MaskFromSgf({"ba"});
        prob.polarity = ProblemPolarity::kLive;
        prob.survival_semantics = SurvivalSemantics::kLiveInZone;

        const auto root_check = EvaluateRootProblem(prob);
        ASSERT_TRUE(root_check.has_value());
        EXPECT_FALSE(root_check->root_proof.proven);
        EXPECT_EQ(root_check->root_proof.status, LifeStatus::kUnknown);
        EXPECT_EQ(root_check->root_proof.evidence_level, EvidenceLevel::kUnresolved);
        EXPECT_FALSE(root_check->terminal_report.has_value());

        const auto play_ba = EvaluateCandidateMoveProof(
            root_check->context.survival_tracker,
            MoveOrPass::from_coord(SgfCoord("ba")));
        ASSERT_TRUE(play_ba.has_value());
        EXPECT_TRUE(play_ba->proven);
        EXPECT_EQ(play_ba->status, LifeStatus::kUnconditionalAlive);
        EXPECT_EQ(play_ba->evidence_level, EvidenceLevel::kRuleProven);
    }

    // 2. Spec L1 counterexample: `"仅攻方外墙净活而目标仍可重活"`
    // White's surrounding outer wall IS Benson pass-alive (`ea..ic`), and White even plays inside
    // capturing the original Black stone or shrinking the empty space to a single point under `kLiveInZone`:
    // static ProvenDead MUST remain disabled (`kUnresolved`).
    {
        TsumegoProblem prob;
        // White's surrounding wall forms two separate 1-point eyes `fa(0,5)` and `ha(0,7)` (Benson pass-alive),
        // while Black corner stones {ba, ca} are in target_zone.
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[ba][ca]"
            "AW[aa][ab][bb][da][db][dc][dd][ad][bd][cd]"
            "[ea][ga][ia][eb][fb][gb][hb][ib][ec][fc][gc][hc][ic])");
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("ba");
        prob.target_zone = MaskFromSgf({"aa", "ba", "ca", "ab", "bb", "cb", "ac", "bc", "cc"});
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kLiveInZone;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto white_wall_alive =
            ComputeBensonPassAlive(ctx->topology.board, Color::kWhite);
        ASSERT_TRUE(white_wall_alive.has_value());
        EXPECT_TRUE(white_wall_alive->alive_stones.test(SgfCoord("ea"))); // Attacker wall IS Benson-alive!

        // Under kLiveInZone, White capturing at `cb` never proves static `kDead`!
        const auto root_proof = EvaluateOriginalBoardProof(ctx->survival_tracker);
        ASSERT_TRUE(root_proof.has_value());
        EXPECT_FALSE(root_proof->proven);

        SurvivalTracker sim = ctx->survival_tracker;
        ASSERT_TRUE(sim.play(Color::kWhite, MoveOrPass::from_coord(SgfCoord("cb"))).has_value());
        const auto after_proof = EvaluateOriginalBoardProof(sim);
        ASSERT_TRUE(after_proof.has_value());
        EXPECT_NE(after_proof->status, LifeStatus::kDead);
        EXPECT_EQ(after_proof->evidence_level, EvidenceLevel::kUnresolved);
    }
}

TEST(OriginalBoardProofTest, KeepOriginalChainStaticProvenDeadKoRejectionAndSnapbackDualSemantics) {
    // 1. Legal capture of original target chain -> kRuleProven(kDead) under kKeepOriginalChain
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ba]"
            "AW[ab][bb][cb])");
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("aa");
        prob.polarity = ProblemPolarity::kKill;
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());

        const auto proof =
            EvaluateCandidateMoveProof(ctx->survival_tracker, MoveOrPass::from_coord(SgfCoord("ca")));
        ASSERT_TRUE(proof.has_value());
        EXPECT_TRUE(proof->proven);
        EXPECT_EQ(proof->status, LifeStatus::kDead);
        EXPECT_EQ(proof->evidence_level, EvidenceLevel::kRuleProven);
        EXPECT_EQ(proof->proof_source, "original_keep_chain_captured");
    }

    // 2. Ko / PSK-banned capture MUST NOT trigger ProvenDead in EvaluateCandidateMoveProof
    {
        const BoardState ko_base = BoardFromStones(
            {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
            {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
        TsumegoProblem ko_prob;
        ko_prob.history_origin = HistoryOrigin::kGameHistory;
        ko_prob.history_base_board = ko_base;
        ko_prob.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
        };
        ko_prob.initial_board = *PlayMove(ko_base, Color::kBlack, MoveOrPass::from_coord(Coord{5, 6}));
        ko_prob.to_play = Color::kWhite;
        ko_prob.polarity = ProblemPolarity::kKill;
        ko_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        ko_prob.target_coord = Coord{5, 6};

        const auto ctx = AnalyzeProblemF1(ko_prob);
        ASSERT_TRUE(ctx.has_value());

        const auto ko_illegal = EvaluateCandidateMoveProof(
            ctx->survival_tracker, MoveOrPass::from_coord(Coord{5, 5}));
        ASSERT_FALSE(ko_illegal.has_value());
        EXPECT_EQ(ko_illegal.error().code, TopologyErrorCode::kIllegalMove);

        // Even after double pass clears simple_ko_point, PSK still bans (5,5)
        SurvivalTracker after_passes = ctx->survival_tracker;
        ASSERT_TRUE(after_passes.play(MoveOrPass::pass()).has_value());
        ASSERT_TRUE(after_passes.play(MoveOrPass::pass()).has_value());
        const auto psk_illegal =
            EvaluateCandidateMoveProof(after_passes, MoveOrPass::from_coord(Coord{5, 5}));
        ASSERT_FALSE(psk_illegal.has_value());
        EXPECT_EQ(psk_illegal.error().code, TopologyErrorCode::kIllegalMove);
    }

    // 3. Spec L1 required case: `"原串提尽后倒扑"` under both semantics
    {
        const BoardState board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ba][da][cb][cc][dc]"
            "AW[ab][bb])");

        TsumegoProblem prob;
        prob.initial_board = board;
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("ba");
        prob.target_zone = MaskFromSgf({"aa", "ba", "ca"});
        prob.polarity = ProblemPolarity::kKill;

        // kKeepOriginalChain: once {aa, ba} is captured at ca, even after snapback onto ba,
        // the proof remains `kDead` + `kRuleProven`.
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        const auto keep_ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(keep_ctx.has_value());
        SurvivalTracker keep_sim = keep_ctx->survival_tracker;
        ASSERT_TRUE(keep_sim.play(MoveOrPass::from_coord(SgfCoord("ca"))).has_value());
        const auto keep_after_capture = EvaluateOriginalBoardProof(keep_sim);
        ASSERT_TRUE(keep_after_capture.has_value());
        EXPECT_TRUE(keep_after_capture->proven);
        EXPECT_EQ(keep_after_capture->status, LifeStatus::kDead);
        EXPECT_EQ(keep_after_capture->evidence_level, EvidenceLevel::kRuleProven);

        ASSERT_TRUE(keep_sim.play(MoveOrPass::from_coord(SgfCoord("ba"))).has_value());
        const auto keep_after_snapback = EvaluateOriginalBoardProof(keep_sim);
        ASSERT_TRUE(keep_after_snapback.has_value());
        EXPECT_TRUE(keep_after_snapback->proven);
        EXPECT_EQ(keep_after_snapback->status, LifeStatus::kDead);

        // kLiveInZone: capturing {aa, ba} NEVER triggers static `kDead`; remains `kUnresolved`.
        prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        const auto zone_ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(zone_ctx.has_value());
        SurvivalTracker zone_sim = zone_ctx->survival_tracker;
        ASSERT_TRUE(zone_sim.play(MoveOrPass::from_coord(SgfCoord("ca"))).has_value());
        const auto zone_after_capture = EvaluateOriginalBoardProof(zone_sim);
        ASSERT_TRUE(zone_after_capture.has_value());
        EXPECT_FALSE(zone_after_capture->proven);
        EXPECT_EQ(zone_after_capture->status, LifeStatus::kUnknown);
        EXPECT_EQ(zone_after_capture->evidence_level, EvidenceLevel::kUnresolved);
    }
}

TEST(OriginalBoardProofTest, ArtificialWallAssistedBensonNeverGrantsRuleProvenOnOriginalUnframedBoard) {
    // Spec L1 counterexample: `"人工墙参与成活"`
    // On the unframed original board, Black has 1 enclosed eye `bb` and an open side at `ea`/`fa`:
    // playing `da` seals only the inner side, NOT the outside! So on the unframed original board,
    // Black is NOT Benson pass-alive (`kUnknown` / `kUnresolved`). Only adding an artificial framing
    // wall at `fa/fb/eb` would turn `ea` into a sealed 2nd eye — which Phase 1 rules strictly forbid
    // promoting to `kRuleProven`.
    const BoardState unframed = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][ca][ab][cb][ac][bc][cc][dc])");
    TsumegoProblem prob;
    prob.initial_board = unframed;
    prob.to_play = Color::kBlack;
    prob.target_coord = SgfCoord("aa");
    prob.polarity = ProblemPolarity::kLive;

    const auto root_check = EvaluateRootProblem(prob);
    ASSERT_TRUE(root_check.has_value());
    EXPECT_FALSE(root_check->root_proof.proven);

    // Even after Black plays `ea` on the unframed board, `ea` is open at `fa`/`eb` -> NOT `kRuleProven`!
    const auto cand_unframed = EvaluateCandidateMoveProof(
        root_check->context.survival_tracker, MoveOrPass::from_coord(SgfCoord("ea")));
    ASSERT_TRUE(cand_unframed.has_value());
    EXPECT_FALSE(cand_unframed->proven);
    EXPECT_EQ(cand_unframed->evidence_level, EvidenceLevel::kUnresolved);

    // Artificially adding framing stones to the same position WOULD satisfy Benson on the framed board,
    // confirming that unframed `EvaluateOriginalBoardProof` protects against wall-assisted promotion.
    BoardState framed = unframed;
    framed.black_stones.set(SgfCoord("da"));
    framed.black_stones.set(SgfCoord("fa"));
    framed.black_stones.set(SgfCoord("fb"));
    framed.black_stones.set(SgfCoord("eb"));
    SyncPositionHash(framed);
    const auto framed_benson = ComputeBensonPassAlive(framed, Color::kBlack);
    ASSERT_TRUE(framed_benson.has_value());
    EXPECT_TRUE(framed_benson->is_chain_alive(FloodFillComponent(
        SinglePointMask(SgfCoord("aa")), SanitizeMask(framed.black_stones))));
}

TEST(OriginalBoardProofTest, FocusMoveScannerRanksSymmetryCenterThrowInTigerMouthAndFiltersKoSuperko) {
    // 1. Straight-3 pocket inside corner -> exact symmetry center `cb` ranked #1
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ab][ac][bc][cc][dc][ec][ea][eb]"
            "AW[fa][fb][fc][fd][ad][bd][cd][dd][ed])");
        // Empty pocket inside Black is {ba(0,1), ca(0,2), da(0,3)} (Wait: `bb, cb, db` too? Fill `ba, ca, da` to leave `bb, cb, db` straight-3!)
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ba][ca][da][ea][ab][eb][ac][bc][cc][dc][ec]"
            "AW[fa][fb][fc][fd][ad][bd][cd][dd][ed])");
        // Straight-3 empty pocket = {bb, cb, db} -> `cb` is the unique vital symmetry center!
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("aa");
        prob.polarity = ProblemPolarity::kKill;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto focus = ScanFocusMovesDetailed(*ctx);
        ASSERT_TRUE(focus.has_value());
        ASSERT_FALSE(focus->empty());
        EXPECT_EQ((*focus)[0].move, MoveOrPass::from_coord(SgfCoord("cb")));
        EXPECT_NE((*focus)[0].features & kLocalSymmetryCenter, 0U);
        EXPECT_NE((*focus)[0].features & kEyeVitalNakade, 0U);
    }

    // 2. Throw-in / capture (`扑吃点`) in corner snapback
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ba][da][cb][cc][dc]"
            "AW[ab][bb])");
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("ba");
        prob.target_zone = MaskFromSgf({"aa", "ba", "ca"});
        prob.polarity = ProblemPolarity::kKill;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto focus = ScanFocusMovesDetailed(*ctx);
        ASSERT_TRUE(focus.has_value());
        ASSERT_FALSE(focus->empty());
        EXPECT_EQ((*focus)[0].move, MoveOrPass::from_coord(SgfCoord("ca")));
        EXPECT_NE((*focus)[0].features & (kCapturesAdjacentOpponent | kThrowInSacrifice), 0U);
    }

    // 3. 1st/2nd-line tiger's mouth (`一二路虎口急所`) & ko/PSK exclusion
    {
        // First/second-line corner tiger's mouth at `bb` (1,1) formed by Black `aa(0,0), ca(0,2), cb(1,2)` / opponent `bc(2,1)`:
        TsumegoProblem prob;
        prob.initial_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[W]"
            "AB[aa][ca][cb][ac]"
            "AW[da][db][dc][bc][ad][bd][cd][dd])");
        prob.to_play = Color::kWhite;
        prob.target_coord = SgfCoord("aa");
        prob.target_zone = MaskFromSgf({"aa", "ba", "ab", "bb"});
        prob.polarity = ProblemPolarity::kKill;

        const auto ctx = AnalyzeProblemF1(prob);
        ASSERT_TRUE(ctx.has_value());
        const auto focus = ScanFocusMovesDetailed(*ctx);
        ASSERT_TRUE(focus.has_value());
        const auto bb_it = std::find_if(focus->begin(), focus->end(), [](const FocusMoveCandidate& c) {
            return c.move == MoveOrPass::from_coord(SgfCoord("bb"));
        });
        ASSERT_NE(bb_it, focus->end());
        EXPECT_NE(bb_it->features & kTigerMouthFirstSecondLine, 0U);
    }

    // 4. Never emits `pass`, simple-ko-banned, or PSK-banned moves
    {
        const BoardState ko_base = BoardFromStones(
            {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
            {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
        TsumegoProblem ko_prob;
        ko_prob.history_origin = HistoryOrigin::kGameHistory;
        ko_prob.history_base_board = ko_base;
        ko_prob.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
        };
        ko_prob.initial_board = *PlayMove(ko_base, Color::kBlack, MoveOrPass::from_coord(Coord{5, 6}));
        ko_prob.to_play = Color::kWhite;
        ko_prob.polarity = ProblemPolarity::kKill;
        ko_prob.target_coord = Coord{5, 6};

        const auto ctx = AnalyzeProblemF1(ko_prob);
        ASSERT_TRUE(ctx.has_value());
        const auto moves = ScanFocusMoves(*ctx);
        ASSERT_TRUE(moves.has_value());
        for (const MoveOrPass m : *moves) {
            EXPECT_FALSE(m.is_pass());
            EXPECT_NE(m, MoveOrPass::from_coord(Coord{5, 5}));
        }
    }
}

} // namespace
