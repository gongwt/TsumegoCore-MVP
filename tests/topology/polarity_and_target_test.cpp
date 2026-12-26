#include <array>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "topology/topology_analyzer.hpp"

namespace {

using namespace tsumego::v1;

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

BitMask361 MaskFromSgf(std::initializer_list<std::string_view> coords) {
    BitMask361 mask;
    for (const std::string_view s : coords) {
        const auto c = ParseSgfCoord(s);
        EXPECT_TRUE(c.has_value()) << s;
        if (c.has_value()) {
            mask.set(*c);
        }
    }
    return mask;
}

Coord SgfCoord(std::string_view text) {
    const auto c = ParseSgfCoord(text);
    EXPECT_TRUE(c.has_value()) << text;
    return c.value_or(Coord{0, 0});
}

BoardState BoardFromRootSgf(std::string_view sgf, Color* out_to_play = nullptr) {
    const auto tree = ParseSgf(sgf);
    EXPECT_TRUE(tree.has_value()) << sgf;
    const auto setup = ExtractSgfRootSetup(*tree);
    EXPECT_TRUE(setup.has_value()) << sgf;
    if (out_to_play != nullptr && setup->player_to_move.has_value()) {
        *out_to_play = *setup->player_to_move;
    }
    return setup->board;
}

// Corner black shape enclosed by a solid white wall:
// `ac/bc` and `ca/da` are two separate black chains inside the corner; `cb` is kept empty here
// except in tests that connect them, or test joint target_coord + target_zone cleanly.
TsumegoProblem MakeSolidEnclosedCornerProblem(Color to_play) {
    TsumegoProblem prob;
    prob.initial_board = BoardFromRootSgf(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ca][da][cb][db][ac][bc][cc]"
        "AW[ea][eb][ec][ad][bd][cd][dd][ed])");
    prob.to_play = to_play;
    prob.history_origin = HistoryOrigin::kSetupPosition;
    prob.polarity = ProblemPolarity::kAuto;
    return prob;
}

TEST(PolarityAndTargetTest, BoardTopologyExtractsChainsEmptyRegionsAndRejectsCorruptBoards) {
    const BoardState board = BoardFromRootSgf(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ab][ac][bc][ca][da][db][dc][cc][fa][fb]"
        "AW[ea][eb][ec][ed][ad][bd][cd][dd])");
    const auto topo = AnalyzeBoardTopology(board);
    ASSERT_TRUE(topo.has_value());

    const ChainTopology* corner_chain = topo->chain_at(SgfCoord("aa"));
    ASSERT_NE(corner_chain, nullptr);
    EXPECT_EQ(corner_chain->color, Color::kBlack);
    EXPECT_EQ(corner_chain->stone_count, 9U);
    EXPECT_EQ(corner_chain->liberty_count, 3U); // ba, bb, cb
    EXPECT_TRUE(corner_chain->touches_board_edge);

    const ChainTopology* outer_chain = topo->chain_at(SgfCoord("fa"));
    ASSERT_NE(outer_chain, nullptr);
    EXPECT_EQ(outer_chain->color, Color::kBlack);
    EXPECT_EQ(outer_chain->stone_count, 2U);
    EXPECT_EQ(outer_chain->liberty_count, 3U); // ga, gb, fc

    const EmptyRegionTopology* pocket = topo->empty_region_at(SgfCoord("bb"));
    ASSERT_NE(pocket, nullptr);
    EXPECT_FALSE(pocket->is_open_exterior);
    EXPECT_TRUE(pocket->enclosed_by_black_only);
    EXPECT_EQ(pocket->point_count, 3U); // ba, bb, cb

    EXPECT_EQ(topo->chain_at(SgfCoord("ff")), nullptr);
    EXPECT_NE(topo->empty_region_at(SgfCoord("ff")), nullptr);
    EXPECT_TRUE(topo->empty_region_at(SgfCoord("ff"))->is_open_exterior);

    // Zero-liberty corrupt board rejected consistently
    const BoardState zero_lib = BoardFromStones({Coord{0, 0}}, {Coord{0, 1}, Coord{1, 0}});
    const auto bad_topo = AnalyzeBoardTopology(zero_lib);
    ASSERT_FALSE(bad_topo.has_value());
    EXPECT_EQ(bad_topo.error().stop_reason, StopReason::kInvalidProblemConfig);
    EXPECT_EQ(bad_topo.error().code, TopologyErrorCode::kInvalidBoardState);
}

TEST(PolarityAndTargetTest, InvalidTargetCoordTargetZoneAndDisjointJointTargetRejected) {
    // 1. target_coord pointing to an empty intersection -> kInvalidProblemConfig
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.target_coord = SgfCoord("aa"); // empty eye space
        const auto res = ResolveProblemTarget(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().code, TopologyErrorCode::kEmptyTargetCoord);
        EXPECT_EQ(res.error().detail.field, "target_coord");
    }

    // 2. target_coord out of 19x19 range -> kInvalidProblemConfig
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.target_coord = Coord{19, 0};
        const auto res = ResolveProblemTarget(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().code, TopologyErrorCode::kInvalidTargetCoord);
    }

    // 3. Empty or out-of-range target_zone -> kInvalidProblemConfig
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.target_zone = BitMask361{};
        const auto empty_res = ResolveProblemTarget(prob);
        ASSERT_FALSE(empty_res.has_value());
        EXPECT_EQ(empty_res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(empty_res.error().code, TopologyErrorCode::kInvalidTargetZone);

        BitMask361 stray;
        stray.set(SgfCoord("ca"));
        stray.words[5] |= (uint64_t{1} << 45U);
        prob.target_zone = stray;
        const auto oob_res = ResolveProblemTarget(prob);
        ASSERT_FALSE(oob_res.has_value());
        EXPECT_EQ(oob_res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(oob_res.error().code, TopologyErrorCode::kInvalidTargetZone);
    }

    // 4. Joint target_coord + target_zone where target_coord's chain is disjoint from target_zone -> kInvalidProblemConfig
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ca][da][ac][bc]"
            "AW[ea][eb][ad][bd][cd][cc][dc])");
        prob.to_play = Color::kBlack;
        prob.target_coord = SgfCoord("ac"); // chain is {ac, bc}
        prob.target_zone = MaskFromSgf({"ca", "da", "ea"}); // contains the separate {ca, da} chain, disjoint from {ac, bc}
        const auto res = ResolveProblemTarget(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().code, TopologyErrorCode::kDisjointTargetCoordAndZone);
    }

    // 5. Joint target_coord + target_zone intersecting via another stone of the SAME chain -> succeeds
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.target_coord = SgfCoord("ac");
        prob.target_zone = MaskFromSgf({"cc", "dc"}); // ac is not in zone, but cc (same 7-stone chain!) is
        const auto res = ResolveProblemTarget(prob);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->defender_color, Color::kBlack);
        EXPECT_EQ(res->resolved_polarity, ProblemPolarity::kLive);
        EXPECT_EQ(res->original_target_stones,
                  MaskFromSgf({"ca", "da", "cb", "db", "ac", "bc", "cc"}));
    }
}

