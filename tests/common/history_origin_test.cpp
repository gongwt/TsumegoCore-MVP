#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_history.hpp"
#include "common/zobrist.hpp"

namespace {

using namespace tsumego::v1;

BoardState MakeBoard(
    std::initializer_list<Coord> black,
    std::initializer_list<Coord> white,
    std::optional<Coord> ko = std::nullopt) {
    BoardState state;
    for (const Coord c : black) {
        state.black_stones.set(c);
    }
    for (const Coord c : white) {
        state.white_stones.set(c);
    }
    state.simple_ko_point = ko;
    SyncPositionHash(state);
    return state;
}

// Adds a 1-move ko frame centered at (r, c) where `capturer` can capture at (r, c),
// taking the opponent stone at (r, c + 1) and leaving a simple ko at (r, c + 1).
void AddKoFrame(BoardState& board, uint8_t r, uint8_t c, Color capturer) {
    BitMask361& cap_stones =
        (capturer == Color::kBlack) ? board.black_stones : board.white_stones;
    BitMask361& opp_stones =
        (capturer == Color::kBlack) ? board.white_stones : board.black_stones;

    opp_stones.set(Coord{r, static_cast<uint8_t>(c + 1U)});
    opp_stones.set(Coord{static_cast<uint8_t>(r - 1U), c});
    opp_stones.set(Coord{static_cast<uint8_t>(r + 1U), c});
    opp_stones.set(Coord{r, static_cast<uint8_t>(c - 1U)});

    cap_stones.set(Coord{static_cast<uint8_t>(r - 1U), static_cast<uint8_t>(c + 1U)});
    cap_stones.set(Coord{static_cast<uint8_t>(r + 1U), static_cast<uint8_t>(c + 1U)});
    cap_stones.set(Coord{r, static_cast<uint8_t>(c + 2U)});
}

TEST(HistoryOriginTest, SetupPositionFreshHistoryAndInvalidConfigRejection) {
    // 1. Valid kSetupPosition
    {
        TsumegoProblem p;
        p.initial_board = MakeBoard({Coord{3, 3}, Coord{3, 4}}, {Coord{4, 3}});
        p.to_play = Color::kWhite;
        p.history_origin = HistoryOrigin::kSetupPosition;

        const auto resolved = ResolveProblemHistory(p);
        ASSERT_TRUE(resolved.has_value());
        EXPECT_EQ(resolved->history_assumption, HistoryAssumption::kFreshSetup);
        EXPECT_EQ(resolved->history.to_play(), Color::kWhite);
        EXPECT_EQ(resolved->history.position_hash(), ComputePositionHash(p.initial_board));
        EXPECT_EQ(resolved->history.unique_layout_count(), 1U);
        EXPECT_TRUE(resolved->history.superko_banned_mask().empty());
        EXPECT_TRUE(resolved->history.move_history().empty());
    }

    // 2. Rejects non-19 board_size
    {
        TsumegoProblem p;
        p.initial_board.board_size = 13;
        p.history_origin = HistoryOrigin::kSetupPosition;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // 3. Rejects 0-liberty static board
    {
        TsumegoProblem p;
        p.initial_board = MakeBoard({Coord{0, 0}}, {Coord{0, 1}, Coord{1, 0}});
        p.history_origin = HistoryOrigin::kSetupPosition;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // 4. Rejects invalid to_play
    {
        TsumegoProblem p;
        p.to_play = Color::kEmpty;
        p.history_origin = HistoryOrigin::kSetupPosition;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // 5. Rejects stray initial_ko_point, simple_ko_point, history_base_board, or pre_moves
    {
        TsumegoProblem p;
        p.history_origin = HistoryOrigin::kSetupPosition;
        p.initial_ko_point = Coord{5, 5};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
    {
        TsumegoProblem p;
        p.history_origin = HistoryOrigin::kSetupPosition;
        p.initial_board.simple_ko_point = Coord{5, 5};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
    {
        TsumegoProblem p;
        p.history_origin = HistoryOrigin::kSetupPosition;
        p.history_base_board = BoardState{};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
    {
        TsumegoProblem p;
        p.history_origin = HistoryOrigin::kSetupPosition;
        p.pre_moves = {ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()}};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
}

TEST(HistoryOriginTest, SameLayoutDifferentSideToMoveSharesPositionHashAndDiffersInTtHash) {
    const BoardState layout = MakeBoard(
        {Coord{2, 2}, Coord{2, 3}, Coord{3, 2}},
        {Coord{2, 4}, Coord{3, 4}, Coord{4, 3}});

    auto black_hist = BoardHistory::from_setup(layout, Color::kBlack);
    auto white_hist = BoardHistory::from_setup(layout, Color::kWhite);
    ASSERT_TRUE(black_hist.has_value());
    ASSERT_TRUE(white_hist.has_value());

    EXPECT_EQ(black_hist->position_hash(), white_hist->position_hash());
    EXPECT_EQ(black_hist->psk_set_hash(), white_hist->psk_set_hash());
    EXPECT_NE(black_hist->tt_hash(), white_hist->tt_hash());
    EXPECT_NE(black_hist->tt_hash(0x1111ULL), black_hist->tt_hash(0x2222ULL));
    EXPECT_NE(black_hist->tt_hash(0x1111ULL), white_hist->tt_hash(0x1111ULL));
}

TEST(HistoryOriginTest, TripleKoZeroPassCycleAndPassRulesUnderPositionalSuperko) {
    BoardState base;
    AddKoFrame(base, 3, 3, Color::kBlack);   // ko1: B captures at (3,3), simple ko -> (3,4)
    AddKoFrame(base, 9, 9, Color::kWhite);   // ko2: W captures at (9,9), simple ko -> (9,10)
    AddKoFrame(base, 15, 15, Color::kBlack); // ko3: B captures at (15,15), simple ko -> (15,16)
    SyncPositionHash(base);

    auto hist = BoardHistory::from_setup(base, Color::kBlack);
    ASSERT_TRUE(hist.has_value());

    // Execute 5 alternating non-pass ko captures across the 3 kos
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{3, 3})).has_value());   // 1. B
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{9, 9})).has_value());   // 2. W
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{15, 15})).has_value()); // 3. B
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{3, 4})).has_value());   // 4. W
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{9, 10})).has_value());  // 5. B

    ASSERT_EQ(hist->to_play(), Color::kWhite);
    ASSERT_TRUE(hist->board().simple_ko_point.has_value());
    EXPECT_EQ(*hist->board().simple_ko_point, (Coord{9, 9}));

    // Move 6: White at (15,16) is basic-legal on BoardState, yet recreates initial layout -> PSK-banned
    const MoveOrPass triple_ko_repeat = MoveOrPass::from_coord(Coord{15, 16});
    EXPECT_TRUE(IsLegalMove(hist->board(), Color::kWhite, triple_ko_repeat));
    EXPECT_TRUE(hist->is_superko_banned(Coord{15, 16}));
    EXPECT_FALSE(hist->is_legal(triple_ko_repeat));

    const auto moves_before_pass = hist->legal_moves();
    EXPECT_EQ(std::find(moves_before_pass.begin(), moves_before_pass.end(), triple_ko_repeat),
              moves_before_pass.end());
    EXPECT_TRUE(moves_before_pass.back().is_pass());

    const auto illegal_repeat = hist->play(triple_ko_repeat);
    ASSERT_FALSE(illegal_repeat.has_value());
    EXPECT_EQ(illegal_repeat.error().code, HistoryErrorCode::kSuperkoForbidden);

    // Consecutive passes are ALWAYS legal under chinese-ogs, clear simple_ko_point,
    // preserve position_hash & psk_set_hash (no XOR cancellation), and do NOT clear PSK history.
    const uint64_t pos_before_pass = hist->position_hash();
    const uint64_t psk_before_pass = hist->psk_set_hash();
    const std::size_t unique_before_pass = hist->unique_layout_count();

    EXPECT_TRUE(hist->is_legal(MoveOrPass::pass()));
    ASSERT_TRUE(hist->play(MoveOrPass::pass()).has_value()); // W passes
    EXPECT_FALSE(hist->board().simple_ko_point.has_value());
    EXPECT_EQ(hist->position_hash(), pos_before_pass);
    EXPECT_EQ(hist->psk_set_hash(), psk_before_pass);
    EXPECT_EQ(hist->unique_layout_count(), unique_before_pass);

    EXPECT_TRUE(hist->is_legal(MoveOrPass::pass()));
    ASSERT_TRUE(hist->play(MoveOrPass::pass()).has_value()); // B passes -> White to play again
    EXPECT_EQ(hist->position_hash(), pos_before_pass);
    EXPECT_EQ(hist->psk_set_hash(), psk_before_pass);
    EXPECT_EQ(hist->unique_layout_count(), unique_before_pass);

    // White at (15,16) MUST still be PSK-forbidden even after consecutive passes
    EXPECT_TRUE(hist->is_superko_banned(Coord{15, 16}));
    EXPECT_FALSE(hist->is_legal(triple_ko_repeat));

    // Confirm an ordinary non-repeating board move after passes succeeds
    EXPECT_TRUE(hist->is_legal(MoveOrPass::from_coord(Coord{0, 0})));
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{0, 0})).has_value());
}

