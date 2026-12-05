#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "common/board_state.hpp"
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

TEST(BoardStateTest, Non19BoardSizeRejected) {
    for (const uint8_t bad_size : std::array<uint8_t, 4>{0, 9, 13, 25}) {
        BoardState state;
        state.board_size = bad_size;

        const auto val = ValidateBoardState(state);
        ASSERT_FALSE(val.has_value());
        EXPECT_EQ(val.error().code, BoardErrorCode::kUnsupportedBoardSize);
        EXPECT_EQ(val.error().detail.field, "board_size");

        const auto machine = BoardStateMachine::create(state, Color::kBlack);
        ASSERT_FALSE(machine.has_value());
        EXPECT_EQ(machine.error().code, BoardErrorCode::kUnsupportedBoardSize);

        const auto play_res = PlayMove(state, Color::kBlack, MoveOrPass::pass());
        ASSERT_FALSE(play_res.has_value());
        EXPECT_EQ(play_res.error().code, BoardErrorCode::kUnsupportedBoardSize);

        const auto moves_res = legal_moves(state, Color::kBlack);
        ASSERT_FALSE(moves_res.has_value());
        EXPECT_EQ(moves_res.error().code, BoardErrorCode::kUnsupportedBoardSize);

        EXPECT_FALSE(IsLegalMove(state, Color::kBlack, MoveOrPass::pass()));
        EXPECT_FALSE(IsLegalMove(state, Color::kBlack, MoveOrPass::from_coord(Coord{0, 0})));
    }
}

TEST(BoardStateTest, StaticBoardValidationCatchesCorruptStates) {
    // 1. Overlapping stones
    {
        BoardState s;
        s.black_stones.set(Coord{3, 3});
        s.white_stones.set(Coord{3, 3});
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kOverlappingStones);
    }

    // 2. Stray out-of-range bits in words[5] (>= 361)
    {
        BoardState s;
        s.black_stones.words[5] |= (uint64_t{1} << 41U);
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kOutOfRangeBitMask);
    }
    {
        BoardState s;
        s.white_stones.words[5] |= (uint64_t{1} << 63U);
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kOutOfRangeBitMask);
    }

    // 3. Out-of-bounds simple_ko_point
    {
        BoardState s;
        s.simple_ko_point = Coord{19, 0};
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kInvalidSimpleKoPoint);
        EXPECT_EQ(res.error().detail.field, "simple_ko_point");
    }

    // 4. Occupied simple_ko_point
    {
        BoardState s = MakeBoard({Coord{4, 4}}, {}, Coord{4, 4});
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kInvalidSimpleKoPoint);
    }

    // 5. Single-stone 0-liberty chain
    {
        BoardState s = MakeBoard({Coord{0, 0}}, {Coord{0, 1}, Coord{1, 0}});
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kZeroLibertyChain);
    }

    // 6. Multi-stone 0-liberty chain
    {
        BoardState s = MakeBoard(
            {Coord{0, 0}, Coord{0, 1}},
            {Coord{0, 2}, Coord{1, 0}, Coord{1, 1}});
        const auto res = ValidateBoardState(s);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kZeroLibertyChain);
    }

    // 7. Invalid player color and invalid MoveOrPass index
    {
        const BoardState s;
        const auto bad_player = PlayMove(s, Color::kEmpty, MoveOrPass::pass());
        ASSERT_FALSE(bad_player.has_value());
        EXPECT_EQ(bad_player.error().code, BoardErrorCode::kInvalidPlayerColor);

        const auto bad_move = PlayMove(s, Color::kBlack, MoveOrPass{362});
        ASSERT_FALSE(bad_move.has_value());
        EXPECT_EQ(bad_move.error().code, BoardErrorCode::kInvalidMove);

        EXPECT_FALSE(IsLegalMove(s, Color::kEmpty, MoveOrPass::pass()));
        EXPECT_FALSE(IsLegalMove(s, Color::kBlack, MoveOrPass{362}));
    }
}