TEST(PolarityAndTargetTest, MixedZoneSelectsOnlyTheUniquelyEnclosedGroup) {
    for (const Color player : {Color::kBlack, Color::kWhite}) {
        auto problem = MakeSolidEnclosedCornerProblem(player);
        problem.target_zone = MaskFromSgf({"cc", "cd"});
        problem.polarity = player == Color::kBlack ? ProblemPolarity::kLive : ProblemPolarity::kKill;
        const auto target = ResolveProblemTarget(problem);
        ASSERT_TRUE(target.has_value());
        EXPECT_EQ(target->defender_color, Color::kBlack);
        EXPECT_EQ(target->resolved_polarity, problem.polarity);
        EXPECT_EQ(target->target_zone, *problem.target_zone);
        EXPECT_EQ(target->original_target_stones, MaskFromSgf({"ca", "da", "cb", "db", "ac", "bc", "cc"}));
    }
}

TEST(PolarityAndTargetTest, SameTargetBlockResolvesLiveAndKillAndRejectsPolarityContradiction) {
    // Same shape: Black to play -> kLive; White to play -> kKill
    {
        const TsumegoProblem live_prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        const auto live_res = ResolveProblemTarget(live_prob);
        ASSERT_TRUE(live_res.has_value());
        EXPECT_EQ(live_res->defender_color, Color::kBlack);
        EXPECT_EQ(live_res->attacker_color, Color::kWhite);
        EXPECT_EQ(live_res->resolved_polarity, ProblemPolarity::kLive);
        EXPECT_EQ(live_res->original_target_stones,
                  MaskFromSgf({"ca", "da", "cb", "db", "ac", "bc", "cc"}));

        const TsumegoProblem kill_prob = MakeSolidEnclosedCornerProblem(Color::kWhite);
        const auto kill_res = ResolveProblemTarget(kill_prob);
        ASSERT_TRUE(kill_res.has_value());
        EXPECT_EQ(kill_res->defender_color, Color::kBlack);
        EXPECT_EQ(kill_res->attacker_color, Color::kWhite);
        EXPECT_EQ(kill_res->resolved_polarity, ProblemPolarity::kKill);
    }

    // Contradictory explicit polarity against target_coord / uniquely enclosed block -> kInvalidProblemConfig
    {
        TsumegoProblem bad_live = MakeSolidEnclosedCornerProblem(Color::kWhite);
        bad_live.target_coord = SgfCoord("ca"); // black is defender, white to_play => kill, NOT live
        bad_live.polarity = ProblemPolarity::kLive;
        const auto res1 = ResolveProblemTarget(bad_live);
        ASSERT_FALSE(res1.has_value());
        EXPECT_EQ(res1.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res1.error().code, TopologyErrorCode::kExplicitPolarityContradiction);

        TsumegoProblem bad_no_coord = MakeSolidEnclosedCornerProblem(Color::kWhite);
        bad_no_coord.polarity = ProblemPolarity::kLive;
        const auto res2 = ResolveProblemTarget(bad_no_coord);
        ASSERT_FALSE(res2.has_value());
        EXPECT_EQ(res2.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res2.error().code, TopologyErrorCode::kExplicitPolarityContradiction);
    }

    // Semi-open outer wall with one-space / knight's-move gaps (2 exterior liberties vs outer wall >= 5)
    {
        TsumegoProblem semi_open;
        semi_open.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ca][cb][cc][ac][bc]"
            "AW[da][ea][eb][ec][ad][bd][cd][dd][de][ee])");
        semi_open.to_play = Color::kWhite;
        semi_open.polarity = ProblemPolarity::kAuto;
        const auto res = ResolveProblemTarget(semi_open);
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->defender_color, Color::kBlack);
        EXPECT_EQ(res->resolved_polarity, ProblemPolarity::kKill);
        EXPECT_EQ(res->original_target_stones, MaskFromSgf({"ca", "cb", "cc", "ac", "bc"}));
    }

    // Zone-only empty corner under kLiveInZone + explicit polarity vs kKeepOriginalChain
    {
        TsumegoProblem empty_zone_prob;
        empty_zone_prob.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]AW[da][db][dc][ad][bd][cd][dd])");
        empty_zone_prob.to_play = Color::kBlack;
        empty_zone_prob.target_zone = MaskFromSgf({"aa", "ba", "ca", "ab", "bb", "cb", "ac", "bc", "cc"});
        empty_zone_prob.polarity = ProblemPolarity::kLive;
        empty_zone_prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        const auto ok_live_in_zone = ResolveProblemTarget(empty_zone_prob);
        ASSERT_TRUE(ok_live_in_zone.has_value());
        EXPECT_EQ(ok_live_in_zone->defender_color, Color::kBlack);
        EXPECT_TRUE(ok_live_in_zone->original_target_chain_masks.empty());

        empty_zone_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        const auto bad_keep = ResolveProblemTarget(empty_zone_prob);
        ASSERT_FALSE(bad_keep.has_value());
        EXPECT_EQ(bad_keep.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(bad_keep.error().code, TopologyErrorCode::kMissingOriginalChainForKeepSemantics);
    }
}