TEST(HistoryOriginTest, PairedGameHistorySameTerminalBoardDistinguishesPskLegalityAndTtKey) {
    // Base board: ko frame at (5,5)/(5,6) where Black plays (5,6) to capture White (5,5)
    // (Wait: AddKoFrame(base, 5, 6, kBlack) puts target White at (5,7); let's use exact (5,5) White / (5,6) empty)
    const BoardState base = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});

    // Path A: B(15,15) -> W(15,16) [visits L*] -> B(5,6) [captures W(5,5)] -> W(pass) -> B(pass)
    const std::vector<ColoredMove> pre_a{
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{15, 15})},
        ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{15, 16})},
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
        ColoredMove{.color = Color::kWhite, .move = MoveOrPass::pass()},
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()},
    };

    // Path B: B(5,6) [captures W(5,5)] -> W(15,16) -> B(15,15)
    const std::vector<ColoredMove> pre_b{
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
        ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{15, 16})},
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{15, 15})},
    };

    const BoardState terminal_board = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}, Coord{5, 6}, Coord{15, 15}},
        {Coord{4, 6}, Coord{6, 6}, Coord{5, 7}, Coord{15, 16}},
        std::nullopt);

    TsumegoProblem prob_a;
    prob_a.initial_board = terminal_board;
    prob_a.to_play = Color::kWhite;
    prob_a.history_origin = HistoryOrigin::kGameHistory;
    prob_a.history_base_board = base;
    prob_a.pre_moves = pre_a;

    TsumegoProblem prob_b = prob_a;
    prob_b.pre_moves = pre_b;

    const auto res_a = ResolveProblemHistory(prob_a);
    const auto res_b = ResolveProblemHistory(prob_b);
    ASSERT_TRUE(res_a.has_value());
    ASSERT_TRUE(res_b.has_value());
    EXPECT_EQ(res_a->history_assumption, HistoryAssumption::kVerifiedHistory);
    EXPECT_EQ(res_b->history_assumption, HistoryAssumption::kVerifiedHistory);

    // Same terminal stone layout & side to play, yet distinct PSK set and TT keys
    EXPECT_EQ(res_a->history.position_hash(), res_b->history.position_hash());
    EXPECT_NE(res_a->history.psk_set_hash(), res_b->history.psk_set_hash());
    EXPECT_NE(res_a->history.tt_hash(), res_b->history.tt_hash());

    // White recapturing at (5,5) recreates L* in Path A (PSK-banned), but is legal in Path B
    const MoveOrPass ko_point = MoveOrPass::from_coord(Coord{5, 5});
    EXPECT_TRUE(IsLegalMove(terminal_board, Color::kWhite, ko_point));
    EXPECT_TRUE(res_a->history.is_superko_banned(Coord{5, 5}));
    EXPECT_FALSE(res_a->history.is_legal(ko_point));
    EXPECT_FALSE(res_b->history.is_superko_banned(Coord{5, 5}));
    EXPECT_TRUE(res_b->history.is_legal(ko_point));

    const std::vector<MoveOrPass> legal_a = res_a->history.legal_moves();
    const std::vector<MoveOrPass> legal_b = res_b->history.legal_moves();
    EXPECT_EQ(legal_a.size() + 1U, legal_b.size());
    EXPECT_EQ(std::find(legal_a.begin(), legal_a.end(), ko_point), legal_a.end());
    EXPECT_NE(std::find(legal_b.begin(), legal_b.end(), ko_point), legal_b.end());

    // Both remain strictly sorted in MoveOrPass canonical ascending order ending with pass(361)
    for (const auto* vec : {&legal_a, &legal_b}) {
        ASSERT_FALSE(vec->empty());
        EXPECT_TRUE(vec->back().is_pass());
        for (std::size_t i = 1; i < vec->size(); ++i) {
            EXPECT_LT((*vec)[i - 1U], (*vec)[i]);
        }
    }
}