TEST(BoardStateTest, CornersEdgesRowWrapAndWordBoundaries) {
    // Corner, edge, and interior neighbor counts
    EXPECT_EQ(OrthogonalNeighbors(Coord{0, 0}).count(), 2U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{0, 18}).count(), 2U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{18, 0}).count(), 2U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{18, 18}).count(), 2U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{0, 9}).count(), 3U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{18, 9}).count(), 3U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{9, 0}).count(), 3U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{9, 18}).count(), 3U);
    EXPECT_EQ(OrthogonalNeighbors(Coord{9, 9}).count(), 4U);

    // Zero row wrap between (r, 18) and (r + 1, 0) across all rows
    for (uint8_t r = 0; r < 18; ++r) {
        const Coord right_edge{r, 18};
        const Coord next_left_edge{static_cast<uint8_t>(r + 1U), 0};
        EXPECT_FALSE(OrthogonalNeighbors(right_edge).test(next_left_edge));
        EXPECT_FALSE(OrthogonalNeighbors(next_left_edge).test(right_edge));

        const BoardState s = MakeBoard({right_edge, next_left_edge}, {});
        const ChainInfo c1 = ExtractChain(s, right_edge);
        const ChainInfo c2 = ExtractChain(s, next_left_edge);
        EXPECT_EQ(c1.stones.count(), 1U);
        EXPECT_EQ(c2.stones.count(), 1U);
        EXPECT_NE(c1.stones, c2.stones);
    }

    // Horizontal 64-bit word boundaries: 63/64, 127/128, 191/192, 255/256, 319/320
    for (const uint16_t idx_low : std::array<uint16_t, 5>{63, 127, 191, 255, 319}) {
        const uint16_t idx_high = static_cast<uint16_t>(idx_low + 1U);
        const Coord a = MoveOrPass{idx_low}.to_coord();
        const Coord b = MoveOrPass{idx_high}.to_coord();
        ASSERT_EQ(a.row, b.row);
        ASSERT_EQ(a.col + 1U, b.col);

        const BoardState s = MakeBoard({a, b}, {});
        const ChainInfo chain = ExtractChain(s, a);
        EXPECT_EQ(chain.stones.count(), 2U);
        EXPECT_TRUE(chain.stones.test(idx_low));
        EXPECT_TRUE(chain.stones.test(idx_high));
        EXPECT_EQ(chain.liberty_count, CountChainLiberties(chain.stones, s));
    }

    // Vertical +19/-19 cross-word pairs: 45/64, 301/320, 341/360
    for (const std::pair<uint16_t, uint16_t> pair :
         std::array<std::pair<uint16_t, uint16_t>, 3>{{{45, 64}, {301, 320}, {341, 360}}}) {
        const Coord top = MoveOrPass{pair.first}.to_coord();
        const Coord bottom = MoveOrPass{pair.second}.to_coord();
        ASSERT_EQ(top.row + 1U, bottom.row);
        ASSERT_EQ(top.col, bottom.col);

        const BoardState s = MakeBoard({top, bottom}, {});
        const ChainInfo chain = ExtractChain(s, top);
        EXPECT_EQ(chain.stones.count(), 2U);
        EXPECT_TRUE(chain.stones.test(pair.first));
        EXPECT_TRUE(chain.stones.test(pair.second));
    }
}