TEST(PolarityAndTargetTest, AutoPolarityRejectsDualTargetSemeaiAndUnclearPositionsAsAmbiguousGoal) {
    // 1. Mutual-enclosure semeai: White encloses Black inner group, and outer Black encloses White
    {
        TsumegoProblem semeai;
        semeai.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][ab][fb][fc][fd][fe][ae][be][ce][de][ee]"
            "AW[ca][cb][cc][ac][bc][dc][ec][ad][bd][cd][dd])");
        semeai.to_play = Color::kBlack;
        semeai.polarity = ProblemPolarity::kAuto;
        const auto res = ResolveProblemTarget(semeai);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
        EXPECT_EQ(res.error().code, TopologyErrorCode::kAmbiguousTargetOrPolarity);

        // Explicit target_coord resolves the semeai ambiguity cleanly
        semeai.target_coord = SgfCoord("aa");
        const auto resolved = ResolveProblemTarget(semeai);
        ASSERT_TRUE(resolved.has_value());
        EXPECT_EQ(resolved->defender_color, Color::kBlack);
        EXPECT_EQ(resolved->resolved_polarity, ProblemPolarity::kLive);

        semeai.target_coord = SgfCoord("ca");
        const auto resolved_w = ResolveProblemTarget(semeai);
        ASSERT_TRUE(resolved_w.has_value());
        EXPECT_EQ(resolved_w->defender_color, Color::kWhite);
        EXPECT_EQ(resolved_w->resolved_polarity, ProblemPolarity::kKill);
    }

    // 2. Low-liberty corner/edge mutual capturing race -> kAmbiguousGoal under kAuto
    {
        TsumegoProblem corner_semeai;
        corner_semeai.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][da][db][dc][dd][cd][bd][ad]"
            "AW[ca][bb][cb][ac][bc][cc])");
        corner_semeai.to_play = Color::kBlack;
        corner_semeai.polarity = ProblemPolarity::kAuto;
        const auto res = ResolveProblemTarget(corner_semeai);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
    }

    // 3. Two separate enclosed corner groups -> kAmbiguousGoal
    {
        TsumegoProblem two_corners;
        two_corners.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][sa]"
            "AW[ba][bb][ac][bc][qa][rb][sb])");
        two_corners.to_play = Color::kBlack;
        two_corners.polarity = ProblemPolarity::kAuto;
        const auto res = ResolveProblemTarget(two_corners);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
    }

    // 4. Open / unclear board (e.g. two loose stones, or empty board, or target_zone with 2 unrelated groups) -> kAmbiguousGoal
    {
        TsumegoProblem loose;
        loose.initial_board = BoardFromRootSgf("(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[dp])");
        loose.to_play = Color::kBlack;
        loose.polarity = ProblemPolarity::kAuto;
        const auto res_loose = ResolveProblemTarget(loose);
        ASSERT_FALSE(res_loose.has_value());
        EXPECT_EQ(res_loose.error().stop_reason, StopReason::kAmbiguousGoal);

        TsumegoProblem dual_in_zone;
        dual_in_zone.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ee])");
        dual_in_zone.to_play = Color::kBlack;
        dual_in_zone.polarity = ProblemPolarity::kAuto;
        dual_in_zone.target_zone = MaskFromSgf({"aa", "ba", "ab", "ee", "fe", "ef"});
        const auto res_dual_zone = ResolveProblemTarget(dual_in_zone);
        ASSERT_FALSE(res_dual_zone.has_value());
        EXPECT_EQ(res_dual_zone.error().stop_reason, StopReason::kAmbiguousGoal);
    }
}

TEST(PolarityAndTargetTest, ObjectiveModeAndAcceptableStatusesMaskValidation) {
    TsumegoProblem base = MakeSolidEnclosedCornerProblem(Color::kBlack);
    base.objective_mode = QueryObjectiveMode::kFindSatisfyingMove;

    // Valid subset: at least ko
    base.acceptable_statuses =
        ToStatusBit(LifeStatus::kUnconditionalAlive) |
        ToStatusBit(LifeStatus::kDefenderFavorableKo);
    EXPECT_TRUE(ResolveProblemTarget(base).has_value());

    // Invalid: empty mask
    base.acceptable_statuses = 0U;
    auto err_empty = ResolveProblemTarget(base);
    ASSERT_FALSE(err_empty.has_value());
    EXPECT_EQ(err_empty.error().stop_reason, StopReason::kInvalidProblemConfig);
    EXPECT_EQ(err_empty.error().code, TopologyErrorCode::kInvalidAcceptableStatuses);

    // Invalid: includes kUnknown bit (bit 0)
    base.acceptable_statuses =
        ToStatusBit(LifeStatus::kUnconditionalAlive) | ToStatusBit(LifeStatus::kUnknown);
    auto err_unknown = ResolveProblemTarget(base);
    ASSERT_FALSE(err_unknown.has_value());
    EXPECT_EQ(err_unknown.error().stop_reason, StopReason::kInvalidProblemConfig);

    // Invalid: undefined high bits (bit 7)
    base.acceptable_statuses = static_cast<LifeStatusMask>(0x80U);
    auto err_high = ResolveProblemTarget(base);
    ASSERT_FALSE(err_high.has_value());
    EXPECT_EQ(err_high.error().stop_reason, StopReason::kInvalidProblemConfig);

    // Invalid: kFindBestStatus with non-zero acceptable_statuses
    base.objective_mode = QueryObjectiveMode::kFindBestStatus;
    base.acceptable_statuses = ToStatusBit(LifeStatus::kUnconditionalAlive);
    auto err_best_non_zero = ResolveProblemTarget(base);
    ASSERT_FALSE(err_best_non_zero.has_value());
    EXPECT_EQ(err_best_non_zero.error().stop_reason, StopReason::kInvalidProblemConfig);
}