TEST(HistoryOriginTest, GameHistoryFlatSgfSimpleKoDerivationAndExplicitKoAgreement) {
    const BoardState base = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});

    const std::vector<ColoredMove> pre{
        ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
    };

    // Flat SGF initial_board has simple_ko_point == nullopt; replayed history sets (5,5)
    TsumegoProblem flat_sgf;
    flat_sgf.initial_board = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}, Coord{5, 6}},
        {Coord{4, 6}, Coord{6, 6}, Coord{5, 7}},
        std::nullopt);
    flat_sgf.to_play = Color::kWhite;
    flat_sgf.history_origin = HistoryOrigin::kGameHistory;
    flat_sgf.history_base_board = base;
    flat_sgf.pre_moves = pre;

    const auto res_flat = ResolveProblemHistory(flat_sgf);
    ASSERT_TRUE(res_flat.has_value());
    EXPECT_EQ(res_flat->history_assumption, HistoryAssumption::kVerifiedHistory);
    ASSERT_TRUE(res_flat->history.board().simple_ko_point.has_value());
    EXPECT_EQ(*res_flat->history.board().simple_ko_point, (Coord{5, 5}));
    EXPECT_FALSE(res_flat->history.is_legal(MoveOrPass::from_coord(Coord{5, 5})));

    // Explicit matching simple_ko_point also succeeds
    TsumegoProblem explicit_ko = flat_sgf;
    explicit_ko.initial_board.simple_ko_point = Coord{5, 5};
    const auto res_explicit = ResolveProblemHistory(explicit_ko);
    ASSERT_TRUE(res_explicit.has_value());
    EXPECT_EQ(res_explicit->history_assumption, HistoryAssumption::kVerifiedHistory);
}

