#include "common/board_state.hpp"

#include <string>
#include <utility>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

BoardError MakeBoardError(
    BoardErrorCode code,
    std::string field,
    std::string reason) {
    return BoardError{
        .code = code,
        .detail = ErrorDetail{
            .field = std::move(field),
            .reason = std::move(reason),
            .query_id = std::nullopt,
            .actual_rules = std::nullopt,
        },
    };
}

Expected<void, BoardError> ValidateBasicPreconditions(const BoardState& state) {
    if (state.board_size != kDefaultBoardSize) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kUnsupportedBoardSize,
            "board_size",
            "Only 19x19 boards are supported in Phase 1 (received board_size=" +
                std::to_string(state.board_size) + ")."));
    }
    if (HasOutOfRangeBits(state.black_stones) || HasOutOfRangeBits(state.white_stones)) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kOutOfRangeBitMask,
            "initial_board",
            "BitMask361 contains out-of-range bits at indices >= 361."));
    }
    if (!(state.black_stones & state.white_stones).empty()) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kOverlappingStones,
            "initial_board",
            "Black and white stone masks overlap on one or more intersections."));
    }
    if (state.simple_ko_point.has_value()) {
        if (!state.simple_ko_point->is_valid(kDefaultBoardSize)) {
            return tl::unexpected(MakeBoardError(
                BoardErrorCode::kInvalidSimpleKoPoint,
                "simple_ko_point",
                "simple_ko_point coordinate is out of 19x19 bounds."));
        }
        if (StoneAt(state, *state.simple_ko_point) != Color::kEmpty) {
            return tl::unexpected(MakeBoardError(
                BoardErrorCode::kInvalidSimpleKoPoint,
                "simple_ko_point",
                "simple_ko_point must refer to an empty intersection."));
        }
    }
    return {};
}

Expected<void, BoardError> ValidatePlayer(Color player) {
    if (player != Color::kBlack && player != Color::kWhite) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kInvalidPlayerColor,
            "to_play",
            "Player color must be kBlack or kWhite."));
    }
    return {};
}

Expected<void, BoardError> ValidateNoZeroLibertyChains(
    const BitMask361& stones,
    const BoardState& state,
    const char* color_label) {
    BitMask361 remaining = SanitizeMask(stones);
    while (!remaining.empty()) {
        const uint16_t seed_idx = FirstPointIndex(remaining);
        const BitMask361 chain = FloodFillComponent(SinglePointMask(seed_idx), stones);
        if (ChainLibertiesMask(chain, state).empty()) {
            const Coord c = MoveOrPass{seed_idx}.to_coord();
            return tl::unexpected(MakeBoardError(
                BoardErrorCode::kZeroLibertyChain,
                "initial_board",
                std::string(color_label) + " chain at (" + std::to_string(c.row) + "," +
                    std::to_string(c.col) + ") has zero liberties."));
        }
        remaining = remaining & ~chain;
    }
    return {};
}

bool HasValidBasicPreconditions(const BoardState& state) noexcept {
    if (state.board_size != kDefaultBoardSize) {
        return false;
    }
    if (HasOutOfRangeBits(state.black_stones) || HasOutOfRangeBits(state.white_stones)) {
        return false;
    }
    if (!(state.black_stones & state.white_stones).empty()) {
        return false;
    }
    if (state.simple_ko_point.has_value()) {
        if (!state.simple_ko_point->is_valid(kDefaultBoardSize) ||
            StoneAt(state, *state.simple_ko_point) != Color::kEmpty) {
            return false;
        }
    }
    return true;
}

bool HasZeroLibertyChain(const BitMask361& stones, const BoardState& state) noexcept {
    BitMask361 remaining = SanitizeMask(stones);
    while (!remaining.empty()) {
        const uint16_t seed_idx = FirstPointIndex(remaining);
        const BitMask361 chain = FloodFillComponent(SinglePointMask(seed_idx), stones);
        if (ChainLibertiesMask(chain, state).empty()) {
            return true;
        }
        remaining = remaining & ~chain;
    }
    return false;
}