TEST(PolarityAndTargetTest, KeepOriginalChainDetectsSnapbackReoccupationAsNewChainWhileLiveInZoneAcceptsIt) {
    // Classic corner snapback fixture:
    // Black target at a19 (aa) in atari, surrounded by white a18 (ab) & b19 (ba),
    // while white's corner group (ba, ca, bb) itself is in atari against outer black stones (da, cb, ac, bc)!
    // Sequence:
    //   1. White captures at b18? Wait: let's have White capture target aa FIRST via ba/ab setup?
    // Even simpler: White already has (1,0)=ab and (0,1)=ba leaving a19 (aa) only NO liberties if ba & ab?
    // Let's set Black target at b19 (ba) + white at aa? Wait:
    // Setup where Black target = single stone at `ba` `(0,1)`:
    //   Neighbors of ba `(0,1)`: aa `(0,0)` [EMPTY - only liberty of ba!], ca `(0,2)` [White], bb `(1,1)` [White].
    //   White wall `{ca, cb, bb}` has liberties? Let's surround White `{ca, bb}` with Black `{da, db, cc, bc, ac}` so `{ca, bb}` only has liberty at `aa` `(0,0)`?
    //   Wait: if `aa` `(0,0)` is empty:
    //   White `{bb}` at `(1,1)` and `{ca}` at `(0,2)` are diagonal, or connect through `cb` `(1,2)` -> `{ca, cb, bb}` is one chain!
    //   Neighbors of `{ca, cb, bb}`: ba `(0,1)` [Black], ab `(1,0)` [Black], ac `(2,0)`? Wait: `(1,0)` is neighbor of `bb`!
    //   Let's check liberties of White `{ca, cb, bb}` when surrounded by:
    //     Black `{ba}` at `(0,1)` (which has liberty ONLY at `aa` `(0,0)`!)
    //     Black `{da, db, dc, cc, bc, ab}`!
    //   Let's verify neighbors of White `{ca, cb, bb}` = `{(0,2), (1,2), (1,1)}`:
    //     - ca `(0,2)`: (0,1)=ba [B], (0,3)=da [B], (1,2)=cb [W]
    //     - cb `(1,2)`: (0,2)=ca [W], (1,3)=db [B], (2,2)=cc [B], (1,1)=bb [W]
    //     - bb `(1,1)`: (0,1)=ba [B], (1,2)=cb [W], (2,1)=bc [B], (1,0)=ab [B]
    //   So White `{ca, cb, bb}` has 0 empty liberties? Wait — it needs >= 1 liberty at start!
    //   Give White 1 liberty at `eb` `(1,4)`? Wait: if White has 1 liberty at `eb` `(1,4)`? No, wait: if `ba` `(0,1)` is captured by White playing at `aa` `(0,0)`, then:
    //     - White `aa` `(0,0)` connects to nothing initially (`(0,1)` was `ba` which is captured! Wait: `(1,0)=ab` is Black!). So White `aa` has 1 liberty at `ba` `(0,1)`!
    //     - Then Black snaps back at `ba` `(0,1)` capturing White `aa` `(0,0)`!
    //   Let's verify BEFORE White plays `aa` `(0,0)`:
    //     - Black target chain = `{ba}` at `(0,1)`. Its neighbors are `(0,0)=aa` [EMPTY -> 1 liberty!], `(0,2)=ca` [W], `(1,1)=bb` [W].
    //     - `{ca, cb, bb}` needs >= 1 liberty before White plays `aa`! Let `(1,3)=db` be EMPTY -> no, we want `{aa}` capture to stay in atari, so let `{ca, cb, bb}` have 1 liberty at `dc` `(2,3)`? No, we want Black capturing at `ba` `(0,1)` ONLY captures `aa`, OR captures `{aa}` leaving `ba` in its own new chain!
    //   Even simpler! We want `aa` `(0,0)` to capture `ba` `(0,1)`:
    //   Setup:
    //     - Black target = `ba` `(0,1)`.
    //     - White `{ca, bb}` (2 separate chains, each with plenty of outside liberties so White isn't in zero-liberty). Wait: `(0,0)=aa` is empty; `(1,0)=ab` is Black `{ab, ac, bc}` with extra liberties; White plays `aa` `(0,0)` -> captures Black target `ba` `(0,1)`, leaving White `aa` at `(0,0)` with ONLY ONE liberty at `(0,1)=ba` (because `(1,0)=ab` is Black)!
    //     - Then Black plays `ba` `(0,1)` -> captures White `aa` `(0,0)` (snapback recapture onto another spot, OR wait: what if Black plays back onto `ba` `(0,1)`, the EXACT original `target_coord`? YES!).
    //   Wait: verify Ko rule! When White plays `aa` `(0,0)` and captures 1 stone `ba` `(0,1)`:
    //     - White played a single stone `aa`, `captured_count == 1` (`ba`), AND after capture does `aa` have 1 liberty (`ba`) surrounded by Black `ab` and `bb`? Wait: `(1,0)` is Black `ab` (`!= White`), `(0,1)` is EMPTY (`ba`), so `aa` IS a 1-stone White chain in atari!
    //     - Under Simple Ko rule, Black cannot immediately recapture `ba` if that was ko! So to make snapback (non-ko!) legal immediately:
    //       1. Either `ba` has 2 stones (e.g. target is `{aa, ba}` `(0,0),(0,1)` and White plays `(0,2)=ca`? No, `{aa, ba}` captured means 2 stones captured -> NOT ko!), OR
    //       2. Or White connects? No, easiest: **Black target chain has 2 stones `{aa, ba}` (`(0,0), (0,1)`)**, with 1 liberty at `ca` `(0,2)`, and White wall around `(1,0), (1,1), (0,3)` (with `(1,2)=cb` White, wait — let's put White at `(1,0)=ab`? No, put White `{ab, bb}` with liberties elsewhere, and `(1,2)=cb` Empty or Black!).
    //   Let's check this 2-stone snapback:
    //     - Black target chain = `{aa, ba}` (`(0,0), (0,1)`).
    //     - White stones = `{ab, bb, da, db, eb}` (`(1,0), (1,1), (0,3), (1,3), (1,4)`). Notice `{ca}` `(0,2)` is EMPTY -> `{aa, ba}` has 1 liberty (`ca`).
    //     - Black also has `{ac, bc, cc, dc}` (`(2,0), (2,1), (2,2), (2,3)`) and `{cb}` `(1,2)`? No, leave `(1,2)=cb` BLACK? Wait: if `(1,2)=cb` is Black, then White `ca` `(0,2)` has 0 liberties once `(0,0),(0,1)` are captured? Wait: `(0,0)` and `(0,1)` BOTH become empty, so White `ca` has `(0,1)=ba` as liberty AND `aa` `(0,0)` is empty!Wait: `ca` `(0,2)` only borders `ba` `(0,1)`, `da` `(0,3)` [W], and `cb` `(1,2)` [B]! So `ca` has ONLY 1 liberty (`ba`) -> White `ca` is in atari with `ba` as its sole liberty!
    //     - AND because `{aa, ba}` has **2** stones, White playing `ca` captures 2 stones (`captured_count == 2`), so it is NOT simple ko! Black can IMMEDIATELY play back at `ba` `(0,1)` (onto the original target_coord!) and capture White `ca` `(0,2)`!
    //     - And verify White `{ab, bb}` and `{da, db, eb}` have plenty of liberties (`ea` `(0,4)`, `ec` `(2,4)` etc.). Let's check `(1,0)=ab, (1,1)=bb` liberties: `(2,0)=ac [B], (2,1)=bc [B], (1,2)=cb [B]` -> wait `(1,0),(1,1)` would have 0 liberties if `(2,0),(2,1),(1,2)` are Black and `(0,0),(0,1)` are Black!
    //     Aha! Just leave `(2,0)=ac` EMPTY or let `(2,0)` open out -> White `{ab, bb}` has 2+ liberties `(2,0), (2,1)`. Wait: Black doesn't even need `{ac, bc, cc, dc}`! Only Black `{cb}` (`(1,2)`) connected to `(2,2)=cc, (2,3)=dc, (2,4)=ec`... Wait `(1,2)=cb` has neighbor `(1,1)=bb [W]` and `(1,3)=db [W]` and `(2,2)=cc [B]` -> `{cb, cc, dc}` has plenty of liberties!
    //     Let's check every chain's liberties before Move 1 on this clean board:
    //       Black target: `{aa, ba}` -> lib `ca` (1 lib)
    //       Black shield: `{cb, cc, dc}` -> libs `ca`, `ec`, `dd`, `bc`, etc. (many libs)
    //       White A: `{ab, bb}` -> libs `ac`, `bc` (2 libs)
    //       White B: `{da, db, eb}` -> libs `ea`, `ec`, `fb` (3+ libs)
    //     Move 1: White plays `ca` `(0,2)`:
    //       - Captures Black `{aa, ba}` (2 stones)!
    //       - Neighbors of White `ca` `(0,2)`: `ba` `(0,1)` [EMPTY!], `da` `(0,3)` [W -> connects to `{da, db, eb}`! Wait: if `ca` connects to `da`, it won't be in atari!].
    //     Aha!! Make `(0,3)=da` **BLACK**, not White!
    //     Look how clean that is:
    //       Black `{da, db}`? Just `(0,3)=da` connected to `{ea, eb}` or open at `db` `(1,3)` [EMPTY]!
    //       Let's re-verify `(0,3)=da` [Black], `(1,2)=cb` [Black], `(2,2)=cc` [Black], `(2,3)=dc` [Black]:
    //       White plays `ca` `(0,2)`:
    //         Neighbors of `ca`: `ba` `(0,1)` [just emptied -> EMPTY!], `da` `(0,3)` [Black], `cb` `(1,2)` [Black].
    //         So White `ca` has **1 liberty** (`ba`) and is legal (not suicide because it captures `{aa, ba}`)!
    //       Wait: check Black `{da}` liberty: `(0,4)=ea` [EMPTY], `(1,3)=db` [EMPTY] -> plenty!
    //       Check Black `{cb, cc, dc}` liberties: `ec`, `bc`, `db` -> plenty!
    //     Move 2: Black immediately plays `ba` `(0,1)` (the original `target_coord`!):
    //       - Captures White `ca` `(0,2)` (`captured_count == 1`).
    //       - Is `ba` legal? Yes, captures `ca` -> `ba` now has liberties `aa` and `ca`!
    //   BINGO! That's a 100% textbook legal 2-stone snapback recapture onto `ba`!

    const BoardState board = BoardFromRootSgf(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][da][cb][cc][dc]"
        "AW[ab][bb])");

    TsumegoProblem prob_keep;
    prob_keep.initial_board = board;
    prob_keep.to_play = Color::kWhite;
    prob_keep.polarity = ProblemPolarity::kKill;
    prob_keep.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob_keep.target_coord = SgfCoord("ba");
    prob_keep.target_zone = MaskFromSgf({"aa", "ba", "ca"});

    const auto target_keep = ResolveProblemTarget(prob_keep);
    ASSERT_TRUE(target_keep.has_value());
    EXPECT_EQ(target_keep->original_target_stones, MaskFromSgf({"aa", "ba"}));

    auto tracker_keep = SurvivalTracker::create(
        *BoardHistory::from_setup(board, prob_keep.to_play), *target_keep);
    ASSERT_TRUE(tracker_keep.has_value());

    // Same setup with kLiveInZone
    TsumegoProblem prob_zone = prob_keep;
    prob_zone.survival_semantics = SurvivalSemantics::kLiveInZone;
    const auto target_zone = ResolveProblemTarget(prob_zone);
    ASSERT_TRUE(target_zone.has_value());
    auto tracker_zone = SurvivalTracker::create(
        *BoardHistory::from_setup(board, prob_zone.to_play), *target_zone);
    ASSERT_TRUE(tracker_zone.has_value());

    // Initial state: original chain intact
    EXPECT_TRUE(tracker_keep->snapshot().all_original_chains_surviving);
    EXPECT_FALSE(tracker_keep->snapshot().all_original_chains_captured);

    // Move 1: White captures original chain {aa, ba} at ca
    ASSERT_TRUE(tracker_keep->play(Color::kWhite, MoveOrPass::from_coord(SgfCoord("ca"))).has_value());
    ASSERT_TRUE(tracker_zone->play(Color::kWhite, MoveOrPass::from_coord(SgfCoord("ca"))).has_value());

    const auto snap1_keep = tracker_keep->snapshot();
    EXPECT_TRUE(snap1_keep.all_original_chains_captured);
    EXPECT_TRUE(snap1_keep.surviving_original_stones.empty());
    EXPECT_EQ(snap1_keep.captured_original_stones, MaskFromSgf({"aa", "ba"}));
    EXPECT_TRUE(snap1_keep.active_witness_chains.empty());

    // Move 2: Black snaps back at exact original target_coord `ba`!
    ASSERT_TRUE(tracker_keep->play(Color::kBlack, MoveOrPass::from_coord(SgfCoord("ba"))).has_value());
    ASSERT_TRUE(tracker_zone->play(Color::kBlack, MoveOrPass::from_coord(SgfCoord("ba"))).has_value());

    const auto snap2_keep = tracker_keep->snapshot();
    EXPECT_TRUE(snap2_keep.all_original_chains_captured); // Original chain stayed captured!
    EXPECT_TRUE(snap2_keep.surviving_original_stones.empty());
    EXPECT_TRUE(snap2_keep.current_original_carrier_chains.empty());
    EXPECT_TRUE(snap2_keep.active_witness_chains.empty());
    EXPECT_EQ(snap2_keep.reoccupied_original_coords, MaskFromSgf({"ba"})); // Recognized as NEW chain!

    const auto snap2_zone = tracker_zone->snapshot();
    EXPECT_TRUE(snap2_zone.all_original_chains_captured);
    EXPECT_EQ(snap2_zone.reoccupied_original_coords, MaskFromSgf({"ba"}));
    ASSERT_EQ(snap2_zone.active_witness_chains.size(), 1U); // Valid witness under kLiveInZone
    EXPECT_EQ(snap2_zone.active_witness_chains[0], MaskFromSgf({"ba"}));
    EXPECT_EQ(snap2_zone.in_zone_witness_coords, MaskFromSgf({"ba"}));
}