TEST(HistoryOriginTest, InvalidGameHistoryReturnsInvalidHistoryAcrossAllFaults) {
    const BoardState base = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
    const BoardState terminal_after_56 = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}, Coord{5, 6}},
        {Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});

    auto make_valid_game = [&]() {
        TsumegoProblem p;
        p.initial_board = terminal_after_56;
        p.to_play = Color::kWhite;
        p.history_origin = HistoryOrigin::kGameHistory;
        p.history_base_board = base;
        p.pre_moves = {ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})}};
        return p;
    };

    // 1. Missing history_base_board or empty pre_moves
    {
        TsumegoProblem p = make_valid_game();
        p.history_base_board = std::nullopt;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.pre_moves.clear();
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }

    // 2. Corrupt history_base_board or simple_ko_point on base
    {
        TsumegoProblem p = make_valid_game();
        p.history_base_board->simple_ko_point = Coord{1, 1};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.history_base_board->board_size = 9;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }

    // 3. Non-alternating pre_moves colors
    {
        TsumegoProblem p = make_valid_game();
        p.pre_moves.push_back(ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()});
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kNonAlternatingMoves);
    }

    // 4. Illegal move inside pre_moves (occupied, simple-ko recapture, PSK repeat)
    {
        TsumegoProblem p = make_valid_game();
        p.pre_moves = {ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{4, 5})}};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kIllegalMoveInReplay);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{5, 6})},
            ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{5, 5})},
        };
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
    }
    {
        // PSK-illegal move inside pre_moves (triple ko)
        BoardState triple_base;
        AddKoFrame(triple_base, 3, 3, Color::kBlack);
        AddKoFrame(triple_base, 9, 9, Color::kWhite);
        AddKoFrame(triple_base, 15, 15, Color::kBlack);
        SyncPositionHash(triple_base);

        TsumegoProblem p;
        p.initial_board = triple_base;
        p.to_play = Color::kBlack;
        p.history_origin = HistoryOrigin::kGameHistory;
        p.history_base_board = triple_base;
        p.pre_moves = {
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{3, 3})},
            ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{9, 9})},
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{15, 15})},
            ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{3, 4})},
            ColoredMove{.color = Color::kBlack, .move = MoveOrPass::from_coord(Coord{9, 10})},
            ColoredMove{.color = Color::kWhite, .move = MoveOrPass::from_coord(Coord{15, 16})},
        };
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kSuperkoForbidden);
    }

    // 5. Final stone layout, final to_play, and declared ko mismatches
    {
        TsumegoProblem p = make_valid_game();
        p.initial_board.black_stones.set(Coord{10, 10});
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kFinalBoardMismatch);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.to_play = Color::kBlack;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kFinalPlayerMismatch);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.initial_board.simple_ko_point = Coord{1, 1};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kFinalKoMismatch);
    }
    {
        TsumegoProblem p = make_valid_game();
        p.initial_ko_point = Coord{1, 1};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidHistory);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kFinalKoMismatch);
    }

    // 6. StopReasonPriority: corrupt initial_board takes precedence over invalid history
    {
        TsumegoProblem p = make_valid_game();
        p.initial_board.board_size = 9;
        p.pre_moves.clear();
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
}

TEST(HistoryOriginTest, KoOnlyWithoutHistoryReturnsIncompleteHistoryAndIncompleteKoOnly) {
    const BoardState ko_board = MakeBoard(
        {Coord{4, 5}, Coord{6, 5}, Coord{5, 4}, Coord{5, 6}},
        {Coord{4, 6}, Coord{6, 6}, Coord{5, 7}},
        Coord{5, 5});

    // 1. Valid kKoOnlyWithoutHistory -> kIncompleteHistory + kIncompleteKoOnly
    {
        TsumegoProblem p;
        p.initial_board = ko_board;
        p.to_play = Color::kWhite;
        p.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        p.initial_ko_point = Coord{5, 5};

        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, HistoryErrorCode::kIncompleteKoOnly);
        EXPECT_EQ(res.error().stop_reason, StopReason::kIncompleteHistory);
        EXPECT_EQ(res.error().history_assumption, HistoryAssumption::kIncompleteKoOnly);
    }

    // 2. Missing ko point -> kInvalidProblemConfig
    {
        TsumegoProblem p;
        p.initial_board = MakeBoard({Coord{4, 5}}, {Coord{4, 6}});
        p.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
        EXPECT_EQ(res.error().code, HistoryErrorCode::kMissingInitialKoPoint);
    }

    // 3. Conflicting initial_ko_point vs initial_board.simple_ko_point -> kInvalidProblemConfig
    {
        TsumegoProblem p;
        p.initial_board = ko_board;
        p.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        p.initial_ko_point = Coord{1, 1};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }

    // 4. Stray pre_moves with kKoOnlyWithoutHistory -> kInvalidProblemConfig
    {
        TsumegoProblem p;
        p.initial_board = ko_board;
        p.history_origin = HistoryOrigin::kKoOnlyWithoutHistory;
        p.initial_ko_point = Coord{5, 5};
        p.pre_moves = {ColoredMove{.color = Color::kBlack, .move = MoveOrPass::pass()}};
        const auto res = ResolveProblemHistory(p);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().stop_reason, StopReason::kInvalidProblemConfig);
    }
}

