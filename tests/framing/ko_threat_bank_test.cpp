#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/ko_threat_bank.hpp"
#include "framing/sente_dame.hpp"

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

BitMask361 BoxMask(uint8_t r0, uint8_t c0, uint8_t r1, uint8_t c1) {
    BitMask361 mask;
    for (uint8_t r = r0; r <= r1; ++r) {
        for (uint8_t c = c0; c <= c1; ++c) {
            mask.set(Coord{r, c});
        }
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

TEST(KoThreatBankTest, NeutralSenteDameDisabledOccupiesNothingAndEnabledWiresBothAllowMovesWithZeroOuterDelta) {
    const BoardState base = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ca][cb][ac][bc][cc]AW[da][db][dc][ad][bd][cd])");
    const BitMask361 roi = BoxMask(0, 0, 4, 4);

    // Disabled: occupies 0 intersections, empty allowMoves contribution, komi_delta == 0.0
    const auto disabled = BuildNeutralSenteDame(base, roi, false);
    ASSERT_TRUE(disabled.has_value());
    EXPECT_FALSE(disabled->enabled);
    EXPECT_FALSE(disabled->dame_coord.has_value());
    EXPECT_TRUE(disabled->footprint.empty());
    EXPECT_TRUE(disabled->black_stones.empty());
    EXPECT_TRUE(disabled->white_stones.empty());
    EXPECT_EQ(disabled->black_reference_points, 0);
    EXPECT_EQ(disabled->white_reference_points, 0);
    EXPECT_DOUBLE_EQ(disabled->komi_delta, 0.0);

    BitMask361 allow_b = roi;
    BitMask361 allow_w = roi;
    ApplyNeutralSenteDameToAllowMoves(*disabled, allow_b, allow_w);
    EXPECT_EQ(allow_b, roi);
    EXPECT_EQ(allow_w, roi);
    EXPECT_TRUE(VerifyNeutralSenteDame(base, *disabled, allow_b, allow_w).has_value());

    // Enabled: places symmetric neutral dame, wires BOTH allowMoves, verified +1/-1 swing & 0 outer diff
    const auto enabled = BuildNeutralSenteDame(base, roi, true);
    ASSERT_TRUE(enabled.has_value());
    ASSERT_TRUE(enabled->enabled);
    ASSERT_TRUE(enabled->dame_coord.has_value());
    EXPECT_TRUE((enabled->footprint & roi).empty());
    EXPECT_EQ(enabled->black_reference_points, enabled->white_reference_points);
    EXPECT_DOUBLE_EQ(enabled->komi_delta, 0.0);
    EXPECT_EQ(enabled->black_occupy_delta_black, 1);
    EXPECT_EQ(enabled->white_occupy_delta_black, -1);

    BoardState with_dame = base;
    with_dame.black_stones = with_dame.black_stones | enabled->black_stones;
    with_dame.white_stones = with_dame.white_stones | enabled->white_stones;
    SyncPositionHash(with_dame);

    BitMask361 enabled_allow_b = roi;
    BitMask361 enabled_allow_w = roi;
    ApplyNeutralSenteDameToAllowMoves(*enabled, enabled_allow_b, enabled_allow_w);
    EXPECT_TRUE(enabled_allow_b.test(*enabled->dame_coord));
    EXPECT_TRUE(enabled_allow_w.test(*enabled->dame_coord));
    EXPECT_TRUE(VerifyNeutralSenteDame(with_dame, *enabled, enabled_allow_b, enabled_allow_w).has_value());

    // Missing either allowMoves entry MUST fail verification
    BitMask361 missing_w = enabled_allow_w;
    missing_w.reset(*enabled->dame_coord);
    const auto fail_w = VerifyNeutralSenteDame(with_dame, *enabled, enabled_allow_b, missing_w);
    ASSERT_FALSE(fail_w.has_value());
    EXPECT_EQ(fail_w.error(), FramingError::kFrameInvariantFailed);

    BitMask361 missing_b = enabled_allow_b;
    missing_b.reset(*enabled->dame_coord);
    const auto fail_b = VerifyNeutralSenteDame(with_dame, *enabled, missing_b, enabled_allow_w);
    ASSERT_FALSE(fail_b.has_value());
    EXPECT_EQ(fail_b.error(), FramingError::kFrameInvariantFailed);
}

TEST(KoThreatBankTest, ThreeStateProbesBuildAndPassFourStepVerificationAcrossFixedTsumegoSamples) {
    struct SmallSample {
        std::string_view name;
        BoardState board;
        BitMask361 roi;
        Color defender;
        bool enable_dame;
    };

    const std::vector<SmallSample> samples = {
        {
            "top_left_corner_no_dame",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[B]"
                "AB[ba][ca][db][dc][ad][bd][cd]"
                "AW[ea][eb][ec][ed][ae][be][ce][de])"),
            BoxMask(0, 0, 4, 4),
            Color::kBlack,
            false,
        },
        {
            "top_left_corner_with_dame",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[B]"
                "AB[ba][ca][db][dc][ad][bd][cd]"
                "AW[ea][eb][ec][ed][ae][be][ce][de])"),
            BoxMask(0, 0, 4, 4),
            Color::kBlack,
            true,
        },
        {
            "bottom_right_corner_white_defender",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[W]"
                "AW[qr][qs][rr][pq][qq][rq][sq]"
                "AB[os][or][oq][op][pp][qp][rp][sp])"),
            BoxMask(14, 14, 18, 18),
            Color::kWhite,
            false,
        },
        {
            "top_edge_ko_sample_no_dame",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[B]"
                "AB[ha][ia][kb][ib][jc]"
                "AW[ga][gb][gc][gd][hd][id][jd][kd][ld][la][lb][lc])"),
            BoxMask(0, 6, 3, 11),
            Color::kBlack,
            false,
        },
        {
            "left_edge_white_defender_sample",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[W]"
                "AW[ah][ai][bi][cj][bk]"
                "AB[ag][bg][cg][dg][dh][di][dj][dk][dl][al][bl][cl])"),
            BoxMask(6, 0, 11, 3),
            Color::kWhite,
            false,
        },
        {
            "center_localized_tsumego_with_dame",
            BoardFromSgfSetup(
                "(;FF[4]GM[1]SZ[19]PL[B]"
                "AB[hh][ih][jh][hj][jj]"
                "AW[gg][hg][ig][jg][kg][gh][kh][gi][ki][gj][kj][gk][hk][ik][jk][kk])"),
            BoxMask(6, 6, 10, 10),
            Color::kBlack,
            true,
        },
    };

    for (const SmallSample& sample : samples) {
        SCOPED_TRACE(sample.name);
        KoThreatInjectionRequest req;
        req.base_board = sample.board;
        req.roi_mask = sample.roi;
        req.forbidden_mask = sample.roi;
        req.defender_color = sample.defender;
        req.ko_swing_alpha = 2.0;
        req.enable_neutral_sente_dame = sample.enable_dame;

        const auto probes = BuildThreeStateKoProbes(req);
        ASSERT_TRUE(probes.has_value()) << probes.error().message;

        // Probe 0: Strict (0 defender vs 3 attacker)
        // Probe 1: Lenient (3 defender vs 0 attacker)
        // Probe 2: Equal (2 defender vs 2 attacker)
        const uint32_t exp_b[3] = {
            (sample.defender == Color::kBlack) ? 0U : 3U,
            (sample.defender == Color::kBlack) ? 3U : 0U,
            2U,
        };
        const uint32_t exp_w[3] = {
            (sample.defender == Color::kWhite) ? 0U : 3U,
            (sample.defender == Color::kWhite) ? 3U : 0U,
            2U,
        };

        for (std::size_t p = 0; p < 3U; ++p) {
            const KoThreatProbeBank& bank = (*probes)[p];
            EXPECT_EQ(bank.black_threat_count, exp_b[p]);
            EXPECT_EQ(bank.white_threat_count, exp_w[p]);
            EXPECT_EQ(bank.slots.size(), static_cast<std::size_t>(exp_b[p] + exp_w[p]));
            EXPECT_EQ(bank.verification_records.size(), bank.slots.size());
            EXPECT_EQ(bank.sente_dame.enabled, sample.enable_dame);
            if (bank.sente_dame.enabled) {
                EXPECT_TRUE((OrthogonalNeighbors(bank.sente_dame.footprint) & sample.roi).empty());
            }
            for (const KoThreatSlot& slot : bank.slots) {
                EXPECT_TRUE((OrthogonalNeighbors(slot.footprint) & sample.roi).empty());
            }

            for (const KoThreatVerificationRecord& rec : bank.verification_records) {
                EXPECT_TRUE(rec.passed);
                EXPECT_EQ(rec.failure_reason, ThreatUnscorableReason::kNone);
                EXPECT_TRUE(rec.response_branch.settled);
                EXPECT_TRUE(rec.ignore_branch.settled);
                EXPECT_GT(static_cast<double>(rec.actual_threat_swing),
                          req.ko_swing_alpha * static_cast<double>(sample.roi.count()));
                EXPECT_FALSE(rec.response_branch.replayed_boards.empty());
                EXPECT_FALSE(rec.ignore_branch.replayed_boards.empty());
                EXPECT_FALSE(rec.enumerated_preemption_candidates.empty());
                EXPECT_FALSE(rec.breaking_preemption_move.has_value());
            }

            const auto reverify = VerifyKoThreatProbeBank(
                bank, sample.board, sample.roi, exp_b[p], exp_w[p]);
            ASSERT_TRUE(reverify.has_value()) << reverify.error().message;
        }
    }
}