TEST(PolarityAndTargetTest, KeepOriginalChainPreservesIdentityAcrossFriendlyMerge) {
    // Black target at aa (2 stones aa, ba) connects to friend db via ca
    const BoardState board = BoardFromRootSgf(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ba][da][ea]"
        "AW[ab][bb][cb])");
    TsumegoProblem prob;
    prob.initial_board = board;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    prob.target_coord = SgfCoord("aa");

    const auto target = ResolveProblemTarget(prob);
    ASSERT_TRUE(target.has_value());
    auto tracker = SurvivalTracker::create(
        *BoardHistory::from_setup(board, prob.to_play), *target);
    ASSERT_TRUE(tracker.has_value());

    // Black plays ca connecting {aa, ba} with {da, ea}
    ASSERT_TRUE(tracker->play(Color::kBlack, MoveOrPass::from_coord(SgfCoord("ca"))).has_value());
    const auto snap = tracker->snapshot();
    EXPECT_TRUE(snap.all_original_chains_surviving);
    EXPECT_FALSE(snap.all_original_chains_captured);
    ASSERT_EQ(snap.active_witness_chains.size(), 1U);
    EXPECT_EQ(snap.active_witness_chains[0], MaskFromSgf({"aa", "ba", "ca", "da", "ea"}));
}