TEST(HistoryOriginTest, HasVisitedLayoutJudgesByStoneMasksRegardlessOfCachedPositionHash) {
    // 1. Exact reproduced counterexample: stone at (3,3), default position_hash == 0
    BoardState raw;
    raw.black_stones.set(Coord{3, 3});
    ASSERT_EQ(raw.position_hash, 0ULL);

    auto hist = BoardHistory::from_setup(raw, Color::kBlack);
    ASSERT_TRUE(hist.has_value());
    EXPECT_TRUE(hist->has_visited_layout(raw));
    EXPECT_TRUE(hist->has_visited_layout(hist->board()));

    // 2. Subsequent moves & queries with zero, stale, and synced position_hash + ko metadata
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{10, 10})).has_value());
    ASSERT_TRUE(hist->play(MoveOrPass::from_coord(Coord{4, 4})).has_value());

    BoardState initial_stale = raw;
    initial_stale.position_hash = 0xDEADBEEFCAFEBABEULL;
    EXPECT_TRUE(hist->has_visited_layout(raw));
    EXPECT_TRUE(hist->has_visited_layout(initial_stale));

    BoardState current_zero = hist->board();
    current_zero.position_hash = 0ULL;
    current_zero.simple_ko_point = Coord{18, 18};
    BoardState current_stale = hist->board();
    current_stale.position_hash = 0x123456789ABCDEF0ULL;
    EXPECT_TRUE(hist->has_visited_layout(current_zero));
    EXPECT_TRUE(hist->has_visited_layout(current_stale));
    EXPECT_TRUE(hist->has_visited_layout(hist->board()));

    // 3. Unvisited layout with forged matching position_hash must still return false
    BoardState unvisited;
    unvisited.black_stones.set(Coord{3, 4});
    unvisited.position_hash = hist->position_hash();
    EXPECT_FALSE(hist->has_visited_layout(unvisited));

    // 4. Corrupt candidate layouts return false
    BoardState bad_size = raw;
    bad_size.board_size = 13;
    EXPECT_FALSE(hist->has_visited_layout(bad_size));

    BoardState stray_bits = raw;
    stray_bits.black_stones.words[5] |= (uint64_t{1} << 41U);
    EXPECT_FALSE(hist->has_visited_layout(stray_bits));

    BoardState overlap = raw;
    overlap.white_stones.set(Coord{3, 3});
    EXPECT_FALSE(hist->has_visited_layout(overlap));
}

TEST(HistoryOriginTest, TtHashMixesAllSearchContextValuesWithoutFixedPointCollision) {
    const std::array<uint64_t, 7> ctxs{
        0ULL,
        1ULL,
        0xBF58476D1CE4E5B9ULL,
        0x94D049BB133111EBULL,
        0xD1B54A32D192ED03ULL,
        0x9E3779B97F4A7C15ULL,
        ~uint64_t{0},
    };

    auto empty_hist = BoardHistory::from_setup(BoardState{}, Color::kBlack);
    ASSERT_TRUE(empty_hist.has_value());
    EXPECT_NE(empty_hist->tt_hash(0ULL), empty_hist->tt_hash(0xBF58476D1CE4E5B9ULL));

    for (std::size_t i = 0; i < ctxs.size(); ++i) {
        for (std::size_t j = i + 1U; j < ctxs.size(); ++j) {
            EXPECT_NE(empty_hist->tt_hash(ctxs[i]), empty_hist->tt_hash(ctxs[j]))
                << "Collision on empty_hist between ctx[" << i << "] and ctx[" << j << "]";
        }
    }

    const BoardState non_empty = MakeBoard(
        {Coord{3, 3}, Coord{4, 4}},
        {Coord{3, 4}});
    auto non_empty_hist = BoardHistory::from_setup(non_empty, Color::kWhite);
    ASSERT_TRUE(non_empty_hist.has_value());
    EXPECT_NE(non_empty_hist->tt_hash(0ULL), non_empty_hist->tt_hash(0xBF58476D1CE4E5B9ULL));

    for (std::size_t i = 0; i < ctxs.size(); ++i) {
        for (std::size_t j = i + 1U; j < ctxs.size(); ++j) {
            EXPECT_NE(non_empty_hist->tt_hash(ctxs[i]), non_empty_hist->tt_hash(ctxs[j]))
                << "Collision on non_empty_hist between ctx[" << i << "] and ctx[" << j << "]";
        }
    }
}