TEST(KoThreatBankTest, BlackWhiteColorSwapSymmetryPreservesCoordinatesSwingAndNegatesReferenceDiff) {
    const BoardState black_def_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]"
        "AB[ba][ca][db][dc][ad][bd][cd]"
        "AW[ea][eb][ec][ed][ae][be][ce][de])");
    BoardState white_def_board;
    white_def_board.black_stones = black_def_board.white_stones;
    white_def_board.white_stones = black_def_board.black_stones;
    SyncPositionHash(white_def_board);

    const BitMask361 roi = BoxMask(0, 0, 4, 4);

    // 1. Direct slot swap symmetry check on both Edge and Interior templates
    const auto edge_b = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 5, 5, 9, 0);
    ASSERT_TRUE(edge_b.has_value());
    const KoThreatSlot edge_w = edge_b->color_swapped();
    EXPECT_EQ(edge_w.owner, Color::kWhite);
    EXPECT_EQ(edge_w.trigger_move, edge_b->trigger_move);
    EXPECT_EQ(edge_w.response_move, edge_b->response_move);
    EXPECT_EQ(edge_w.ignore_cashin_move, edge_b->ignore_cashin_move);
    EXPECT_EQ(edge_w.footprint, edge_b->footprint);
    EXPECT_EQ(edge_w.initial_black_stones, edge_b->initial_white_stones);
    EXPECT_EQ(edge_w.initial_white_stones, edge_b->initial_black_stones);
    EXPECT_EQ(edge_w.reference_black_points() - edge_w.reference_white_points(),
              -(edge_b->reference_black_points() - edge_b->reference_white_points()));

    const auto int_b = InstantiateInteriorKoThreatTemplate(Color::kBlack, 6, 6, 10, 5, false);
    ASSERT_TRUE(int_b.has_value());
    const KoThreatSlot int_w = int_b->color_swapped();
    EXPECT_EQ(int_w.owner, Color::kWhite);
    EXPECT_EQ(int_w.footprint, int_b->footprint);
    EXPECT_EQ(int_w.reference_black_points() - int_w.reference_white_points(),
              -(int_b->reference_black_points() - int_b->reference_white_points()));

    // 2. Full 3-state probe symmetry between Black defender and White defender
    KoThreatInjectionRequest req_b;
    req_b.base_board = black_def_board;
    req_b.roi_mask = roi;
    req_b.forbidden_mask = roi;
    req_b.defender_color = Color::kBlack;
    req_b.ko_swing_alpha = 2.0;
    req_b.enable_neutral_sente_dame = true;

    KoThreatInjectionRequest req_w = req_b;
    req_w.base_board = white_def_board;
    req_w.defender_color = Color::kWhite;

    const auto probes_b = BuildThreeStateKoProbes(req_b);
    const auto probes_w = BuildThreeStateKoProbes(req_w);
    ASSERT_TRUE(probes_b.has_value());
    ASSERT_TRUE(probes_w.has_value());

    for (std::size_t p = 0; p < 3U; ++p) {
        const KoThreatProbeBank& b_bank = (*probes_b)[p];
        const KoThreatProbeBank& w_bank = (*probes_w)[p];
        EXPECT_EQ(b_bank.occupied_points, w_bank.occupied_points);
        EXPECT_EQ(b_bank.allow_moves_black, w_bank.allow_moves_white);
        EXPECT_EQ(b_bank.allow_moves_white, w_bank.allow_moves_black);
        EXPECT_EQ(b_bank.black_threat_count, w_bank.white_threat_count);
        EXPECT_EQ(b_bank.white_threat_count, w_bank.black_threat_count);
        const int32_t diff_b = b_bank.total_reference_black_points - b_bank.total_reference_white_points;
        const int32_t diff_w = w_bank.total_reference_black_points - w_bank.total_reference_white_points;
        EXPECT_EQ(diff_b, -diff_w);
        ASSERT_EQ(b_bank.slots.size(), w_bank.slots.size());
        for (std::size_t i = 0; i < b_bank.slots.size(); ++i) {
            EXPECT_EQ(b_bank.verification_records[i].actual_threat_swing,
                      w_bank.verification_records[i].actual_threat_swing);
        }
    }
}

TEST(KoThreatBankTest, ActualThreatSwingBoundaryExactEqualityFailsAndStrictGreaterPasses) {
    // Interior 10x5 template has interior area = 10*5 - 8 = 42 -> ActualThreatSwing == 84.
    // With ko_swing_alpha == 2.0:
    // - S_ROI = 42 -> 84 <= 2 * 42 -> MUST FAIL (`kKoBankInfeasible` / `kSwingBelowOrEqualThreshold`).
    // - S_ROI = 41 -> 84 >  2 * 41 -> MUST PASS.
    const BoardState orig_board;
    const auto slot_res = InstantiateInteriorKoThreatTemplate(Color::kBlack, 7, 8, 10, 5, false);
    ASSERT_TRUE(slot_res.has_value());
    ASSERT_EQ(slot_res->declared_swing, 84);

    auto make_bank = [&](const BitMask361& roi_mask) {
        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kStrict;
        bank.defender_color = Color::kWhite;
        bank.roi_area = roi_mask.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.white_threat_count = 0U;
        bank.board_with_bank.black_stones = slot_res->initial_black_stones;
        bank.board_with_bank.white_stones = slot_res->initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = slot_res->footprint;
        bank.allow_moves_black = roi_mask;
        bank.allow_moves_white = roi_mask;
        bank.allow_moves_black.set(slot_res->trigger_move);
        bank.allow_moves_black.set(slot_res->ignore_cashin_move);
        bank.allow_moves_white.set(slot_res->response_move);
        bank.slots = {*slot_res};
        bank.total_reference_black_points = slot_res->reference_black_points();
        bank.total_reference_white_points = slot_res->reference_white_points();
        return bank;
    };

    const BitMask361 roi_42 = BoxMask(0, 0, 5, 6); // 6 x 7 = 42
    ASSERT_EQ(roi_42.count(), 42U);
    const auto equal_bound =
        VerifyKoThreatProbeBank(make_bank(roi_42), orig_board, roi_42, 1U, 0U);
    ASSERT_FALSE(equal_bound.has_value());
    EXPECT_EQ(equal_bound.error().framing_error, FramingError::kKoBankInfeasible);
    EXPECT_EQ(equal_bound.error().reason, ThreatUnscorableReason::kSwingBelowOrEqualThreshold);
    ASSERT_FALSE(equal_bound.error().partial_records.empty());
    EXPECT_EQ(equal_bound.error().partial_records[0].actual_threat_swing, 84);

    BitMask361 roi_41 = roi_42;
    roi_41.reset(Coord{5, 6}); // 41 cells -> 84 > 82
    ASSERT_EQ(roi_41.count(), 41U);
    const auto strict_greater =
        VerifyKoThreatProbeBank(make_bank(roi_41), orig_board, roi_41, 1U, 0U);
    ASSERT_TRUE(strict_greater.has_value()) << strict_greater.error().message;
    EXPECT_EQ((*strict_greater)[0].actual_threat_swing, 84);
}