TEST(BoardStateTest, PonukiAndSimultaneousMultiChainCapture) {
    // 1. Center ponuki capture: 1 captured stone, capturing stone has 4 liberties => no simple ko
    {
        const BoardState ponuki = MakeBoard(
            {Coord{4, 5}, Coord{5, 4}, Coord{5, 6}},
            {Coord{5, 5}});
        ASSERT_TRUE(ValidateBoardState(ponuki).has_value());
        auto res = PlayMoveWithInfo(ponuki, Color::kBlack, MoveOrPass::from_coord(Coord{6, 5}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 1U);
        EXPECT_TRUE(res->captured_stones.test(Coord{5, 5}));
        EXPECT_EQ(StoneAt(res->next_state, Coord{5, 5}), Color::kEmpty);
        EXPECT_EQ(StoneAt(res->next_state, Coord{6, 5}), Color::kBlack);
        EXPECT_FALSE(res->next_state.simple_ko_point.has_value());
    }

    // 2. Simultaneous capture of 4 distinct opponent chains when playing into 0 empty neighbors
    {
        // White stones at the 4 orthogonal neighbors of (9,9): (8,9), (10,9), (9,8), (9,10)
        // Surrounded by Black so (9,9) is their sole remaining liberty.
        const BoardState s = MakeBoard(
            {
                Coord{7, 9}, Coord{8, 8}, Coord{8, 10},
                Coord{11, 9}, Coord{10, 8}, Coord{10, 10},
                Coord{9, 7},
                Coord{9, 11},
            },
            {
                Coord{8, 9}, Coord{10, 9}, Coord{9, 8}, Coord{9, 10},
            });
        auto res = PlayMoveWithInfo(s, Color::kBlack, MoveOrPass::from_coord(Coord{9, 9}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 4U);
        EXPECT_TRUE(res->captured_stones.test(Coord{8, 9}));
        EXPECT_TRUE(res->captured_stones.test(Coord{10, 9}));
        EXPECT_TRUE(res->captured_stones.test(Coord{9, 8}));
        EXPECT_TRUE(res->captured_stones.test(Coord{9, 10}));
        EXPECT_FALSE(res->next_state.simple_ko_point.has_value());
        EXPECT_EQ(ExtractChain(res->next_state, Coord{9, 9}).liberty_count, 4U);
    }

    // 3. Corner capture
    {
        const BoardState s = MakeBoard({Coord{0, 1}}, {Coord{0, 0}});
        auto res = PlayMoveWithInfo(s, Color::kBlack, MoveOrPass::from_coord(Coord{1, 0}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 1U);
        EXPECT_TRUE(res->captured_stones.test(Coord{0, 0}));
        EXPECT_FALSE(res->next_state.simple_ko_point.has_value());
    }
}

TEST(BoardStateTest, SingleAndMultiStoneSuicideForbidden) {
    // 1. Single-stone suicide in corner
    {
        const BoardState s = MakeBoard({Coord{0, 1}, Coord{1, 0}}, {});
        const auto res = PlayMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 0}));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kSuicideForbidden);
        EXPECT_FALSE(IsLegalMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 0})));
    }

    // 2. Single-stone suicide on edge and center eye
    {
        const BoardState edge = MakeBoard({Coord{0, 4}, Coord{0, 6}, Coord{1, 5}}, {});
        EXPECT_EQ(PlayMove(edge, Color::kWhite, MoveOrPass::from_coord(Coord{0, 5})).error().code,
                  BoardErrorCode::kSuicideForbidden);

        const BoardState center = MakeBoard({Coord{9, 10}, Coord{9, 12}, Coord{8, 11}, Coord{10, 11}}, {});
        EXPECT_EQ(PlayMove(center, Color::kWhite, MoveOrPass::from_coord(Coord{9, 11})).error().code,
                  BoardErrorCode::kSuicideForbidden);
    }

    // 3. Multi-stone suicide (2-stone and 5-stone)
    {
        const BoardState two_stone = MakeBoard(
            {Coord{0, 2}, Coord{1, 0}, Coord{1, 1}},
            {Coord{0, 0}});
        const auto res = PlayMove(two_stone, Color::kWhite, MoveOrPass::from_coord(Coord{0, 1}));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kSuicideForbidden);
    }
    {
        const BoardState five_stone_exact = MakeBoard(
            {
                Coord{0, 2}, Coord{0, 3}, Coord{0, 4}, Coord{1, 1}, Coord{1, 5},
                Coord{2, 1}, Coord{2, 4}, Coord{3, 2}, Coord{3, 3},
            },
            {Coord{1, 2}, Coord{1, 3}, Coord{1, 4}, Coord{2, 2}});
        // White chain {(1,2),(1,3),(1,4),(2,2)} has sole liberty (2,3);
        // neighbors of (2,3) are (1,3)W, (2,2)W, (3,3)B, (2,4)B.
        const auto res = PlayMove(five_stone_exact, Color::kWhite, MoveOrPass::from_coord(Coord{2, 3}));
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, BoardErrorCode::kSuicideForbidden);
    }

    // 4. Filling own chain's last liberty is LEGAL if it captures adjacent opponent chain
    {
        const BoardState capture_legal = MakeBoard(
            {Coord{0, 1}, Coord{1, 0}},
            {Coord{0, 2}, Coord{1, 1}, Coord{2, 0}});
        auto res = PlayMoveWithInfo(capture_legal, Color::kWhite, MoveOrPass::from_coord(Coord{0, 0}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 2U);
        EXPECT_TRUE(res->captured_stones.test(Coord{0, 1}));
        EXPECT_TRUE(res->captured_stones.test(Coord{1, 0}));
    }
}