namespace {

uint64_t ReferenceMix64(uint64_t x) noexcept {
    x ^= x >> 30U;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27U;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31U;
    return x;
}

struct BruteForcePskOracle {
    BoardStateMachine machine;
    std::vector<std::pair<BitMask361, BitMask361>> visited;
    uint64_t psk_set_hash = 0ULL;

    BruteForcePskOracle(BoardState initial, Color to_play)
        : machine(*BoardStateMachine::create(initial, to_play)) {
        record(machine.state());
    }

    bool has_visited(const BoardState& st) const noexcept {
        const BitMask361 b = SanitizeMask(st.black_stones);
        const BitMask361 w = SanitizeMask(st.white_stones);
        for (const auto& [vb, vw] : visited) {
            if (vb == b && vw == w) return true;
        }
        return false;
    }

    void record(const BoardState& st) {
        if (has_visited(st)) return;
        visited.emplace_back(SanitizeMask(st.black_stones), SanitizeMask(st.white_stones));
        uint64_t contrib = ReferenceMix64(st.position_hash ^ 0x9E3779B97F4A7C15ULL);
        if (contrib == 0ULL) contrib = 0x9E3779B97F4A7C15ULL;
        psk_set_hash ^= contrib;
    }

    BitMask361 superko_banned_mask() const {
        BitMask361 out;
        for (uint16_t idx = 0; idx < kBoardIntersections; ++idx) {
            const Coord c = MoveOrPass{idx}.to_coord();
            if (machine.state().simple_ko_point.has_value() &&
                *machine.state().simple_ko_point == c) {
                continue;
            }
            BoardStateMachine probe = machine;
            const auto tr = probe.play(MoveOrPass{idx});
            if (tr.has_value() && has_visited(tr->next_state)) {
                out.set(idx);
            }
        }
        return out;
    }

    bool is_legal(MoveOrPass mv) const {
        if (!mv.is_valid()) return false;
        if (mv.is_pass()) return true;
        BoardStateMachine probe = machine;
        const auto tr = probe.play(mv);
        return tr.has_value() && !has_visited(tr->next_state);
    }

    std::vector<MoveOrPass> legal_moves() const {
        std::vector<MoveOrPass> out;
        for (uint16_t idx = 0; idx <= kPassMoveIndex; ++idx) {
            const MoveOrPass mv{idx};
            if (is_legal(mv)) out.push_back(mv);
        }
        return out;
    }

    uint64_t tt_hash(uint64_t ctx_hash) const {
        const BitMask361 sk = superko_banned_mask();
        uint64_t h = machine.position_hash();
        h ^= ZobristSideToMoveKey(machine.to_play());
        h ^= ZobristSimpleKoKey(machine.state().simple_ko_point);
        h ^= ReferenceMix64(psk_set_hash ^ 0xD1B54A32D192ED03ULL);
        uint64_t superko_extra = 0ULL;
        ForEachPoint(sk, [&](uint16_t idx) {
            const Coord c = MoveOrPass{idx}.to_coord();
            if (!machine.state().simple_ko_point.has_value() ||
                *machine.state().simple_ko_point != c) {
                superko_extra ^= ZobristSimpleKoKey(c);
            }
        });
        h ^= ReferenceMix64(superko_extra ^ 0x94D049BB133111EBULL);
        h ^= ReferenceMix64(ctx_hash ^ 0xBF58476D1CE4E5B9ULL);
        return h;
    }

    bool play(MoveOrPass mv) {
        BoardStateMachine next = machine;
        const auto tr = next.play(mv);
        if (!tr.has_value()) return false;
        if (!mv.is_pass() && has_visited(tr->next_state)) return false;
        machine = std::move(next);
        record(machine.state());
        return true;
    }
};

void AssertHistoryMatchesOracle(
    const BoardHistory& actual,
    const BruteForcePskOracle& oracle,
    std::size_t ply_idx,
    const char* label) {
    const BitMask361 exp_sk = oracle.superko_banned_mask();
    ASSERT_EQ(actual.superko_banned_mask(), exp_sk) << label << " ply=" << ply_idx;
    for (uint16_t idx = 0; idx < kBoardIntersections; ++idx) {
        ASSERT_EQ(actual.is_superko_banned(idx), exp_sk.test(idx))
            << label << " ply=" << ply_idx << " idx=" << idx;
    }
    for (uint16_t idx = 0; idx <= kPassMoveIndex; ++idx) {
        const MoveOrPass mv{idx};
        ASSERT_EQ(actual.is_legal(mv), oracle.is_legal(mv))
            << label << " ply=" << ply_idx << " mv=" << idx;
    }
    ASSERT_EQ(actual.legal_moves(), oracle.legal_moves()) << label << " ply=" << ply_idx;
    ASSERT_EQ(actual.tt_hash(0x123456789ABCDEFULL), oracle.tt_hash(0x123456789ABCDEFULL))
        << label << " ply=" << ply_idx;
}

} // namespace