bool IsValidBoardStateNoexcept(const BoardState& state) noexcept {
    return HasValidBasicPreconditions(state) &&
           !HasZeroLibertyChain(state.black_stones, state) &&
           !HasZeroLibertyChain(state.white_stones, state);
}

bool IsLegalMoveAssumingValidBoard(
    const BoardState& state,
    Color to_play,
    MoveOrPass move) noexcept {
    if (!move.is_valid()) {
        return false;
    }
    if (move.is_pass()) {
        return true;
    }

    const uint16_t idx = move.index;
    const Coord coord = move.to_coord();
    if (StoneAt(state, idx) != Color::kEmpty) {
        return false;
    }
    if (state.simple_ko_point.has_value() && *state.simple_ko_point == coord) {
        return false;
    }

    const BitMask361 empty = EmptyPoints(state);
    const BitMask361 adj = OrthogonalNeighbors(idx);
    if (!(adj & empty).empty()) {
        return true;
    }

    BitMask361 empty_after_place = empty;
    empty_after_place.reset(idx);

    const BitMask361& my_stones =
        (to_play == Color::kBlack) ? state.black_stones : state.white_stones;
    const BitMask361& opp_stones =
        (to_play == Color::kBlack) ? state.white_stones : state.black_stones;

    const BitMask361 my_adj = adj & my_stones;
    if (!my_adj.empty()) {
        const BitMask361 my_union = FloodFillComponent(my_adj, my_stones);
        if (!(OrthogonalNeighbors(my_union) & empty_after_place).empty()) {
            return true;
        }
    }

    BitMask361 opp_adj = adj & opp_stones;
    while (!opp_adj.empty()) {
        const uint16_t seed_idx = FirstPointIndex(opp_adj);
        const BitMask361 opp_chain = FloodFillComponent(SinglePointMask(seed_idx), opp_stones);
        opp_adj = opp_adj & ~opp_chain;
        if ((OrthogonalNeighbors(opp_chain) & empty_after_place).empty()) {
            return true;
        }
    }

    return false;
}