TEST(PolarityAndTargetTest, LiveInZoneExcludesPreExistingUnrelatedAliveGroupsAndTracksExternalConnection) {
    // Corner target at aa (enclosed partially inside zone),
    // plus an unrelated pre-existing two-eye Black group on the right side (pa, qa, ra, sa, pb, rb, sb),
    // plus an external alive group on the top-left side at (ea..ja) reachable in 1 move from target_zone (da).
    // Even if target_zone overlaps part of the unrelated right-side alive group (pa),
    // pa must NOT be treated as a witness unless connected via target or zone play!
    const BoardState board = BoardFromRootSgf(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[aa][ea][fa][ga][ha][eb][gb][hb][pa][qa][ra][sa][pb][rb][sb]"
        "AW[ba][bb][ac][db][fb][cb])");

    TsumegoProblem prob;
    prob.initial_board = board;
    prob.to_play = Color::kBlack;
    prob.polarity = ProblemPolarity::kLive;
    prob.survival_semantics = SurvivalSemantics::kLiveInZone;
    prob.target_coord = SgfCoord("aa");
    prob.target_zone = MaskFromSgf({"aa", "ab", "ca", "da", "pa"}); // Intentionally overlaps unrelated pa!

    const auto target = ResolveProblemTarget(prob);
    ASSERT_TRUE(target.has_value());
    auto tracker = SurvivalTracker::create(
        *BoardHistory::from_setup(board, prob.to_play), *target);
    ASSERT_TRUE(tracker.has_value());

    const auto snap0 = tracker->snapshot();
    ASSERT_EQ(snap0.attributed_zone_witness_chains.size(), 1U);
    EXPECT_EQ(snap0.attributed_zone_witness_chains[0], MaskFromSgf({"aa"}));
    EXPECT_EQ(snap0.unattributed_defender_stones_in_zone, MaskFromSgf({"pa"}));
    // Unrelated external alive group {ea..hb} and {pa..sb} are NOT in witness chains
    EXPECT_FALSE(snap0.active_witness_stones.test(SgfCoord("ea")));
    EXPECT_FALSE(snap0.active_witness_stones.test(SgfCoord("pa")));

    // Defender connects target_zone (at da) out to the external alive group {ea..hb}:
    // After playing ca (connecting aa to da?) - let's have Black play da inside target_zone!
    ASSERT_TRUE(tracker->play(Color::kBlack, MoveOrPass::from_coord(SgfCoord("da"))).has_value());
    const auto snap1 = tracker->snapshot();
    // Now da joined {ea, fa, ga, ha, eb, gb, hb}, which IS attributed as a witness!
    EXPECT_TRUE(snap1.active_witness_stones.test(SgfCoord("ea")));
    EXPECT_TRUE(snap1.active_witness_stones.test(SgfCoord("da")));
    // Still excludes unrelated {pa..sb}!
    EXPECT_FALSE(snap1.active_witness_stones.test(SgfCoord("pa")));
    EXPECT_EQ(snap1.unattributed_defender_stones_in_zone, MaskFromSgf({"pa"}));
}

TEST(PolarityAndTargetTest, AnalyzeProblemF1AdjudicatesConcurrentErrorsByStopReasonPriority) {
    // Case 1: kGameHistory valid + unique enclosed target -> full context returned cleanly
    {
        TsumegoProblem ok = MakeSolidEnclosedCornerProblem(Color::kBlack);
        const BoardState after_b = *PlayMove(ok.initial_board, Color::kBlack, MoveOrPass::from_coord(SgfCoord("ba")));
        ok.history_base_board = ok.initial_board;
        ok.initial_board = after_b;
        ok.to_play = Color::kWhite;
        ok.history_origin = HistoryOrigin::kGameHistory;
        ok.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(SgfCoord("ba"))},
        };

        const auto ctx = AnalyzeProblemF1(ok);
        ASSERT_TRUE(ctx.has_value());
        EXPECT_EQ(ctx->history.history_assumption, HistoryAssumption::kVerifiedHistory);
        EXPECT_EQ(ctx->target.resolved_polarity, ProblemPolarity::kKill);
        EXPECT_EQ(ctx->target.defender_color, Color::kBlack);
    }

    // Case 2: kInvalidProblemConfig (11) > kInvalidHistory (10)
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.history_origin = HistoryOrigin::kGameHistory; // missing pre_moves -> kInvalidHistory (10)
        prob.target_coord = SgfCoord("aa"); // empty point -> kInvalidProblemConfig (11)
        const auto res = AnalyzeProblemF1(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // Case 3: kInvalidHistory (10) > kAmbiguousGoal (9)
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromRootSgf("(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[dp])");
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kAuto; // -> kAmbiguousGoal (9)
        prob.history_origin = HistoryOrigin::kGameHistory; // missing pre_moves -> kInvalidHistory (10)
        const auto res = AnalyzeProblemF1(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }

    // Case 4: kAmbiguousGoal (9) > kIncompleteHistory (8) — must preserve kIncompleteKoOnly
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromRootSgf("(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[dp])");
        prob.to_play = Color::kBlack;
        prob.polarity = ProblemPolarity::kAuto; // -> kAmbiguousGoal (9)
        prob.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        prob.initial_ko_point = SgfCoord("aa"); // valid ko point -> kIncompleteHistory (8) + kIncompleteKoOnly
        const auto res = AnalyzeProblemF1(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
        EXPECT_EQ(res.error().history_assumption, HistoryAssumption::kIncompleteKoOnly);
    }

    // Case 5: kInvalidProblemConfig (11) > kIncompleteHistory (8) — also preserves kIncompleteKoOnly
    {
        TsumegoProblem prob = MakeSolidEnclosedCornerProblem(Color::kBlack);
        prob.target_coord = SgfCoord("aa"); // empty point -> kInvalidProblemConfig (11)
        prob.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        prob.initial_ko_point = SgfCoord("ba"); // valid ko point -> kIncompleteKoOnly
        const auto res = AnalyzeProblemF1(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().history_assumption, HistoryAssumption::kIncompleteKoOnly);
    }

    // Case 6: Valid kGameHistory + kAmbiguousGoal -> kAmbiguousGoal + preserves kVerifiedHistory
    {
        TsumegoProblem prob;
        prob.history_base_board = BoardFromRootSgf("(;FF[4]GM[1]SZ[19]PL[B]AB[dd])");
        prob.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(SgfCoord("dp"))},
        };
        prob.initial_board = *PlayMove(*prob.history_base_board, Color::kBlack, MoveOrPass::from_coord(SgfCoord("dp")));
        prob.to_play = Color::kWhite;
        prob.polarity = ProblemPolarity::kAuto;
        prob.history_origin = HistoryOrigin::kGameHistory;
        const auto res = AnalyzeProblemF1(prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
        EXPECT_EQ(res.error().history_assumption, HistoryAssumption::kVerifiedHistory);
    }
}