TEST(KoThreatBankTest, PreemptionInjectionIntoAllowMovesReturnsKoBankInfeasible) {
    // 1. Inject opponent preemption point (`trigger_move`) into responder's `allowMoves` on an otherwise valid bank
    {
        const BoardState base = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ca][db][dc][ad][bd][cd]"
            "AW[ea][eb][ec][ed][ae][be][ce][de])");
        const BitMask361 roi = BoxMask(0, 0, 4, 4);

        KoThreatInjectionRequest req;
        req.base_board = base;
        req.roi_mask = roi;
        req.forbidden_mask = roi;
        req.defender_color = Color::kWhite;
        req.variant = ProbeVariant::kStrict; // 3 Black vs 0 White
        req.ko_swing_alpha = 2.0;

        const auto valid_bank = BuildAndVerifyKoThreatProbe(req);
        ASSERT_TRUE(valid_bank.has_value()) << valid_bank.error().message;
        ASSERT_FALSE(valid_bank->slots.empty());

        KoThreatProbeBank corrupted = *valid_bank;
        const Coord leaked_preempt = corrupted.slots[0].trigger_move;
        corrupted.allow_moves_white.set(leaked_preempt); // White is responder here

        const auto fail_res = VerifyKoThreatProbeBank(corrupted, base, roi, 3U, 0U);
        ASSERT_FALSE(fail_res.has_value());
        EXPECT_EQ(fail_res.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(fail_res.error().reason, ThreatUnscorableReason::kPreemptionBreaksThreat);
        EXPECT_EQ(fail_res.error().offending_coord, leaked_preempt);
    }

    // 2. Construct an inherently preemptible naive template where responder can play `response_move` immediately
    // BEFORE owner triggers (because `A` sits adjacent to empty `response_move` while `D` also touches it? Wait:
    // put empty `preempt` point adjacent to D and A in allowMoves[responder] so D connects and destroys A).
    {
        const BoardState orig_board;
        const BitMask361 roi = MaskFromSgf({"aa"});
        // Take valid edge slot and open an empty bridge inside responder's wall at trigger's sibling? Or inject
        // `ignore_cashin_move` into allow_moves_white? Better: take valid slot and remove one White stone adjacent to
        // `response_move`? Actually if we remove `(1,4)` from A? Wait: keep A=3 stones at `(0,1),(1,1),(1,2)`? No,
        // inject an unrelated empty point inside slot where White can kill A before trigger: reuse slot and also put
        // White's legal move `ignore_cashin_move` into `allow_moves_white`? Let's test `ignore_cashin_move` preemption
        // in `allow_moves_white`: Wait! Does White playing `ignore_cashin_move` (eye-filling) break the threat?
        // If White fills White's own 1-point eye `ignore_cashin_move`: wait `(0,6)` surrounded by 3 White stones is SUICIDE!
        // What about removing `(0,1)` (A stone at (0,1)) -> Wait: in slot, (0,1) is A, (0,0) is D! No, inject `(0,4)` =
        // trigger_move, which we ALREADY proved IS legal for White before trigger! What about a legal move INSIDE
        // footprint OTHER than trigger_move? For example replace one interior stone `(1,4)` of White with EMPTY and put
        // `(1,4)` in `allow_moves_white` -> White playing `(1,4)` makes D have 2 eyes BEFORE trigger! Wait: let's check
        // `(1,4)` empty: before White plays `(1,4)`, `(1,4)` makes `A` gain 3rd liberty `(1,4)` -> A's trigger wouldn't
        // put A in atari, so Step 2 wouldn't pass anyway. Injecting `trigger_move` into `allow_moves_white` cleanly
        // isolates preemption! Also verify `partial_records[0].breaking_preemption_move == leaked_preempt`.
        const auto edge_slot = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 5, 5, 9, 0);
        ASSERT_TRUE(edge_slot.has_value());
        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kStrict;
        bank.defender_color = Color::kWhite;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.white_threat_count = 0U;
        bank.board_with_bank.black_stones = edge_slot->initial_black_stones;
        bank.board_with_bank.white_stones = edge_slot->initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = edge_slot->footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        bank.allow_moves_black.set(edge_slot->trigger_move);
        bank.allow_moves_black.set(edge_slot->ignore_cashin_move);
        bank.allow_moves_white.set(edge_slot->response_move);
        bank.allow_moves_white.set(edge_slot->trigger_move);
        bank.slots = {*edge_slot};

        const auto fail_res = VerifyKoThreatProbeBank(bank, orig_board, roi, 1U, 0U);
        ASSERT_FALSE(fail_res.has_value());
        EXPECT_EQ(fail_res.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(fail_res.error().reason, ThreatUnscorableReason::kPreemptionBreaksThreat);
        ASSERT_FALSE(fail_res.error().partial_records.empty());
        EXPECT_EQ(fail_res.error().partial_records[0].breaking_preemption_move,
                  edge_slot->trigger_move);
    }
}