TEST(BoardStateTest, GoldenRoosterStandsOnOneLeg) {
    // Top-edge 金鸡独立:
    // Black standing chain {(0,1), (1,1)} with sole liberties (0,0) and (0,2).
    // White left group {(1,0)} with sole liberty (0,0).
    // White right group {(1,2), (2,1), (2,2), (1,3), (0,3)} with sole liberty (0,2).
    // Outer Black wall: {(2,0), (3,1), (3,2), (2,3), (1,4), (0,4)}.
    const BoardState s = MakeBoard(
        {
            Coord{0, 1}, Coord{1, 1},
            Coord{2, 0}, Coord{3, 1}, Coord{3, 2}, Coord{2, 3}, Coord{1, 4}, Coord{0, 4},
        },
        {
            Coord{1, 0},
            Coord{1, 2}, Coord{2, 1}, Coord{2, 2}, Coord{1, 3}, Coord{0, 3},
        });

    ASSERT_TRUE(ValidateBoardState(s).has_value());
    EXPECT_EQ(ExtractChain(s, Coord{0, 1}).liberty_count, 2U);
    EXPECT_EQ(ExtractChain(s, Coord{1, 0}).liberty_count, 1U);
    EXPECT_EQ(ExtractChain(s, Coord{1, 2}).liberty_count, 1U);

    // White cannot play (0,0) (2-stone suicide) or (0,2) (6-stone suicide)
    EXPECT_FALSE(IsLegalMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 0})));
    EXPECT_FALSE(IsLegalMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 2})));
    EXPECT_EQ(PlayMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 0})).error().code,
              BoardErrorCode::kSuicideForbidden);
    EXPECT_EQ(PlayMove(s, Color::kWhite, MoveOrPass::from_coord(Coord{0, 2})).error().code,
              BoardErrorCode::kSuicideForbidden);
    EXPECT_TRUE(IsLegalMove(s, Color::kWhite, MoveOrPass::pass()));

    // Black can play both (0,0) and (0,2), capturing 1 and 5 stones respectively
    const auto cap_left = PlayMoveWithInfo(s, Color::kBlack, MoveOrPass::from_coord(Coord{0, 0}));
    ASSERT_TRUE(cap_left.has_value());
    EXPECT_EQ(cap_left->captured_count, 1U);
    EXPECT_TRUE(cap_left->captured_stones.test(Coord{1, 0}));

    const auto cap_right = PlayMoveWithInfo(s, Color::kBlack, MoveOrPass::from_coord(Coord{0, 2}));
    ASSERT_TRUE(cap_right.has_value());
    EXPECT_EQ(cap_right->captured_count, 5U);
    EXPECT_TRUE(cap_right->captured_stones.test(Coord{0, 3}));
    EXPECT_TRUE(cap_right->captured_stones.test(Coord{2, 1}));
}