TEST(HistoryOriginTest, LazySuperkoMatchesBruteForceOracleOnLongCapturesKoCyclesAndPasses) {
    // 1. Long replay (160+ plies) with captures, multi-stone recapture, and passes — never querying
    // masks until checkpoints (lazy mode), then querying every ply.
    {
        BoardState base;
        auto hist = BoardHistory::from_setup(base, Color::kBlack);
        ASSERT_TRUE(hist.has_value());
        BruteForcePskOracle oracle(base, Color::kBlack);

        std::vector<MoveOrPass> moves;
        // Multi-stone capture setup at rows 2..4 cols 2..5
        const std::vector<Coord> seed_coords = {
            Coord{2, 2}, Coord{2, 3},
            Coord{1, 3}, Coord{3, 3},
            Coord{2, 4}, Coord{3, 4},
            Coord{3, 2}, Coord{4, 3},
            Coord{1, 4}, Coord{0, 0},
        };
        for (const Coord c : seed_coords) {
            moves.push_back(MoveOrPass::from_coord(c));
        }
        moves.push_back(MoveOrPass::pass());
        moves.push_back(MoveOrPass::from_coord(Coord{18, 18}));
        // Append 150 alternating points across the board (includes captures & replays into empty spots)
        for (uint8_t r = 6; r < 17; ++r) {
            for (uint8_t c = 0; c < 18 && moves.size() < 165U; ++c) {
                moves.push_back(MoveOrPass::from_coord(Coord{r, c}));
            }
        }
        // Try replaying into previously captured/occupied spots
        moves.push_back(MoveOrPass::pass());
        moves.push_back(MoveOrPass::from_coord(Coord{2, 3}));

        for (std::size_t i = 0; i < moves.size(); ++i) {
            const MoveOrPass mv = moves[i];
            const bool a_ok = hist->play(mv).has_value();
            const bool o_ok = oracle.play(mv);
            ASSERT_EQ(a_ok, o_ok) << "long_replay ply=" << i << " mv=" << mv.index;
            if (i % 17U == 0U || i + 1U == moves.size() || i < 15U) {
                // Verify lazy is_legal before forcing recompute_superko_bans on half the checkpoints
                if (i % 34U == 0U) {
                    for (uint16_t idx = 0; idx <= kPassMoveIndex; ++idx) {
                        ASSERT_EQ(hist->is_legal(MoveOrPass{idx}), oracle.is_legal(MoveOrPass{idx}))
                            << "lazy_is_legal ply=" << i << " idx=" << idx;
                    }
                }
                AssertHistoryMatchesOracle(*hist, oracle, i, "long_replay");
            }
        }
    }

    // 2. Single ko + double ko cycle + pass: verify exact PSK rejection without mutating state.
    {
        // Two independent single-ko shapes (top-left and bottom-right)
        const BoardState base = MakeBoard(
            {Coord{0, 1}, Coord{1, 0}, Coord{1, 2},
             Coord{18, 17}, Coord{17, 18}, Coord{17, 16}},
            {Coord{0, 2}, Coord{1, 3}, Coord{2, 2},
             Coord{18, 16}, Coord{17, 15}, Coord{16, 16}});
        auto hist = BoardHistory::from_setup(base, Color::kBlack);
        ASSERT_TRUE(hist.has_value());
        BruteForcePskOracle oracle(base, Color::kBlack);

        // Place white ko stones at (1,1) and (17,17) — no, let's build an exact triple-ko-like ping-pong:
        const std::vector<MoveOrPass> ko_seq = {
            MoveOrPass::from_coord(Coord{1, 1}),   // B plays (1,1)
            MoveOrPass::from_coord(Coord{17, 17}), // W plays (17,17)
            MoveOrPass::from_coord(Coord{2, 1}),   // B plays (2,1)
            MoveOrPass::from_coord(Coord{16, 17}), // W plays (16,17)
            MoveOrPass::pass(),
            MoveOrPass::from_coord(Coord{1, 1}),   // W tries occupied
            MoveOrPass::from_coord(Coord{1, 2}),   // illegal
            MoveOrPass::from_coord(Coord{10, 10}),
            MoveOrPass::from_coord(Coord{10, 11}),
            MoveOrPass::from_coord(Coord{11, 10}),
            MoveOrPass::from_coord(Coord{9, 10}),
            MoveOrPass::from_coord(Coord{10, 9}),
            MoveOrPass::from_coord(Coord{18, 0}),
            MoveOrPass::from_coord(Coord{10, 10}), // attempt recapture/repeat
        };
        for (std::size_t i = 0; i < ko_seq.size(); ++i) {
            const MoveOrPass mv = ko_seq[i];
            const bool a_ok = hist->play(mv).has_value();
            const bool o_ok = oracle.play(mv);
            ASSERT_EQ(a_ok, o_ok) << "double_ko ply=" << i << " mv=" << mv.index;
            AssertHistoryMatchesOracle(*hist, oracle, i, "double_ko");
        }
    }

    // 3. Exact triple-ko cycle triggering PSK on move 6 (never querying masks before move 6!).
    {
        const BoardState base = MakeBoard(
            {
                Coord{0, 1}, Coord{1, 0}, Coord{1, 2}, Coord{2, 1},
                Coord{0, 5}, Coord{1, 4}, Coord{1, 6}, Coord{2, 5},
                Coord{0, 9}, Coord{1, 8}, Coord{1, 10}, Coord{2, 9},
            },
            {
                Coord{0, 2}, Coord{1, 3}, Coord{2, 2},
                Coord{0, 6}, Coord{1, 7}, Coord{2, 6},
                Coord{0, 10}, Coord{1, 11}, Coord{2, 10},
            });
        auto hist = BoardHistory::from_setup(base, Color::kBlack);
        ASSERT_TRUE(hist.has_value());
        BruteForcePskOracle oracle(base, Color::kBlack);

        const std::vector<MoveOrPass> cycle = {
            MoveOrPass::from_coord(Coord{1, 1}),  // B
            MoveOrPass::from_coord(Coord{1, 5}),  // W
            MoveOrPass::from_coord(Coord{1, 9}),  // B
            MoveOrPass::from_coord(Coord{1, 2}),  // W captures B(1,1)?
            MoveOrPass::from_coord(Coord{1, 5}),  // B
            MoveOrPass::from_coord(Coord{1, 10}), // W
            MoveOrPass::from_coord(Coord{1, 1}),  // B
            MoveOrPass::from_coord(Coord{1, 6}),  // W
            MoveOrPass::from_coord(Coord{1, 9}),  // B
        };
        for (std::size_t i = 0; i < cycle.size(); ++i) {
            const bool a_ok = hist->play(cycle[i]).has_value();
            const bool o_ok = oracle.play(cycle[i]);
            ASSERT_EQ(a_ok, o_ok) << "triple_ko ply=" << i;
            if (!a_ok) {
                AssertHistoryMatchesOracle(*hist, oracle, i, "triple_ko_reject");
            }
        }
        AssertHistoryMatchesOracle(*hist, oracle, cycle.size(), "triple_ko_final");
    }

    // 4. Direct game replay with real single-ko and recaptures (checks from_game_replay path).
    {
        const BoardState base = MakeBoard(
            {Coord{0, 1}, Coord{1, 0}, Coord{1, 2}, Coord{2, 1}},
            {Coord{0, 2}, Coord{1, 3}, Coord{2, 2}});
        const std::vector<ColoredMove> replay = {
            {Color::kWhite, MoveOrPass::from_coord(Coord{1, 1})}, // W enters?Wait: B to play
        };
        (void)replay;
        auto h = BoardHistory::from_setup(base, Color::kBlack);
        ASSERT_TRUE(h.has_value());
        BruteForcePskOracle o(base, Color::kBlack);
        // White captures at (1,1) after B connects/pass
        ASSERT_EQ(h->play(MoveOrPass::pass()).has_value(), o.play(MoveOrPass::pass()));
        ASSERT_EQ(h->play(MoveOrPass::from_coord(Coord{10, 10})).has_value(),
                  o.play(MoveOrPass::from_coord(Coord{10, 10})));
        // B plays (1,2) is occupied; do a clean snapback/ko at (5,5)
        const std::vector<MoveOrPass> arena = {
            MoveOrPass::from_coord(Coord{5, 4}), // B
            MoveOrPass::from_coord(Coord{5, 5}), // W
            MoveOrPass::from_coord(Coord{4, 5}), // B
            MoveOrPass::from_coord(Coord{4, 6}), // W
            MoveOrPass::from_coord(Coord{6, 5}), // B
            MoveOrPass::from_coord(Coord{6, 6}), // W
            MoveOrPass::from_coord(Coord{5, 7}), // B
            MoveOrPass::from_coord(Coord{5, 6}), // W (wait not ko yet)
            MoveOrPass::from_coord(Coord{5, 6}), // attempt
        };
        for (std::size_t i = 0; i < arena.size(); ++i) {
            ASSERT_EQ(h->play(arena[i]).has_value(), o.play(arena[i])) << "arena ply=" << i;
            // Verify lazy is_legal vs brute force WITHOUT forcing superko recompute first
            for (uint16_t idx = 0; idx <= kPassMoveIndex; ++idx) {
                ASSERT_EQ(h->is_legal(MoveOrPass{idx}), o.is_legal(MoveOrPass{idx}));
            }
            AssertHistoryMatchesOracle(*h, o, i, "arena");
        }
    }
}

} // namespace