TEST(KoThreatBankTest, UnscorableCasesCycleExteriorDependencyAndMutualInterferenceRecordedAndRejected) {
    const BoardState orig_board;
    const BitMask361 roi = MaskFromSgf({"aa"});

    // 1. Cycle (`kCycleDetected`): snapback / single-stone ko where response_move repeats the initial board (PSK violation)
    {
        // Enclosed 5x5 block (rows 4..8, cols 4..8) with Black outer pass-alive border + ko inside
        KoThreatSlot ko_slot;
        ko_slot.template_id = "cyclic_ko_sample";
        ko_slot.owner = Color::kBlack;
        // Build solid 2-eye Black box around rows 4..8, cols 4..8 with interior at (6,5)=trigger, (6,6)=response
        // Wait: to repeat initial_board after Black(trigger) captures White and White(response) recaptures Black:
        // Put White(6,6) surrounded by White(5,5),(7,5),(6,4) wait no:
        // Standard ko inside Black wall (rows 4..9, cols 4..10):
        // Let Black stones form two eyes in rows 4..6, cols 4..6 (`fb`=(5,5)? Wait: just place a standard ko at
        // trigger=(6,6), response=(6,5) surrounded by:
        // Black: (5,5), (7,5), (6,4) and White: (6,5)[initially] wait -> Black plays (6,6)? No, put White at (6,6)?
        // Wait: simpler: Black wall has 2 eyes. Inside empty pocket:
        // Black: (5,5), (7,5), (6,4). White: (6,5) [only 1 lib at (6,6)!] AND (5,6), (7,6), (6,7).
        // When Black plays trigger=(6,6), Black captures White(6,5), leaving Black(6,6) with 1 lib at (6,5) (simple ko!).
        // When White tries to play response=(6,5), BoardHistory rejects with kSuperkoForbidden / simple ko!
        for (uint8_t r = 4; r <= 9; ++r) {
            for (uint8_t c = 4; c <= 10; ++c) {
                ko_slot.footprint.set(Coord{r, c});
                ko_slot.initial_black_stones.set(Coord{r, c});
            }
        }
        // Carve 2 Black eyes in corner of box (5,5) no wait, carve (5,9) and (7,9) as 1-pt eyes for Black
        ko_slot.initial_black_stones.reset(Coord{5, 9});
        ko_slot.initial_black_stones.reset(Coord{7, 9});
        // Carve interior pocket around ko at rows 5..7, cols 5..7?Wait: keep row 4, col 4, row 8..9, col 8,10 solid Black
        // Put ko inside rows 5..7, cols 5..8?
        // Reset (6,5), (6,6), (5,6), (7,6), (6,7) -> wait if (6,5) is White and (5,5),(7,5),(6,4) are Black,
        // and (5,6),(7,6),(6,7) are White:
        ko_slot.initial_black_stones.reset(Coord{6, 5});
        ko_slot.initial_black_stones.reset(Coord{6, 6});
        ko_slot.initial_black_stones.reset(Coord{5, 6});
        ko_slot.initial_black_stones.reset(Coord{5, 7});
        ko_slot.initial_black_stones.reset(Coord{7, 6});
        ko_slot.initial_black_stones.reset(Coord{6, 7});
        ko_slot.initial_white_stones.set(Coord{6, 5});
        ko_slot.initial_white_stones.set(Coord{5, 6});
        ko_slot.initial_white_stones.set(Coord{5, 7});
        ko_slot.initial_white_stones.set(Coord{7, 6});
        ko_slot.initial_white_stones.set(Coord{6, 7});
        // Give White a spare empty eye at (6,8) so White's chain {(5,6),(7,6),(6,7)} has liberties before trigger?
        // Actually (6,6) is already a liberty of White's stones (5,6),(7,6),(6,7), AND give (7,7) empty so cash-in differs!
        ko_slot.initial_black_stones.reset(Coord{7, 7});

        ko_slot.trigger_move = Coord{6, 6};
        ko_slot.response_move = Coord{6, 5};
        ko_slot.ignore_cashin_move = Coord{7, 7};
        ko_slot.guard_zone = OrthogonalNeighbors(ko_slot.footprint) & ~ko_slot.footprint;
        ko_slot.declared_swing = 10;

        KoThreatProbeBank bank;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.board_with_bank.black_stones = ko_slot.initial_black_stones;
        bank.board_with_bank.white_stones = ko_slot.initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = ko_slot.footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        bank.allow_moves_black.set(ko_slot.trigger_move);
        bank.allow_moves_black.set(ko_slot.ignore_cashin_move);
        bank.allow_moves_white.set(ko_slot.response_move);
        bank.slots = {ko_slot};

        const auto cycle_err = VerifyKoThreatProbeBank(bank, orig_board, roi, 1U, 0U);
        ASSERT_FALSE(cycle_err.has_value());
        EXPECT_EQ(cycle_err.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(cycle_err.error().reason, ThreatUnscorableReason::kCycleDetected);
        ASSERT_FALSE(cycle_err.error().partial_records.empty());
        EXPECT_EQ(cycle_err.error().partial_records[0].response_branch.unscorable_reason,
                  ThreatUnscorableReason::kCycleDetected);
    }

    // 2. Exterior dependency (`kDependsOnExterior`): outer wall has a breach letting a liberty escape outside footprint
    {
        const auto valid_slot = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 5, 5, 9, 0);
        ASSERT_TRUE(valid_slot.has_value());
        KoThreatSlot leaky = *valid_slot;
        // Punch a hole in the right outer wall at row 1, col 16 (`5 + 11`? Check footprint bottom-right boundary stone!)
        const BitMask361 boundary =
            OrthogonalNeighbors(~leaky.footprint) & leaky.initial_black_stones;
        ASSERT_FALSE(boundary.empty());
        // Pick a boundary stone that is NOT adjacent to interior A/D (e.g. highest index = bottom-right corner)
        Coord hole{0, 0};
        ForEachPoint(boundary, [&](uint16_t idx) {
            hole = MoveOrPass{idx}.to_coord();
        });
        leaky.initial_black_stones.reset(hole);

        KoThreatProbeBank bank;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.board_with_bank.black_stones = leaky.initial_black_stones;
        bank.board_with_bank.white_stones = leaky.initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = leaky.footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        bank.allow_moves_black.set(leaky.trigger_move);
        bank.allow_moves_black.set(leaky.ignore_cashin_move);
        bank.allow_moves_white.set(leaky.response_move);
        bank.slots = {leaky};

        const auto ext_err = VerifyKoThreatProbeBank(bank, orig_board, roi, 1U, 0U);
        ASSERT_FALSE(ext_err.has_value());
        EXPECT_EQ(ext_err.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(ext_err.error().reason, ThreatUnscorableReason::kDependsOnExterior);
        ASSERT_FALSE(ext_err.error().partial_records.empty());
        EXPECT_EQ(ext_err.error().partial_records[0].failure_reason,
                  ThreatUnscorableReason::kDependsOnExterior);
    }

    // 3. Mutual interference (`kMutualInterference`): two slots whose walls touch directly
    {
        const auto s1 = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 2, 5, 9, 0);
        // Box 1 covers rows 0..5, cols 2..12 (`width=11`).
        // Interior slot at top_row=6, left_col=2 touches row 5 of s1 -> guard_zone collides with s1 stones!
        const auto s2 = InstantiateInteriorKoThreatTemplate(Color::kWhite, 6, 2, 10, 5, false);
        ASSERT_TRUE(s1.has_value());
        ASSERT_TRUE(s2.has_value());
        ASSERT_TRUE((s1->footprint & s2->footprint).empty());

        KoThreatProbeBank bank;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.white_threat_count = 1U;
        bank.board_with_bank.black_stones = s1->initial_black_stones | s2->initial_black_stones;
        bank.board_with_bank.white_stones = s1->initial_white_stones | s2->initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = s1->footprint | s2->footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        bank.allow_moves_black.set(s1->trigger_move);
        bank.allow_moves_black.set(s1->ignore_cashin_move);
        bank.allow_moves_white.set(s1->response_move);
        bank.allow_moves_white.set(s2->trigger_move);
        bank.allow_moves_white.set(s2->ignore_cashin_move);
        bank.allow_moves_black.set(s2->response_move);
        bank.slots = {*s1, *s2};

        const auto inter_err = VerifyKoThreatProbeBank(bank, orig_board, roi, 1U, 1U);
        ASSERT_FALSE(inter_err.has_value());
        EXPECT_EQ(inter_err.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(inter_err.error().reason, ThreatUnscorableReason::kMutualInterference);
    }

    // 4. Consistency checks in VerifyKoThreatProbeBank: tampered roi_area, ROI-adjacent slot, tampered total_reference
    {
        const auto valid_slot = InstantiateInteriorKoThreatTemplate(Color::kBlack, 7, 8, 10, 5, false);
        ASSERT_TRUE(valid_slot.has_value());
        const BitMask361 clean_roi = BoxMask(0, 0, 4, 4);

        auto build_clean_bank = [&](const BitMask361& target_roi) {
            KoThreatProbeBank bank;
            bank.variant = ProbeVariant::kStrict;
            bank.defender_color = Color::kWhite;
            bank.roi_area = target_roi.count();
            bank.ko_swing_alpha = 2.0;
            bank.black_threat_count = 1U;
            bank.white_threat_count = 0U;
            bank.board_with_bank.black_stones = valid_slot->initial_black_stones;
            bank.board_with_bank.white_stones = valid_slot->initial_white_stones;
            SyncPositionHash(bank.board_with_bank);
            bank.occupied_points = valid_slot->footprint;
            bank.allow_moves_black = target_roi;
            bank.allow_moves_white = target_roi;
            bank.allow_moves_black.set(valid_slot->trigger_move);
            bank.allow_moves_black.set(valid_slot->ignore_cashin_move);
            bank.allow_moves_white.set(valid_slot->response_move);
            bank.slots = {*valid_slot};
            bank.total_reference_black_points = valid_slot->reference_black_points();
            bank.total_reference_white_points = valid_slot->reference_white_points();
            return bank;
        };

        // 4a. Mismatched roi_area
        KoThreatProbeBank bad_roi_area = build_clean_bank(clean_roi);
        bad_roi_area.roi_area += 1U;
        const auto area_err = VerifyKoThreatProbeBank(bad_roi_area, orig_board, clean_roi, 1U, 0U);
        ASSERT_FALSE(area_err.has_value());
        EXPECT_EQ(area_err.error().reason, ThreatUnscorableReason::kRoiTopologyModified);

        // 4b. Slot footprint orthogonally adjacent to empty ROI point (`(6, 8)` touches `top_row = 7` of `valid_slot`)
        BitMask361 adjacent_roi = clean_roi;
        adjacent_roi.set(Coord{6, 8});
        KoThreatProbeBank bad_halo = build_clean_bank(adjacent_roi);
        const auto halo_err = VerifyKoThreatProbeBank(bad_halo, orig_board, adjacent_roi, 1U, 0U);
        ASSERT_FALSE(halo_err.has_value());
        EXPECT_EQ(halo_err.error().reason, ThreatUnscorableReason::kRoiTopologyModified);

        // 4c. Tampered total_reference_black_points
        KoThreatProbeBank bad_ref = build_clean_bank(clean_roi);
        bad_ref.total_reference_black_points += 1;
        const auto ref_err = VerifyKoThreatProbeBank(bad_ref, orig_board, clean_roi, 1U, 0U);
        ASSERT_FALSE(ref_err.has_value());
        EXPECT_EQ(ref_err.error().reason, ThreatUnscorableReason::kDeclaredReferenceMismatch);
    }
}

TEST(KoThreatBankTest, RegressionSuiteRejectsReviewCounterexamplesWhileKeepingPositiveControls) {
    const BoardState empty_orig;
    const BitMask361 roi_42 = BoxMask(0, 0, 5, 6); // 42 points
    BitMask361 roi_41 = roi_42;
    roi_41.reset(Coord{5, 6}); // 41 points -> swing 84 > 2 * 41

    const auto slot10x5 = InstantiateInteriorKoThreatTemplate(Color::kBlack, 7, 8, 10, 5, false);
    ASSERT_TRUE(slot10x5.has_value());

    auto build_interior_bank = [&](const BitMask361& roi_mask) {
        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kStrict;
        bank.defender_color = Color::kWhite;
        bank.roi_area = roi_mask.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.white_threat_count = 0U;
        bank.board_with_bank.black_stones = slot10x5->initial_black_stones;
        bank.board_with_bank.white_stones = slot10x5->initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = slot10x5->footprint;
        bank.allow_moves_black = roi_mask;
        bank.allow_moves_white = roi_mask;
        bank.allow_moves_black.set(slot10x5->trigger_move);
        bank.allow_moves_black.set(slot10x5->ignore_cashin_move);
        bank.allow_moves_white.set(slot10x5->response_move);
        bank.slots = {*slot10x5};
        bank.total_reference_black_points = slot10x5->reference_black_points();
        bank.total_reference_white_points = slot10x5->reference_white_points();
        return bank;
    };

    // 1. [P1] Allowlist-respecting settling proof:
    // Positive control: original minimal allowMoves passes with responder score 42.
    {
        const KoThreatProbeBank valid_bank = build_interior_bank(roi_41);
        const auto ok_res = VerifyKoThreatProbeBank(valid_bank, empty_orig, roi_41, 1U, 0U);
        ASSERT_TRUE(ok_res.has_value()) << ok_res.error().message;
        ASSERT_EQ(ok_res->size(), 1U);
        EXPECT_EQ((*ok_res)[0].response_branch.responder_local_points, 42);
    }

    // Counterexample: add an attacker cavity sequence to allow_moves_black while leaving allow_moves_white minimal.
    // First demonstrate with BoardHistory that Black can legally capture all White stones while White passes.
    {
        KoThreatProbeBank hacked_bank = build_interior_bank(roi_41);
        const std::vector<Coord> black_attack_seq = {
            Coord{14, 11}, // (7,3)
            Coord{15, 10}, // (8,2)
            Coord{15, 12}, // (8,4)
            Coord{16, 11}, // (9,3) -> captures isolated W(8,3) = resp
            Coord{13, 11}, // (6,3)
            Coord{13, 10}, // (6,2)
            Coord{13, 12}, // (6,4)
            Coord{14, 10}, // (7,2) = trig
            Coord{14, 12}, // (7,4)
            Coord{16, 12}, // (9,4)
            slot10x5->ignore_cashin_move, // (4,2) -> (11,10) captures all outer White stones
        };
        for (const Coord c : black_attack_seq) {
            hacked_bank.allow_moves_black.set(c);
        }

        auto branch_replay = BoardHistory::from_setup(hacked_bank.board_with_bank, Color::kBlack);
        ASSERT_TRUE(branch_replay.has_value());
        ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(slot10x5->trigger_move)}).has_value());
        ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kWhite, MoveOrPass::from_coord(slot10x5->response_move)}).has_value());
        // Playing a legal move in ROI (part of allow_moves_black) avoids repeating S1's board state under PSK
        ASSERT_TRUE(hacked_bank.allow_moves_black.test(Coord{0, 0}));
        ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(Coord{0, 0})}).has_value());
        ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kWhite, MoveOrPass::pass()}).has_value());
        for (const Coord c : black_attack_seq) {
            ASSERT_TRUE(hacked_bank.allow_moves_black.test(c));
            ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(c)}).has_value());
            ASSERT_TRUE(branch_replay->play(ColoredMove{Color::kWhite, MoveOrPass::pass()}).has_value());
        }
        EXPECT_TRUE((SanitizeMask(branch_replay->board().white_stones) & slot10x5->footprint).empty());

        const auto rej = VerifyKoThreatProbeBank(hacked_bank, empty_orig, roi_41, 1U, 0U);
        ASSERT_FALSE(rej.has_value());
        EXPECT_EQ(rej.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(rej.error().reason, ThreatUnscorableReason::kNotSettled);
    }

    // 2. [P2] Stale roi_area, NaN / Inf / extreme ko_swing_alpha
    {
        KoThreatProbeBank stale_area = build_interior_bank(roi_42);
        stale_area.roi_area = 41U; // actual roi_42 is 42 -> must reject stale cached count
        const auto stale_err = VerifyKoThreatProbeBank(stale_area, empty_orig, roi_42, 1U, 0U);
        ASSERT_FALSE(stale_err.has_value());
        EXPECT_EQ(stale_err.error().reason, ThreatUnscorableReason::kRoiTopologyModified);

        KoThreatProbeBank nan_alpha = build_interior_bank(roi_42);
        nan_alpha.ko_swing_alpha = std::numeric_limits<double>::quiet_NaN();
        const auto nan_err = VerifyKoThreatProbeBank(nan_alpha, empty_orig, roi_42, 1U, 0U);
        ASSERT_FALSE(nan_err.has_value());
        EXPECT_EQ(nan_err.error().framing_error, FramingError::kKoBankInfeasible);

        KoThreatProbeBank inf_alpha = build_interior_bank(roi_42);
        inf_alpha.ko_swing_alpha = std::numeric_limits<double>::infinity();
        const auto inf_err = VerifyKoThreatProbeBank(inf_alpha, empty_orig, roi_42, 1U, 0U);
        ASSERT_FALSE(inf_err.has_value());
        EXPECT_EQ(inf_err.error().framing_error, FramingError::kKoBankInfeasible);

        for (const double bad_alpha : {
                 std::numeric_limits<double>::quiet_NaN(),
                 std::numeric_limits<double>::infinity(),
                 1e20,
             }) {
            KoThreatInjectionRequest req;
            req.base_board = empty_orig;
            req.roi_mask = MaskFromSgf({"dd"});
            req.forbidden_mask = req.roi_mask;
            req.defender_color = Color::kBlack;
            req.variant = ProbeVariant::kStrict;
            req.ko_swing_alpha = bad_alpha;
            req.enable_neutral_sente_dame = false;
            const auto build_res = BuildAndVerifyKoThreatProbe(req);
            EXPECT_FALSE(build_res.has_value());
        }
    }

    // 3. [P2] Original board comparison covers initially empty ROI intersections
    {
        KoThreatProbeBank mutated_empty_roi = build_interior_bank(roi_41);
        mutated_empty_roi.board_with_bank.black_stones.set(Coord{0, 0}); // empty in empty_orig, inside roi_41
        SyncPositionHash(mutated_empty_roi.board_with_bank);

        const auto roi_err =
            VerifyKoThreatProbeBank(mutated_empty_roi, empty_orig, roi_41, 1U, 0U);
        ASSERT_FALSE(roi_err.has_value());
        EXPECT_EQ(roi_err.error().reason, ThreatUnscorableReason::kRoiTopologyModified);
    }

    // 4. [P2] Re-aggregated reference totals checked against replayed slot responses + sente dame
    {
        KoThreatProbeBank ok_with_roi41 = build_interior_bank(roi_41);
        ASSERT_TRUE(VerifyKoThreatProbeBank(ok_with_roi41, empty_orig, roi_41, 1U, 0U).has_value());

        KoThreatProbeBank bad_black_total = ok_with_roi41;
        bad_black_total.total_reference_black_points += 1;
        const auto b_err = VerifyKoThreatProbeBank(bad_black_total, empty_orig, roi_41, 1U, 0U);
        ASSERT_FALSE(b_err.has_value());
        EXPECT_EQ(b_err.error().reason, ThreatUnscorableReason::kDeclaredReferenceMismatch);

        KoThreatProbeBank bad_white_total = ok_with_roi41;
        bad_white_total.total_reference_white_points += 1;
        const auto w_err = VerifyKoThreatProbeBank(bad_white_total, empty_orig, roi_41, 1U, 0U);
        ASSERT_FALSE(w_err.has_value());
        EXPECT_EQ(w_err.error().reason, ThreatUnscorableReason::kDeclaredReferenceMismatch);

        // Built bank with sente_dame enabled
        const BoardState corner_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]"
            "AB[ba][ca][db][dc][ad][bd][cd]"
            "AW[ea][eb][ec][ed][ae][be][ce][de])");
        const BitMask361 corner_roi = BoxMask(0, 0, 4, 4);
        KoThreatInjectionRequest req;
        req.base_board = corner_board;
        req.roi_mask = corner_roi;
        req.forbidden_mask = corner_roi;
        req.defender_color = Color::kBlack;
        req.variant = ProbeVariant::kStrict;
        req.ko_swing_alpha = 2.0;
        req.enable_neutral_sente_dame = true;
        auto built = BuildAndVerifyKoThreatProbe(req);
        ASSERT_TRUE(built.has_value()) << built.error().message;
        ASSERT_TRUE(built->sente_dame.enabled);
        built->total_reference_black_points += 1;
        const auto dame_ref_err =
            VerifyKoThreatProbeBank(*built, corner_board, corner_roi, 0U, 3U);
        ASSERT_FALSE(dame_ref_err.has_value());
        EXPECT_EQ(dame_ref_err.error().reason, ThreatUnscorableReason::kDeclaredReferenceMismatch);
    }

    // 5. [P2] Template dimension bounds reject uint8_t wraparound
    {
        const auto int_h_wrap = InstantiateInteriorKoThreatTemplate(Color::kBlack, 0, 0, 255, 5, false);
        ASSERT_FALSE(int_h_wrap.has_value());
        EXPECT_EQ(int_h_wrap.error().reason, ThreatUnscorableReason::kDependsOnExterior);

        const auto int_w_wrap = InstantiateInteriorKoThreatTemplate(Color::kBlack, 0, 0, 10, 255, true);
        ASSERT_FALSE(int_w_wrap.has_value());
        EXPECT_EQ(int_w_wrap.error().reason, ThreatUnscorableReason::kDependsOnExterior);

        for (uint8_t mode = 0; mode <= 4U; ++mode) {
            const auto edge_d_wrap =
                InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 0, 255, 9, mode);
            ASSERT_FALSE(edge_d_wrap.has_value()) << static_cast<int>(mode);
            EXPECT_EQ(edge_d_wrap.error().reason, ThreatUnscorableReason::kDependsOnExterior);

            for (const uint8_t bad_w : {uint8_t{254}, uint8_t{255}}) {
                const auto edge_w_wrap =
                    InstantiateEdgeKoThreatTemplate(Color::kBlack, 0, 0, 8, bad_w, mode);
                ASSERT_FALSE(edge_w_wrap.has_value())
                    << static_cast<int>(mode) << " w=" << static_cast<int>(bad_w);
                EXPECT_EQ(edge_w_wrap.error().reason, ThreatUnscorableReason::kDependsOnExterior);
            }
        }
    }
}