TEST(BoardStateTest, DirectSimpleKoPassClearAndSnapbackDistinction) {
    // 1. Interior direct simple ko
    // Black: (4,5), (5,4), (6,5), plus (5,6) empty.
    // White: (4,6), (6,6), (5,7), plus (5,5) White.
    // Black plays (5,6) -> captures White (5,5), setting simple_ko_point = (5,5).
    {
        const BoardState s = MakeBoard(
            {Coord{4, 5}, Coord{5, 4}, Coord{6, 5}},
            {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
        auto machine = BoardStateMachine::create(s, Color::kBlack);
        ASSERT_TRUE(machine.has_value());

        const auto cap = machine->play(MoveOrPass::from_coord(Coord{5, 6}));
        ASSERT_TRUE(cap.has_value());
        EXPECT_EQ(cap->captured_count, 1U);
        ASSERT_TRUE(machine->state().simple_ko_point.has_value());
        EXPECT_EQ(*machine->state().simple_ko_point, (Coord{5, 5}));
        EXPECT_FALSE(machine->is_legal(MoveOrPass::from_coord(Coord{5, 5})));

        // White immediate recapture forbidden
        const auto illegal_recap = machine->play(MoveOrPass::from_coord(Coord{5, 5}));
        ASSERT_FALSE(illegal_recap.has_value());
        EXPECT_EQ(illegal_recap.error().code, BoardErrorCode::kSimpleKoForbidden);

        // Pass clears simple_ko_point
        ASSERT_TRUE(machine->play(MoveOrPass::pass()).has_value());
        EXPECT_FALSE(machine->state().simple_ko_point.has_value());

        // Black passes as well, then White can legally recapture at (5,5)
        ASSERT_TRUE(machine->play(MoveOrPass::pass()).has_value());
        const auto legal_recap = machine->play(MoveOrPass::from_coord(Coord{5, 5}));
        ASSERT_TRUE(legal_recap.has_value());
        EXPECT_EQ(legal_recap->captured_count, 1U);
        ASSERT_TRUE(machine->state().simple_ko_point.has_value());
        EXPECT_EQ(*machine->state().simple_ko_point, (Coord{5, 6}));
    }

    // 2. Corner ko at (0,0)/(0,1) and edge ko at (0,1)/(0,2)
    {
        const BoardState corner_ko = MakeBoard(
            {Coord{1, 1}, Coord{0, 2}},
            {Coord{1, 0}, Coord{0, 1}});
        auto res = PlayMoveWithInfo(corner_ko, Color::kBlack, MoveOrPass::from_coord(Coord{0, 0}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 1U);
        EXPECT_TRUE(res->captured_stones.test(Coord{0, 1}));
        ASSERT_TRUE(res->next_state.simple_ko_point.has_value());
        EXPECT_EQ(*res->next_state.simple_ko_point, (Coord{0, 1}));
        EXPECT_FALSE(IsLegalMove(res->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 1})));
    }
    {
        const BoardState edge_ko = MakeBoard(
            {Coord{1, 2}, Coord{0, 3}},
            {Coord{0, 0}, Coord{1, 0}, Coord{1, 1}, Coord{0, 2}});
        auto res = PlayMoveWithInfo(edge_ko, Color::kBlack, MoveOrPass::from_coord(Coord{0, 1}));
        ASSERT_TRUE(res.has_value());
        EXPECT_EQ(res->captured_count, 1U);
        EXPECT_TRUE(res->captured_stones.test(Coord{0, 2}));
        ASSERT_TRUE(res->next_state.simple_ko_point.has_value());
        EXPECT_EQ(*res->next_state.simple_ko_point, (Coord{0, 2}));
        EXPECT_FALSE(IsLegalMove(res->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 2})));
    }

    // 3. Snapback distinction A: single stone captures 2-stone chain, leaving 1 liberty -> NOT ko
    {
        // Black encloses White {(0,1), (0,2)} via {(1,1), (1,2), (0,3)} and White is at (1,0) (with liberty (2,0)).
        const BoardState true_snapback_a = MakeBoard(
            {Coord{1, 1}, Coord{1, 2}, Coord{0, 3}},
            {Coord{1, 0}, Coord{0, 1}, Coord{0, 2}});
        auto cap2 = PlayMoveWithInfo(true_snapback_a, Color::kBlack, MoveOrPass::from_coord(Coord{0, 0}));
        ASSERT_TRUE(cap2.has_value());
        EXPECT_EQ(cap2->captured_count, 2U);
        EXPECT_FALSE(cap2->next_state.simple_ko_point.has_value());
        // White immediately recaptures Black (0,0) at (0,1)
        EXPECT_TRUE(IsLegalMove(cap2->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 1})));
        auto recap = PlayMoveWithInfo(cap2->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 1}));
        ASSERT_TRUE(recap.has_value());
        EXPECT_EQ(recap->captured_count, 1U);
        EXPECT_TRUE(recap->captured_stones.test(Coord{0, 0}));
    }

    // 4. Snapback distinction B: 2-stone chain captures 1 stone, leaving 1 liberty -> NOT ko
    {
        // Black (0,0) plus outer enclosure {(1,2), (0,3)} isolating White (0,2).
        // White (1,0), (1,1) surround Black {(0,0),(0,1)} from below.
        const BoardState snapback_b = MakeBoard(
            {Coord{0, 0}, Coord{1, 2}, Coord{0, 3}},
            {Coord{0, 2}, Coord{1, 0}, Coord{1, 1}});
        auto cap = PlayMoveWithInfo(snapback_b, Color::kBlack, MoveOrPass::from_coord(Coord{0, 1}));
        ASSERT_TRUE(cap.has_value());
        EXPECT_EQ(cap->captured_count, 1U);
        EXPECT_TRUE(cap->captured_stones.test(Coord{0, 2}));
        EXPECT_FALSE(cap->next_state.simple_ko_point.has_value());
        EXPECT_TRUE(IsLegalMove(cap->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 2})));
        auto recap = PlayMoveWithInfo(cap->next_state, Color::kWhite, MoveOrPass::from_coord(Coord{0, 2}));
        ASSERT_TRUE(recap.has_value());
        EXPECT_EQ(recap->captured_count, 2U);
        EXPECT_TRUE(recap->captured_stones.test(Coord{0, 0}));
        EXPECT_TRUE(recap->captured_stones.test(Coord{0, 1}));
    }
}