TEST(PolarityAndTargetTest, SurvivalTrackerRejectsSimpleKoAndSuperkoRecapturesAndAcceptsLegalHistoryControl) {
    // Black (5,6) captures White (5,5) from base board where (5,5) is occupied by White.
    // Problem initial_board omits simple_ko_point, expecting AnalyzeProblemF1 to synchronize it from history.
    const BoardState ko_base = BoardFromStones(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
    BoardState end_layout_without_ko =
        *PlayMove(ko_base, Color::kBlack, MoveOrPass::from_coord(Coord{5, 6}));
    ASSERT_EQ(end_layout_without_ko.simple_ko_point, (Coord{5, 5}));
    end_layout_without_ko.simple_ko_point.reset();

    TsumegoProblem ko_prob;
    ko_prob.history_origin = HistoryOrigin::kGameHistory;
    ko_prob.history_base_board = ko_base;
    ko_prob.pre_moves = {
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
    };
    ko_prob.initial_board = end_layout_without_ko;
    ko_prob.to_play = Color::kWhite;
    ko_prob.polarity = ProblemPolarity::kKill;
    ko_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
    ko_prob.target_coord = Coord{5, 6};

    const auto ctx_res = AnalyzeProblemF1(ko_prob);
    ASSERT_TRUE(ctx_res.has_value());
    ResolvedProblemContext ctx = *ctx_res;

    // Verified history ko point propagates into history, topology, and survival tracker root board
    EXPECT_EQ(ctx.history.history.board().simple_ko_point, (Coord{5, 5}));
    EXPECT_EQ(ctx.topology.board.simple_ko_point, (Coord{5, 5}));
    EXPECT_EQ(ctx.survival_tracker.board().simple_ko_point, (Coord{5, 5}));
    EXPECT_FALSE(ctx.survival_tracker.is_legal(MoveOrPass::from_coord(Coord{5, 5})));

    // 1. Immediate simple-ko recapture by White at (5,5) must fail without changing tracker state
    const auto ko_recapture =
        ctx.survival_tracker.play(Color::kWhite, MoveOrPass::from_coord(Coord{5, 5}));
    ASSERT_FALSE(ko_recapture.has_value());
    EXPECT_EQ(ko_recapture.error().code, TopologyErrorCode::kIllegalMove);
    EXPECT_FALSE(ctx.survival_tracker.snapshot().all_original_chains_captured);
    EXPECT_EQ(ctx.survival_tracker.snapshot().surviving_original_stones,
              SinglePointMask(Coord{5, 6}));

    // 2. After White pass + Black pass, simple_ko_point clears, yet chinese-ogs PSK still forbids (5,5)
    ASSERT_TRUE(ctx.survival_tracker.play(Color::kWhite, MoveOrPass::pass()).has_value());
    ASSERT_TRUE(ctx.survival_tracker.play(Color::kBlack, MoveOrPass::pass()).has_value());
    EXPECT_EQ(ctx.survival_tracker.board().simple_ko_point, std::nullopt);
    EXPECT_FALSE(ctx.survival_tracker.is_legal(MoveOrPass::from_coord(Coord{5, 5})));
    EXPECT_TRUE(ctx.survival_tracker.history().is_superko_banned(Coord{5, 5}));

    const auto psk_recapture =
        ctx.survival_tracker.play(Color::kWhite, MoveOrPass::from_coord(Coord{5, 5}));
    ASSERT_FALSE(psk_recapture.has_value());
    EXPECT_EQ(psk_recapture.error().code, TopologyErrorCode::kIllegalMove);
    EXPECT_FALSE(ctx.survival_tracker.snapshot().all_original_chains_captured);
    EXPECT_EQ(ctx.survival_tracker.snapshot().surviving_original_stones,
              SinglePointMask(Coord{5, 6}));

    // 3. Positive control: identical stone layout reached from a history where (5,5) was NOT a visited layout
    // allows White (5,5) and updates all_original_chains_captured == true.
    const BoardState non_ko_base = BoardFromStones(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
        {Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
    TsumegoProblem allowed_prob = ko_prob;
    allowed_prob.history_base_board = non_ko_base;
    // pre_moves: Black plays (5,6) onto empty (5,6) without capturing -> no simple ko and (5,5) layout unvisited
    const auto allowed_ctx_res = AnalyzeProblemF1(allowed_prob);
    ASSERT_TRUE(allowed_ctx_res.has_value());
    ResolvedProblemContext allowed_ctx = *allowed_ctx_res;

    EXPECT_EQ(allowed_ctx.survival_tracker.board().simple_ko_point, std::nullopt);
    EXPECT_TRUE(allowed_ctx.survival_tracker.is_legal(MoveOrPass::from_coord(Coord{5, 5})));
    const auto allowed_capture =
        allowed_ctx.survival_tracker.play(Color::kWhite, MoveOrPass::from_coord(Coord{5, 5}));
    ASSERT_TRUE(allowed_capture.has_value());
    EXPECT_EQ(allowed_capture->captured_count, 1U);
    EXPECT_TRUE(allowed_ctx.survival_tracker.snapshot().all_original_chains_captured);
    EXPECT_TRUE(allowed_ctx.survival_tracker.snapshot().surviving_original_stones.empty());
}

TEST(PolarityAndTargetTest, ExplicitPolarityDoesNotSelectUnenclosedOrDualTargetsWithoutTargetCoord) {
    // Scenario 1: Exact user repro — Black to play, only B (3,3) and W (15,15),
    // single target_zone covering both stones, no target_coord.
    // Explicit kLive / kKill must NOT select a target for the problem; all three return kAmbiguousGoal.
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromStones({Coord{3, 3}}, {Coord{15, 15}});
        prob.to_play = Color::kBlack;
        prob.target_zone.emplace();
        prob.target_zone->set(Coord{3, 3});
        prob.target_zone->set(Coord{15, 15});
        prob.target_zone->set(Coord{3, 4});
        prob.target_zone->set(Coord{15, 14});

        for (const ProblemPolarity pol :
             std::array<ProblemPolarity, 3>{ProblemPolarity::kAuto, ProblemPolarity::kLive, ProblemPolarity::kKill}) {
            prob.polarity = pol;
            const auto res = ResolveProblemTarget(prob);
            ASSERT_FALSE(res.has_value());
            EXPECT_EQ(res.error().stop_reason, StopReason::kAmbiguousGoal);
        }

        // Positive control: adding target_coord identifies the target first, then validates polarity
        prob.target_coord = Coord{3, 3};
        prob.polarity = ProblemPolarity::kAuto;
        const auto auto_b = ResolveProblemTarget(prob);
        ASSERT_TRUE(auto_b.has_value());
        EXPECT_EQ(auto_b->defender_color, Color::kBlack);
        EXPECT_EQ(auto_b->resolved_polarity, ProblemPolarity::kLive);

        prob.polarity = ProblemPolarity::kLive;
        EXPECT_TRUE(ResolveProblemTarget(prob).has_value());

        prob.polarity = ProblemPolarity::kKill;
        const auto bad_b_kill = ResolveProblemTarget(prob);
        ASSERT_FALSE(bad_b_kill.has_value());
        EXPECT_EQ(bad_b_kill.error().stop_reason, StopReason::kInvalidProblemConfig);

        prob.target_coord = Coord{15, 15};
        prob.polarity = ProblemPolarity::kKill;
        const auto kill_w = ResolveProblemTarget(prob);
        ASSERT_TRUE(kill_w.has_value());
        EXPECT_EQ(kill_w->defender_color, Color::kWhite);
        EXPECT_EQ(kill_w->resolved_polarity, ProblemPolarity::kKill);
    }

    // Scenario 2: Dual-target semeai inside target_zone (and without target_zone) must stay kAmbiguousGoal
    // under kAuto, kLive, and kKill until target_coord is specified.
    {
        TsumegoProblem semeai;
        semeai.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[aa][ba][da][db][dc][dd][cd][bd][ad]"
            "AW[ca][bb][cb][ac][bc][cc])");
        semeai.to_play = Color::kBlack;

        for (const ProblemPolarity pol :
             std::array<ProblemPolarity, 3>{ProblemPolarity::kAuto, ProblemPolarity::kLive, ProblemPolarity::kKill}) {
            semeai.polarity = pol;
            semeai.target_zone.reset();
            const auto res_no_zone = ResolveProblemTarget(semeai);
            ASSERT_FALSE(res_no_zone.has_value());
            EXPECT_EQ(res_no_zone.error().stop_reason, StopReason::kAmbiguousGoal);

            semeai.target_zone = MaskFromSgf({"aa", "ba", "ca", "bb", "cb"});
            const auto res_with_zone = ResolveProblemTarget(semeai);
            ASSERT_FALSE(res_with_zone.has_value());
            EXPECT_EQ(res_with_zone.error().stop_reason, StopReason::kAmbiguousGoal);
        }

        // Positive control with explicit target_coord
        semeai.target_zone = MaskFromSgf({"aa", "ba", "ca", "bb", "cb"});
        semeai.target_coord = SgfCoord("ca");
        semeai.polarity = ProblemPolarity::kKill;
        const auto disambiguated = ResolveProblemTarget(semeai);
        ASSERT_TRUE(disambiguated.has_value());
        EXPECT_EQ(disambiguated->defender_color, Color::kWhite);
        EXPECT_EQ(disambiguated->resolved_polarity, ProblemPolarity::kKill);
    }
}

TEST(PolarityAndTargetTest, EmptyZoneAndEmptyBoardKeepOriginalChainReturnInvalidProblemConfigEvenUnderAuto) {
    // Non-empty target_zone containing only empty intersections
    {
        TsumegoProblem prob;
        prob.initial_board = BoardFromRootSgf(
            "(;FF[4]GM[1]SZ[19]PL[B]AW[da][db][dc][ad][bd][cd][dd])");
        prob.to_play = Color::kBlack;
        prob.target_zone = MaskFromSgf({"aa", "ba", "ca", "ab", "bb", "cb", "ac", "bc", "cc"});
        prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;

        for (const ProblemPolarity pol :
             std::array<ProblemPolarity, 3>{ProblemPolarity::kAuto, ProblemPolarity::kLive, ProblemPolarity::kKill}) {
            prob.polarity = pol;
            const auto res = ResolveProblemTarget(prob);
            ASSERT_FALSE(res.has_value());
            EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
            EXPECT_EQ(res.error().code, TopologyErrorCode::kMissingOriginalChainForKeepSemantics);
        }

        // kLiveInZone on empty zone preserves kAuto -> kAmbiguousGoal and explicit polarity -> ok
        prob.survival_semantics = SurvivalSemantics::kLiveInZone;
        prob.polarity = ProblemPolarity::kAuto;
        const auto zone_auto = ResolveProblemTarget(prob);
        ASSERT_FALSE(zone_auto.has_value());
        EXPECT_EQ(zone_auto.error().stop_reason, StopReason::kAmbiguousGoal);

        prob.polarity = ProblemPolarity::kLive;
        const auto zone_live = ResolveProblemTarget(prob);
        ASSERT_TRUE(zone_live.has_value());
        EXPECT_EQ(zone_live->defender_color, Color::kBlack);
    }

    // Completely empty board + kKeepOriginalChain -> kInvalidProblemConfig even under kAuto
    {
        TsumegoProblem empty_board_prob;
        empty_board_prob.to_play = Color::kBlack;
        empty_board_prob.polarity = ProblemPolarity::kAuto;
        empty_board_prob.survival_semantics = SurvivalSemantics::kKeepOriginalChain;
        const auto res = ResolveProblemTarget(empty_board_prob);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().code, TopologyErrorCode::kMissingOriginalChainForKeepSemantics);
    }
}

} // namespace