TEST(KoThreatBankTest, PartialCaptureOnePlyBensonCounterexampleRejectedAsNotSettled) {
    const BoardState empty_orig;
    const BitMask361 roi = MaskFromSgf({"ss"}); // (18, 18), 1 pt -> required swing > 2.0

    // Exact 9x11 footprint (rows 0..8, cols 0..10 = 99 pts):
    // - settle_weak_stone == true  (positive twin): 58 B / 41 W (82 swing > 2.0), passes VerifyKoThreatProbeBank.
    // - settle_weak_stone == false (counterexample): 56 B / 43 W where (4,7)=W has sole liberty (4,6).
    //   Before fixing 1-ply Benson, playing B@(4,6) captures W(4,7) leaving W_main (41 pts) alive, so it
    //   misclassified 56/43 as settled even though B@(4,6) -> W pass -> B@(4,7) shifts area to 58/41 (diff +4).
    auto build_9x11_bank = [&](bool settle_weak_stone, bool expose_attack_in_allowlist) {
        KoThreatSlot slot;
        slot.template_id = settle_weak_stone ? "partial_cap_58_41_positive"
                                             : "partial_cap_56_43_counterexample";
        slot.owner = Color::kBlack;
        for (uint8_t r = 0; r <= 8U; ++r) {
            for (uint8_t c = 0; c <= 10U; ++c) {
                slot.footprint.set(Coord{r, c});
            }
        }
        slot.guard_zone = OrthogonalNeighbors(slot.footprint) & ~slot.footprint;

        const Coord cash_c{2, 2};
        const Coord trig_c{5, 2};
        const Coord resp_c = settle_weak_stone ? Coord{5, 3} : Coord{6, 3};
        slot.trigger_move = trig_c;
        slot.ignore_cashin_move = cash_c;
        slot.response_move = resp_c;

        for (uint8_t r = 0; r <= 8U; ++r) {
            for (uint8_t c = 0; c <= 10U; ++c) {
                const Coord pt{r, c};
                // Black outer fortress eyes at (1,9) and (3,9)
                if ((r == 1U && c == 9U) || (r == 3U && c == 9U)) {
                    continue;
                }
                if (r == 0U || r == 8U || c == 0U || c >= 8U) {
                    slot.initial_black_stones.set(pt);
                    continue;
                }
                if (c == 7U) {
                    if (pt == Coord{4, 7}) {
                        if (settle_weak_stone) {
                            slot.initial_black_stones.set(pt);
                        } else {
                            slot.initial_white_stones.set(pt); // Isolated 1-liberty W@(4,7)
                        }
                    } else {
                        slot.initial_black_stones.set(pt);
                    }
                    continue;
                }
                // Interior r=1..7, c=1..6
                if (pt == Coord{4, 6}) {
                    if (settle_weak_stone) {
                        slot.initial_black_stones.set(pt);
                    }
                    continue;
                }
                if (pt == cash_c || pt == trig_c || pt == resp_c) {
                    continue;
                }
                if (settle_weak_stone) {
                    const bool is_b_small =
                        (r == 4U && c >= 2U && c <= 4U) ||
                        (r == 5U && c == 4U) ||
                        (r == 6U && c >= 2U && c <= 4U);
                    if (is_b_small) {
                        slot.initial_black_stones.set(pt);
                    } else {
                        slot.initial_white_stones.set(pt);
                    }
                } else {
                    const bool is_b_small =
                        (r == 5U && (c == 3U || c == 4U)) ||
                        (r == 6U && c == 4U);
                    if (is_b_small) {
                        slot.initial_black_stones.set(pt);
                    } else {
                        slot.initial_white_stones.set(pt);
                    }
                }
            }
        }

        if (settle_weak_stone) {
            slot.reference_settled_owner_points = 58;
            slot.reference_settled_responder_points = 41;
            slot.declared_swing = 82; // Ignore captures all 31 White stones -> 99 - (58 - 41) = 82
        } else {
            slot.reference_settled_owner_points = 56;
            slot.reference_settled_responder_points = 43;
            slot.declared_swing = 86;
        }

        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kStrict;
        bank.defender_color = Color::kWhite;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = 1U;
        bank.white_threat_count = 0U;
        bank.board_with_bank.black_stones = slot.initial_black_stones;
        bank.board_with_bank.white_stones = slot.initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = slot.footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        bank.allow_moves_black.set(slot.trigger_move);
        bank.allow_moves_black.set(slot.ignore_cashin_move);
        bank.allow_moves_white.set(slot.response_move);
        if (expose_attack_in_allowlist) {
            bank.allow_moves_black.set(Coord{4, 6});
            bank.allow_moves_black.set(Coord{4, 7});
            bank.allow_moves_white.set(Coord{4, 6});
        }
        bank.slots = {slot};
        bank.total_reference_black_points = slot.reference_settled_owner_points;
        bank.total_reference_white_points = slot.reference_settled_responder_points;
        return bank;
    };

    // 1. Positive twin (58/41 settled): full 4-step verification succeeds with 58 / 41 and swing 82.
    {
        const KoThreatProbeBank settled_bank = build_9x11_bank(true, false);
        const auto ok = VerifyKoThreatProbeBank(settled_bank, empty_orig, roi, 1U, 0U);
        ASSERT_TRUE(ok.has_value()) << ok.error().message;
        ASSERT_EQ(ok->size(), 1U);
        EXPECT_EQ((*ok)[0].response_branch.owner_local_points, 58);
        EXPECT_EQ((*ok)[0].response_branch.responder_local_points, 41);
        EXPECT_EQ((*ok)[0].actual_threat_swing, 82);
    }

    // 2. Partial-capture counterexample (56/43 -> 58/41, both with allowlisted attack and minimal allowlist):
    // First score check in response branch MUST immediately reject with kNotSettled.
    for (const bool expose_allowlist : {true, false}) {
        const KoThreatProbeBank weak_bank = build_9x11_bank(false, expose_allowlist);

        if (expose_allowlist) {
            auto hist = BoardHistory::from_setup(weak_bank.board_with_bank, Color::kBlack);
            ASSERT_TRUE(hist.has_value());
            ASSERT_TRUE(hist->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(Coord{5, 2})}).has_value());
            ASSERT_TRUE(hist->play(ColoredMove{Color::kWhite, MoveOrPass::from_coord(Coord{6, 3})}).has_value());
            ASSERT_TRUE(weak_bank.allow_moves_black.test(Coord{4, 6}));
            ASSERT_TRUE(hist->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(Coord{4, 6})}).has_value());
            EXPECT_FALSE(hist->board().white_stones.test(Coord{4, 7}));
            ASSERT_TRUE(hist->play(ColoredMove{Color::kWhite, MoveOrPass::pass()}).has_value());
            ASSERT_TRUE(weak_bank.allow_moves_black.test(Coord{4, 7}));
            ASSERT_TRUE(hist->play(ColoredMove{Color::kBlack, MoveOrPass::from_coord(Coord{4, 7})}).has_value());
            EXPECT_TRUE(hist->board().black_stones.test(Coord{4, 6}));
            EXPECT_TRUE(hist->board().black_stones.test(Coord{4, 7}));
        }

        const auto rej = VerifyKoThreatProbeBank(weak_bank, empty_orig, roi, 1U, 0U);
        ASSERT_FALSE(rej.has_value());
        EXPECT_EQ(rej.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(rej.error().reason, ThreatUnscorableReason::kNotSettled);
        ASSERT_FALSE(rej.error().partial_records.empty());
        EXPECT_EQ(rej.error().partial_records[0].response_branch.unscorable_reason,
                  ThreatUnscorableReason::kNotSettled);
    }
}