TEST(BoardStateTest, LegalMovesCanonicalOrderAndExhaustiveOracle) {
    // 1. Empty board: all 361 intersections + pass = 362 moves in strictly ascending order
    {
        const BoardState empty_board;
        auto moves = legal_moves(empty_board, Color::kBlack);
        ASSERT_TRUE(moves.has_value());
        ASSERT_EQ(moves->size(), 362U);
        for (uint16_t i = 0; i < 362U; ++i) {
            EXPECT_EQ((*moves)[i].index, i);
        }
        EXPECT_TRUE(moves->back().is_pass());
    }

    // 2. Complex tactical board with occupied points, suicide eyes, and active simple ko
    {
        const BoardState tactical = MakeBoard(
            {
                // Corner suicide eye for White at (0,0)
                Coord{0, 1}, Coord{1, 0},
                // Multi-stone suicide eye for White at (0,5) connecting to (0,6)
                Coord{0, 4}, Coord{1, 5}, Coord{1, 6}, Coord{0, 7},
                // Active ko setup around (5,5)
                Coord{4, 5}, Coord{5, 4}, Coord{6, 5}, Coord{5, 6},
            },
            {
                Coord{0, 6},
                Coord{4, 6}, Coord{6, 6}, Coord{5, 7},
            },
            Coord{5, 5});

        auto machine = BoardStateMachine::create(tactical, Color::kWhite);
        ASSERT_TRUE(machine.has_value());
        const std::vector<MoveOrPass> enumerated = machine->legal_moves();

        // Strictly sorted, unique, ends with pass(361)
        ASSERT_FALSE(enumerated.empty());
        EXPECT_TRUE(enumerated.back().is_pass());
        for (std::size_t i = 1; i < enumerated.size(); ++i) {
            EXPECT_LT(enumerated[i - 1U], enumerated[i]);
        }

        // Exhaustive oracle check against IsLegalMove and PlayMove over all 0..361
        std::vector<MoveOrPass> oracle;
        for (uint16_t idx = 0; idx <= kPassMoveIndex; ++idx) {
            const MoveOrPass m{idx};
            const bool legal_flag = IsLegalMove(tactical, Color::kWhite, m);
            const auto play_res = PlayMove(tactical, Color::kWhite, m);
            EXPECT_EQ(legal_flag, play_res.has_value()) << "Mismatch at idx=" << idx;
            EXPECT_EQ(machine->is_legal(m), legal_flag);
            if (legal_flag) {
                oracle.push_back(m);
            }
        }
        EXPECT_EQ(enumerated, oracle);
        EXPECT_FALSE(machine->is_legal(MoveOrPass::from_coord(Coord{0, 0})));
        EXPECT_FALSE(machine->is_legal(MoveOrPass::from_coord(Coord{0, 5})));
        EXPECT_FALSE(machine->is_legal(MoveOrPass::from_coord(Coord{5, 5})));
    }
}