Expected<MoveTransition, BoardError> PlayMoveAssumingValidBoardAndHash(
    const BoardState& state,
    uint64_t trusted_base_hash,
    Color player,
    MoveOrPass move) {
    if (!move.is_valid()) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kInvalidMove,
            "move",
            "MoveOrPass index is out of valid range [0, 361]."));
    }

    if (move.is_pass()) {
        BoardState next = state;
        next.simple_ko_point = std::nullopt;
        next.position_hash = trusted_base_hash;
        return MoveTransition{
            .next_state = std::move(next),
            .captured_stones = BitMask361{},
            .captured_count = 0U,
        };
    }

    const uint16_t idx = move.index;
    const Coord coord = move.to_coord();

    if (StoneAt(state, idx) != Color::kEmpty) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kPointOccupied,
            "move",
            "Intersection (" + std::to_string(coord.row) + "," + std::to_string(coord.col) +
                ") is already occupied."));
    }
    if (state.simple_ko_point.has_value() && *state.simple_ko_point == coord) {
        return tl::unexpected(MakeBoardError(
            BoardErrorCode::kSimpleKoForbidden,
            "move",
            "Direct simple-ko recapture at (" + std::to_string(coord.row) + "," +
                std::to_string(coord.col) + ") is forbidden."));
    }

    BoardState next = state;
    BitMask361& next_my_stones =
        (player == Color::kBlack) ? next.black_stones : next.white_stones;
    BitMask361& next_opp_stones =
        (player == Color::kBlack) ? next.white_stones : next.black_stones;
    const Color opp_color = OppositeColor(player);

    next_my_stones.set(idx);
    const BitMask361 empty_after_place = EmptyPoints(next);

    BitMask361 opp_neighbors = OrthogonalNeighbors(idx) & next_opp_stones;
    BitMask361 captured;
    while (!opp_neighbors.empty()) {
        const uint16_t seed_idx = FirstPointIndex(opp_neighbors);
        const BitMask361 opp_chain = FloodFillComponent(SinglePointMask(seed_idx), next_opp_stones);
        opp_neighbors = opp_neighbors & ~opp_chain;
        if ((OrthogonalNeighbors(opp_chain) & empty_after_place).empty()) {
            captured = captured | opp_chain;
        }
    }

    uint64_t next_hash = trusted_base_hash ^ ZobristStoneKey(player, idx);
    uint32_t captured_count = 0U;

    if (!captured.empty()) {
        next_opp_stones = next_opp_stones & ~captured;
        captured_count = captured.count();
        ForEachPoint(captured, [&](uint16_t cap_idx) {
            next_hash ^= ZobristStoneKey(opp_color, cap_idx);
        });

        const BitMask361 my_chain = FloodFillComponent(SinglePointMask(idx), next_my_stones);
        if (captured_count == 1U && my_chain.count() == 1U) {
            const BitMask361 my_liberties = OrthogonalNeighbors(my_chain) & EmptyPoints(next);
            if (my_liberties.count() == 1U) {
                next.simple_ko_point = MoveOrPass{FirstPointIndex(captured)}.to_coord();
            } else {
                next.simple_ko_point = std::nullopt;
            }
        } else {
            next.simple_ko_point = std::nullopt;
        }
    } else {
        const BitMask361 my_chain = FloodFillComponent(SinglePointMask(idx), next_my_stones);
        if ((OrthogonalNeighbors(my_chain) & empty_after_place).empty()) {
            return tl::unexpected(MakeBoardError(
                BoardErrorCode::kSuicideForbidden,
                "move",
                "Suicide move at (" + std::to_string(coord.row) + "," +
                    std::to_string(coord.col) + ") is forbidden under chinese-ogs."));
        }
        next.simple_ko_point = std::nullopt;
    }

    next.position_hash = next_hash;
    return MoveTransition{
        .next_state = std::move(next),
        .captured_stones = captured,
        .captured_count = captured_count,
    };
}

std::vector<MoveOrPass> EnumerateLegalMovesAssumingValidBoard(
    const BoardState& state,
    Color to_play) {
    std::vector<MoveOrPass> moves;
    moves.reserve(kBoardIntersections + 1U);
    ForEachPoint(EmptyPoints(state), [&](uint16_t idx) {
        const MoveOrPass candidate{idx};
        if (IsLegalMoveAssumingValidBoard(state, to_play, candidate)) {
            moves.push_back(candidate);
        }
    });
    moves.push_back(MoveOrPass::pass());
    return moves;
}

} // namespace

BitMask361 FloodFillComponent(const BitMask361& seed, const BitMask361& domain) noexcept {
    const BitMask361 clean_domain = SanitizeMask(domain);
    BitMask361 comp = SanitizeMask(seed) & clean_domain;
    if (comp.empty()) {
        return comp;
    }
    while (true) {
        const BitMask361 expanded = comp | (OrthogonalNeighbors(comp) & clean_domain);
        if (expanded == comp) {
            return comp;
        }
        comp = expanded;
    }
}

BitMask361 ChainLibertiesMask(const BitMask361& chain_stones, const BoardState& state) noexcept {
    return OrthogonalNeighbors(chain_stones) & EmptyPoints(state);
}

uint32_t CountChainLiberties(const BitMask361& chain_stones, const BoardState& state) noexcept {
    return ChainLibertiesMask(chain_stones, state).count();
}