TEST(KoThreatBankTest, CompactCornerAndEdgeTemplatesPassFourStepVerificationAndColorSwap) {
    BoardState dummy_orig;
    dummy_orig.black_stones.set(Coord{9, 9});
    SyncPositionHash(dummy_orig);
    BitMask361 dummy_roi;
    dummy_roi.set(Coord{9, 9});

    auto verify_slot = [&](const KoThreatSlot& slot) {
        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kLenient;
        bank.defender_color = slot.owner;
        bank.roi_area = 1U;
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count = (slot.owner == Color::kBlack) ? 1U : 0U;
        bank.white_threat_count = (slot.owner == Color::kWhite) ? 1U : 0U;
        bank.board_with_bank = dummy_orig;
        bank.board_with_bank.black_stones =
            bank.board_with_bank.black_stones | slot.initial_black_stones;
        bank.board_with_bank.white_stones =
            bank.board_with_bank.white_stones | slot.initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.slots = {slot};
        bank.occupied_points = slot.footprint;
        bank.allow_moves_black = dummy_roi;
        bank.allow_moves_white = dummy_roi;
        if (slot.owner == Color::kBlack) {
            bank.allow_moves_black.set(slot.trigger_move);
            bank.allow_moves_black.set(slot.ignore_cashin_move);
            bank.allow_moves_white.set(slot.response_move);
        } else {
            bank.allow_moves_white.set(slot.trigger_move);
            bank.allow_moves_white.set(slot.ignore_cashin_move);
            bank.allow_moves_black.set(slot.response_move);
        }
        bank.total_reference_black_points = slot.reference_black_points();
        bank.total_reference_white_points = slot.reference_white_points();

        const auto res = VerifyKoThreatProbeBank(
            bank, dummy_orig, dummy_roi, bank.black_threat_count, bank.white_threat_count);
        ASSERT_TRUE(res.has_value()) << slot.template_id << ": " << res.error().message;
        ASSERT_EQ(res->size(), 1U);
        EXPECT_TRUE((*res)[0].passed);
        EXPECT_EQ((*res)[0].actual_threat_swing, slot.declared_swing);
    };

    const std::array<std::pair<uint8_t, uint8_t>, 8> corner_sizes = {{
        {4U, 11U}, {4U, 13U}, {5U, 9U}, {5U, 10U},
        {6U, 7U},  {6U, 8U},  {7U, 7U}, {8U, 8U},
    }};
    for (const auto& [h, w] : corner_sizes) {
        for (const Color owner : {Color::kBlack, Color::kWhite}) {
            for (uint8_t corner_id = 0; corner_id < 4U; ++corner_id) {
                for (const bool transposed : {false, true}) {
                    const auto slot = InstantiateCornerKoThreatTemplate(
                        owner, corner_id, h, w, transposed);
                    ASSERT_TRUE(slot.has_value()) << slot.error().message;
                    verify_slot(*slot);
                }
            }
        }
    }

    const std::array<std::pair<uint8_t, uint8_t>, 3> edge_compact_sizes = {{
        {5U, 7U}, {5U, 8U}, {6U, 7U},
    }};
    for (const auto& [depth, width] : edge_compact_sizes) {
        for (const Color owner : {Color::kBlack, Color::kWhite}) {
            for (uint8_t edge = 0; edge < 4U; ++edge) {
                const auto slot = InstantiateEdgeKoThreatTemplate(
                    owner, edge, 4U, depth, width, 5U);
                ASSERT_TRUE(slot.has_value()) << slot.error().message;
                verify_slot(*slot);
            }
        }
    }

    // Invalid dimensions cleanly rejected
    EXPECT_FALSE(InstantiateCornerKoThreatTemplate(Color::kBlack, 4U, 6U, 7U, false).has_value());
    EXPECT_FALSE(InstantiateCornerKoThreatTemplate(Color::kBlack, 0U, 4U, 10U, false).has_value());
    EXPECT_FALSE(InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, 4U, 7U, 5U).has_value());
}