TEST(BoardStateTest, ZobristPositionHashIncrementalAndLayoutInvariance) {
    // 1. Empty board hash is 0
    const BoardState empty_board;
    EXPECT_EQ(ComputePositionHash(empty_board), 0ULL);

    // 2. Incremental hash matches full recomputation across placements, capture, ko, and pass
    const BoardState start = MakeBoard(
        {Coord{4, 5}, Coord{5, 4}, Coord{6, 5}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
    auto m1 = BoardStateMachine::create(start, Color::kBlack);
    ASSERT_TRUE(m1.has_value());
    EXPECT_EQ(m1->position_hash(), ComputePositionHash(m1->state()));

    ASSERT_TRUE(m1->play(MoveOrPass::from_coord(Coord{5, 6})).has_value());
    EXPECT_EQ(m1->position_hash(), ComputePositionHash(m1->state()));

    const uint64_t hash_with_ko = m1->position_hash();
    ASSERT_TRUE(m1->state().simple_ko_point.has_value());

    // Pass clears ko, layout unchanged -> position_hash must remain identical
    ASSERT_TRUE(m1->play(MoveOrPass::pass()).has_value());
    EXPECT_FALSE(m1->state().simple_ko_point.has_value());
    EXPECT_EQ(m1->position_hash(), hash_with_ko);
    EXPECT_EQ(m1->position_hash(), ComputePositionHash(m1->state()));

    // 3. Transposition order independence (B1, W1, B2) vs (B2, W1, B1)
    auto path_a = BoardStateMachine::create(BoardState{}, Color::kBlack);
    auto path_b = BoardStateMachine::create(BoardState{}, Color::kBlack);
    ASSERT_TRUE(path_a.has_value() && path_b.has_value());

    ASSERT_TRUE(path_a->play(MoveOrPass::from_coord(Coord{3, 3})).has_value());
    ASSERT_TRUE(path_a->play(MoveOrPass::from_coord(Coord{15, 15})).has_value());
    ASSERT_TRUE(path_a->play(MoveOrPass::from_coord(Coord{3, 15})).has_value());

    ASSERT_TRUE(path_b->play(MoveOrPass::from_coord(Coord{3, 15})).has_value());
    ASSERT_TRUE(path_b->play(MoveOrPass::from_coord(Coord{15, 15})).has_value());
    ASSERT_TRUE(path_b->play(MoveOrPass::from_coord(Coord{3, 3})).has_value());

    EXPECT_EQ(path_a->position_hash(), path_b->position_hash());

    // 4. Same stone layout, different side-to-move: identical position_hash, distinct TT keys
    auto black_turn = BoardStateMachine::create(start, Color::kBlack);
    auto white_turn = BoardStateMachine::create(start, Color::kWhite);
    ASSERT_TRUE(black_turn.has_value() && white_turn.has_value());
    EXPECT_EQ(black_turn->position_hash(), white_turn->position_hash());

    const uint64_t tt_black =
        black_turn->position_hash() ^
        ZobristSideToMoveKey(black_turn->to_play()) ^
        ZobristSimpleKoKey(black_turn->state().simple_ko_point);
    const uint64_t tt_white =
        white_turn->position_hash() ^
        ZobristSideToMoveKey(white_turn->to_play()) ^
        ZobristSimpleKoKey(white_turn->state().simple_ko_point);
    EXPECT_NE(ZobristSideToMoveKey(Color::kBlack), 0ULL);
    EXPECT_NE(ZobristSideToMoveKey(Color::kWhite), 0ULL);
    EXPECT_NE(ZobristSideToMoveKey(Color::kBlack), ZobristSideToMoveKey(Color::kWhite));
    EXPECT_NE(tt_black, tt_white);

    // 5. Same stone layout, different simple_ko_point: identical position_hash, distinct ko keys
    EXPECT_EQ(ZobristSimpleKoKey(std::nullopt), 0ULL);
    EXPECT_NE(ZobristSimpleKoKey(Coord{5, 5}), 0ULL);
    EXPECT_NE(ZobristSimpleKoKey(Coord{5, 5}), ZobristSimpleKoKey(Coord{5, 6}));

    // 6. PlayMoveWithInfo works even when caller leaves state.position_hash == 0 on non-empty board
    BoardState unhashed = start;
    unhashed.position_hash = 0ULL;
    const auto transition = PlayMoveWithInfo(unhashed, Color::kBlack, MoveOrPass::from_coord(Coord{5, 6}));
    ASSERT_TRUE(transition.has_value());
    EXPECT_EQ(transition->next_state.position_hash, ComputePositionHash(transition->next_state));
}

TEST(BoardStateTest, ZeroLibertyAndCorruptBoardsRejectedConsistentlyAcrossAllPublicEntryPoints) {
    auto expect_rejected_everywhere = [](const BoardState& bad, BoardErrorCode expected_code) {
        const auto val = ValidateBoardState(bad);
        ASSERT_FALSE(val.has_value());
        EXPECT_EQ(val.error().code, expected_code);

        const std::array<MoveOrPass, 3> probe_moves{
            MoveOrPass::pass(),
            MoveOrPass::from_coord(Coord{18, 18}),
            MoveOrPass::from_coord(Coord{5, 5}),
        };

        for (const Color player : std::array<Color, 2>{Color::kBlack, Color::kWhite}) {
            const auto machine = BoardStateMachine::create(bad, player);
            ASSERT_FALSE(machine.has_value());
            EXPECT_EQ(machine.error().code, expected_code);

            const auto enum_res = EnumerateLegalMoves(bad, player);
            ASSERT_FALSE(enum_res.has_value());
            EXPECT_EQ(enum_res.error().code, expected_code);

            const auto lm_res = legal_moves(bad, player);
            ASSERT_FALSE(lm_res.has_value());
            EXPECT_EQ(lm_res.error().code, expected_code);

            for (const MoveOrPass m : probe_moves) {
                const auto info_res = PlayMoveWithInfo(bad, player, m);
                ASSERT_FALSE(info_res.has_value());
                EXPECT_EQ(info_res.error().code, expected_code);

                const auto play_res = PlayMove(bad, player, m);
                ASSERT_FALSE(play_res.has_value());
                EXPECT_EQ(play_res.error().code, expected_code);

                const auto cm_res = PlayMove(bad, ColoredMove{.color = player, .move = m});
                ASSERT_FALSE(cm_res.has_value());
                EXPECT_EQ(cm_res.error().code, expected_code);

                EXPECT_FALSE(IsLegalMove(bad, player, m));
            }
        }
    };

    // 1. Reproduced counterexample: Black (0,0) surrounded by White (0,1) and (1,0)
    {
        const BoardState zero_lib_single = MakeBoard({Coord{0, 0}}, {Coord{0, 1}, Coord{1, 0}});
        expect_rejected_everywhere(zero_lib_single, BoardErrorCode::kZeroLibertyChain);
    }

    // 2. White multi-stone 0-liberty chain {(0,0), (0,1)} surrounded by Black
    {
        const BoardState zero_lib_multi = MakeBoard(
            {Coord{0, 2}, Coord{1, 0}, Coord{1, 1}},
            {Coord{0, 0}, Coord{0, 1}});
        expect_rejected_everywhere(zero_lib_multi, BoardErrorCode::kZeroLibertyChain);
    }

    // 3. Zero-liberty board where a move would otherwise capture the surrounding stone
    {
        // Black (0,0) has 0 liberties; White (0,1) has sole liberty (0,2)
        const BoardState zero_lib_capturable = MakeBoard(
            {Coord{0, 0}, Coord{1, 1}},
            {Coord{0, 1}, Coord{1, 0}});
        expect_rejected_everywhere(zero_lib_capturable, BoardErrorCode::kZeroLibertyChain);
        EXPECT_FALSE(IsLegalMove(zero_lib_capturable, Color::kBlack, MoveOrPass::from_coord(Coord{0, 2})));
        const auto play_capture = PlayMove(
            zero_lib_capturable, Color::kBlack, MoveOrPass::from_coord(Coord{0, 2}));
        ASSERT_FALSE(play_capture.has_value());
        EXPECT_EQ(play_capture.error().code, BoardErrorCode::kZeroLibertyChain);
    }

    // 4. Other corrupt states: overlapping stones, stray bits, invalid simple ko, non-19 size
    {
        BoardState overlap;
        overlap.black_stones.set(Coord{4, 4});
        overlap.white_stones.set(Coord{4, 4});
        expect_rejected_everywhere(overlap, BoardErrorCode::kOverlappingStones);

        BoardState stray_bits;
        stray_bits.black_stones.words[5] |= (uint64_t{1} << 41U);
        expect_rejected_everywhere(stray_bits, BoardErrorCode::kOutOfRangeBitMask);

        BoardState bad_ko = MakeBoard({Coord{4, 4}}, {}, Coord{4, 4});
        expect_rejected_everywhere(bad_ko, BoardErrorCode::kInvalidSimpleKoPoint);

        BoardState bad_size;
        bad_size.board_size = 13;
        expect_rejected_everywhere(bad_size, BoardErrorCode::kUnsupportedBoardSize);
    }
}

TEST(BoardStateTest, StaleNonZeroPositionHashRecomputedFromLayoutOnPublicEntryPoints) {
    // 1. Reproduced counterexample: SyncPositionHash followed by un-synced stone mutation
    BoardState stale = MakeBoard(
        {Coord{4, 5}, Coord{5, 4}, Coord{6, 5}},
        {Coord{5, 5}, Coord{4, 6}, Coord{6, 6}, Coord{5, 7}});
    ASSERT_NE(stale.position_hash, 0ULL);
    stale.white_stones.set(Coord{10, 10});
    ASSERT_NE(stale.position_hash, ComputePositionHash(stale));

    for (const MoveOrPass m : std::array<MoveOrPass, 3>{
             MoveOrPass::pass(),
             MoveOrPass::from_coord(Coord{18, 18}),
             MoveOrPass::from_coord(Coord{5, 6}),
         }) {
        const auto info = PlayMoveWithInfo(stale, Color::kBlack, m);
        ASSERT_TRUE(info.has_value());
        EXPECT_EQ(info->next_state.position_hash, ComputePositionHash(info->next_state));

        const auto next = PlayMove(stale, Color::kBlack, m);
        ASSERT_TRUE(next.has_value());
        EXPECT_EQ(next->position_hash, ComputePositionHash(*next));
    }

    // 2. Arbitrary bogus non-zero hash on an empty board
    BoardState bogus_empty;
    bogus_empty.position_hash = 0xDEADBEEFCAFEBABEULL;
    {
        const auto after_pass = PlayMove(bogus_empty, Color::kBlack, MoveOrPass::pass());
        ASSERT_TRUE(after_pass.has_value());
        EXPECT_EQ(after_pass->position_hash, 0ULL);
        EXPECT_EQ(after_pass->position_hash, ComputePositionHash(*after_pass));

        const auto after_move = PlayMove(bogus_empty, Color::kBlack, MoveOrPass::from_coord(Coord{3, 3}));
        ASSERT_TRUE(after_move.has_value());
        EXPECT_EQ(after_move->position_hash, ComputePositionHash(*after_move));
    }

    // 3. BoardStateMachine::create resets stale hash and incremental play() stays synchronized
    auto machine = BoardStateMachine::create(stale, Color::kBlack);
    ASSERT_TRUE(machine.has_value());
    EXPECT_EQ(machine->position_hash(), ComputePositionHash(machine->state()));
    ASSERT_TRUE(machine->play(MoveOrPass::pass()).has_value());
    EXPECT_EQ(machine->position_hash(), ComputePositionHash(machine->state()));
    ASSERT_TRUE(machine->play(MoveOrPass::from_coord(Coord{5, 6})).has_value());
    EXPECT_EQ(machine->position_hash(), ComputePositionHash(machine->state()));
}

} // namespace