ChainInfo ExtractChain(const BoardState& state, uint16_t idx) noexcept {
    ChainInfo info;
    const Color color = StoneAt(state, idx);
    if (color == Color::kEmpty) {
        return info;
    }
    const BitMask361& same_color =
        (color == Color::kBlack) ? state.black_stones : state.white_stones;
    info.color = color;
    info.stones = FloodFillComponent(SinglePointMask(idx), same_color);
    info.liberties = ChainLibertiesMask(info.stones, state);
    info.liberty_count = info.liberties.count();
    return info;
}

ChainInfo ExtractChain(const BoardState& state, Coord coord) noexcept {
    if (!coord.is_valid()) {
        return ChainInfo{};
    }
    return ExtractChain(state, MoveOrPass::from_coord(coord).index);
}

Expected<void, BoardError> ValidateBoardState(const BoardState& state) {
    if (auto res = ValidateBasicPreconditions(state); !res) {
        return res;
    }
    if (auto res = ValidateNoZeroLibertyChains(state.black_stones, state, "Black"); !res) {
        return res;
    }
    if (auto res = ValidateNoZeroLibertyChains(state.white_stones, state, "White"); !res) {
        return res;
    }
    return {};
}

Expected<MoveTransition, BoardError> PlayMoveWithInfo(
    const BoardState& state,
    Color player,
    MoveOrPass move) {
    if (auto res = ValidateBoardState(state); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    if (auto res = ValidatePlayer(player); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    const uint64_t base_hash = ComputePositionHash(state.black_stones, state.white_stones);
    return PlayMoveAssumingValidBoardAndHash(state, base_hash, player, move);
}

Expected<BoardState, BoardError> PlayMove(
    const BoardState& state,
    Color player,
    MoveOrPass move) {
    auto res = PlayMoveWithInfo(state, player, move);
    if (!res) {
        return tl::unexpected(std::move(res.error()));
    }
    return std::move(res->next_state);
}

Expected<BoardState, BoardError> PlayMove(
    const BoardState& state,
    ColoredMove colored_move) {
    return PlayMove(state, colored_move.color, colored_move.move);
}

bool IsLegalMove(const BoardState& state, Color to_play, MoveOrPass move) noexcept {
    if (!IsValidBoardStateNoexcept(state) ||
        (to_play != Color::kBlack && to_play != Color::kWhite)) {
        return false;
    }
    return IsLegalMoveAssumingValidBoard(state, to_play, move);
}

Expected<std::vector<MoveOrPass>, BoardError> EnumerateLegalMoves(
    const BoardState& state,
    Color to_play) {
    if (auto res = ValidateBoardState(state); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    if (auto res = ValidatePlayer(to_play); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    return EnumerateLegalMovesAssumingValidBoard(state, to_play);
}

Expected<std::vector<MoveOrPass>, BoardError> legal_moves(
    const BoardState& state,
    Color to_play) {
    return EnumerateLegalMoves(state, to_play);
}

Expected<BoardStateMachine, BoardError> BoardStateMachine::create(
    BoardState initial_board,
    Color to_play) {
    if (auto res = ValidateBoardState(initial_board); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    if (auto res = ValidatePlayer(to_play); !res) {
        return tl::unexpected(std::move(res.error()));
    }
    SyncPositionHash(initial_board);
    return BoardStateMachine(std::move(initial_board), to_play);
}

bool BoardStateMachine::is_legal(MoveOrPass move) const noexcept {
    return IsLegalMoveAssumingValidBoard(state_, to_play_, move);
}

std::vector<MoveOrPass> BoardStateMachine::legal_moves() const {
    return EnumerateLegalMovesAssumingValidBoard(state_, to_play_);
}

Expected<MoveTransition, BoardError> BoardStateMachine::play(MoveOrPass move) {
    auto res = PlayMoveAssumingValidBoardAndHash(state_, state_.position_hash, to_play_, move);
    if (!res) {
        return res;
    }
    state_ = res->next_state;
    to_play_ = OppositeColor(to_play_);
    return res;
}

} // namespace tsumego::v1