TEST(KoThreatBankTest, CompactSenteDamesAndNoWallMidEdge128CapRegressionPass) {
    // 1. Verify compact 25-cell corner L (8), 25-cell 3x11 edge (36), and 29-cell 6x5/5x6 interior dames.
    const BoardState empty_board;
    const std::vector<NeutralSenteDamePlacement> all_dames =
        EnumerateNeutralSenteDameCandidates(empty_board, BitMask361{}, 2048U);
    EXPECT_GT(all_dames.size(), 128U);

    std::size_t count_25 = 0U;
    std::size_t count_29 = 0U;
    for (std::size_t i = 0; i < all_dames.size(); ++i) {
        const NeutralSenteDamePlacement& d = all_dames[i];
        const std::size_t fp_cnt = d.footprint.count();
        if (fp_cnt == 25U) {
            ++count_25;
        } else if (fp_cnt == 29U) {
            ++count_29;
        }
        // Exhaustively verify all compact 25-cell dames (44) and a deterministic sample of 29-cell dames.
        if (fp_cnt == 25U || (fp_cnt == 29U && (i % 19U == 0U))) {
            BoardState b;
            b.black_stones = d.black_stones;
            b.white_stones = d.white_stones;
            SyncPositionHash(b);
            BitMask361 ab;
            BitMask361 aw;
            ApplyNeutralSenteDameToAllowMoves(d, ab, aw);
            const auto ok = VerifyNeutralSenteDame(b, d, ab, aw);
            ASSERT_TRUE(ok.has_value()) << "dame footprint=" << fp_cnt << " idx=" << i;
        }
    }
    EXPECT_EQ(count_25, 44U);
    EXPECT_GT(count_29, 0U);

    // 2. Regression for the reviewer's 128-candidate truncation miss:
    //    No-wall mid_edge_ja (AB[ja]AW[ha][hb][ib][jb][kb][ka], ROI 3x5 = 15) must enumerate > 128
    //    candidates and pack all three variants (kStrict, kLenient, kEqual) while strictly preserving
    //    OrthogonalNeighbors(roi_mask) isolation.
    const BoardState ja_board = BoardFromSgfSetup(
        "(;FF[4]GM[1]SZ[19]PL[B]AB[ja]AW[ha][hb][ib][jb][kb][ka])");
    const BitMask361 ja_roi = BoxMask(0U, 7U, 2U, 11U);
    ASSERT_EQ(ja_roi.count(), 15U);

    const std::vector<NeutralSenteDamePlacement> ja_dames =
        EnumerateNeutralSenteDameCandidates(ja_board, ja_roi, 2048U);
    EXPECT_GT(ja_dames.size(), 128U);

    KoThreatInjectionRequest req;
    req.base_board = ja_board;
    req.roi_mask = ja_roi;
    req.forbidden_mask = ja_roi;
    req.defender_color = Color::kBlack;
    req.ko_swing_alpha = 2.0;
    req.enable_neutral_sente_dame = true;

    const auto probes = BuildThreeStateKoProbes(req);
    ASSERT_TRUE(probes.has_value()) << probes.error().message;
    const BitMask361 roi_halo = OrthogonalNeighbors(ja_roi) & ~ja_roi;
    for (const KoThreatProbeBank& bank : *probes) {
        EXPECT_TRUE(bank.sente_dame.enabled);
        for (const KoThreatSlot& s : bank.slots) {
            EXPECT_TRUE((s.footprint & roi_halo).empty());
        }
        for (const KoThreatVerificationRecord& rec : bank.verification_records) {
            EXPECT_TRUE(rec.passed);
            EXPECT_GT(static_cast<double>(rec.actual_threat_swing), 2.0 * static_cast<double>(ja_roi.count()));
        }
    }
}

TEST(KoThreatBankTest, SameOwnerSharedExteriorLibertyRejectedAndSeparatedOrOppositeOwnerPasses) {
    const BitMask361 roi = BoxMask(15U, 15U, 18U, 18U);
    BoardState orig;
    orig.black_stones.set(Coord{16U, 16U});
    SyncPositionHash(orig);

    // Two Black edge_compact_5x7 (total 6x9) slots placed along top edge separated by 1 empty col (c=9):
    // Slot 1 occupies r=0..5, c=0..8; Slot 2 occupies r=0..5, c=10..18.
    // Their footprints are disjoint, guard_zone(s1) & stones(s2) is empty, yet Black border stones at
    // (0..5, 8) and (0..5, 10) share empty exterior liberties (0..5, 9).
    const auto s1 = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, 5U, 7U, 5U);
    const auto s2 = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 10U, 5U, 7U, 5U);
    const auto s2_opp = InstantiateEdgeKoThreatTemplate(Color::kWhite, 0U, 10U, 5U, 7U, 5U);
    ASSERT_TRUE(s1.has_value());
    ASSERT_TRUE(s2.has_value());
    ASSERT_TRUE(s2_opp.has_value());
    ASSERT_TRUE((s1->footprint & s2->footprint).empty());

    auto make_two_slot_bank = [&](const KoThreatSlot& a, const KoThreatSlot& b) {
        KoThreatProbeBank bank;
        bank.variant = ProbeVariant::kEqual;
        bank.defender_color = Color::kBlack;
        bank.roi_area = roi.count();
        bank.ko_swing_alpha = 2.0;
        bank.black_threat_count =
            static_cast<uint32_t>(a.owner == Color::kBlack) +
            static_cast<uint32_t>(b.owner == Color::kBlack);
        bank.white_threat_count =
            static_cast<uint32_t>(a.owner == Color::kWhite) +
            static_cast<uint32_t>(b.owner == Color::kWhite);
        bank.board_with_bank = orig;
        bank.board_with_bank.black_stones =
            orig.black_stones | a.initial_black_stones | b.initial_black_stones;
        bank.board_with_bank.white_stones =
            orig.white_stones | a.initial_white_stones | b.initial_white_stones;
        SyncPositionHash(bank.board_with_bank);
        bank.occupied_points = a.footprint | b.footprint;
        bank.allow_moves_black = roi;
        bank.allow_moves_white = roi;
        for (const KoThreatSlot& s : {a, b}) {
            if (s.owner == Color::kBlack) {
                bank.allow_moves_black.set(s.trigger_move);
                bank.allow_moves_black.set(s.ignore_cashin_move);
                bank.allow_moves_white.set(s.response_move);
            } else {
                bank.allow_moves_white.set(s.trigger_move);
                bank.allow_moves_white.set(s.ignore_cashin_move);
                bank.allow_moves_black.set(s.response_move);
            }
        }
        bank.slots = {a, b};
        bank.total_reference_black_points = a.reference_black_points() + b.reference_black_points();
        bank.total_reference_white_points = a.reference_white_points() + b.reference_white_points();
        return bank;
    };

    // 1. Counterexample: same-owner 1-empty-col gap -> rejected with kMutualInterference at shared col 9.
    {
        const KoThreatProbeBank bad_bank = make_two_slot_bank(*s1, *s2);
        const auto err = VerifyKoThreatProbeBank(bad_bank, orig, roi, 2U, 0U);
        ASSERT_FALSE(err.has_value());
        EXPECT_EQ(err.error().framing_error, FramingError::kKoBankInfeasible);
        EXPECT_EQ(err.error().reason, ThreatUnscorableReason::kMutualInterference);
        ASSERT_TRUE(err.error().offending_coord.has_value());
        EXPECT_EQ(err.error().offending_coord->col, 9U);
    }

    // 2. Positive control A: same-owner separated by >= 2 empty lines (shift s2 to corner_3 along bottom/right or col>=10 row>=7) -> passes!
    {
        const auto s2_sep = InstantiateEdgeKoThreatTemplate(Color::kBlack, 3U, 0U, 5U, 7U, 5U);
        ASSERT_TRUE(s2_sep.has_value());
        const KoThreatProbeBank good_same = make_two_slot_bank(*s1, *s2_sep);
        const auto ok = VerifyKoThreatProbeBank(good_same, orig, roi, 2U, 0U);
        ASSERT_TRUE(ok.has_value()) << ok.error().message;
    }

    // 3. Positive control B: opposite-owner 1-empty-col gap -> allowed and passes!
    {
        const KoThreatProbeBank good_opp = make_two_slot_bank(*s1, *s2_opp);
        const auto ok = VerifyKoThreatProbeBank(good_opp, orig, roi, 1U, 1U);
        ASSERT_TRUE(ok.has_value()) << ok.error().message;
    }

    // 4. Full BuildThreeStateKoProbes on tight 5x5 interior box guarantees 0 same-owner shared real liberties on S/L/E.
    {
        const BoardState dd_board = BoardFromSgfSetup(
            "(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[bb][cb][db][eb][fb][bf][cf][df][ef][ff][bc][bd][be][fc][fd][fe])");
        const BitMask361 dd_roi = BoxMask(1U, 1U, 5U, 5U);
        KoThreatInjectionRequest dd_req;
        dd_req.base_board = dd_board;
        dd_req.roi_mask = dd_roi;
        dd_req.forbidden_mask = dd_roi;
        dd_req.defender_color = Color::kBlack;
        dd_req.ko_swing_alpha = 2.0;
        dd_req.enable_neutral_sente_dame = true;
        const auto probes = BuildThreeStateKoProbes(dd_req);
        ASSERT_TRUE(probes.has_value()) << probes.error().message;
        for (const KoThreatProbeBank& bank : *probes) {
            const BitMask361 bank_b = SanitizeMask(bank.board_with_bank.black_stones);
            const BitMask361 bank_w = SanitizeMask(bank.board_with_bank.white_stones);
            const BitMask361 empty = kAllBoardPointsMask & ~(bank_b | bank_w);
            std::vector<BitMask361> slot_libs(bank.slots.size());
            for (std::size_t i = 0; i < bank.slots.size(); ++i) {
                const BitMask361 fp = SanitizeMask(bank.slots[i].footprint);
                BitMask361 rem = (bank_b | bank_w) & fp;
                while (!rem.empty()) {
                    const uint16_t pt = FirstPointIndex(rem);
                    const BitMask361& stones = bank_b.test(pt) ? bank_b : bank_w;
                    const BitMask361 ch = FloodFillComponent(SinglePointMask(pt), stones);
                    slot_libs[i] = slot_libs[i] | (OrthogonalNeighbors(ch) & empty);
                    rem = rem & ~ch;
                }
            }
            for (std::size_t i = 0; i < bank.slots.size(); ++i) {
                for (std::size_t j = i + 1U; j < bank.slots.size(); ++j) {
                    if (bank.slots[i].owner == bank.slots[j].owner) {
                        EXPECT_TRUE((slot_libs[i] & slot_libs[j]).empty());
                    }
                }
            }
        }
    }
}

} // namespace
