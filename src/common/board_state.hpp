#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

namespace detail {

constexpr BitMask361 BuildAllBoardPointsMask() noexcept {
    BitMask361 mask;
    for (uint16_t i = 0; i < kBoardIntersections; ++i) {
        mask.set(i);
    }
    return mask;
}

constexpr BitMask361 BuildNotColMask(uint16_t excluded_col) noexcept {
    BitMask361 mask;
    for (uint16_t row = 0; row < kDefaultBoardSize; ++row) {
        for (uint16_t col = 0; col < kDefaultBoardSize; ++col) {
            if (col != excluded_col) {
                mask.set(static_cast<uint16_t>(row * kDefaultBoardSize + col));
            }
        }
    }
    return mask;
}

} // namespace detail

inline constexpr BitMask361 kAllBoardPointsMask = detail::BuildAllBoardPointsMask();
inline constexpr BitMask361 kNotCol0Mask = detail::BuildNotColMask(0U);
inline constexpr BitMask361 kNotCol18Mask = detail::BuildNotColMask(kDefaultBoardSize - 1U);

/// Returns true if `mask` has any stray bits set at indices >= 361 in `words[5]`.
[[nodiscard]] constexpr bool HasOutOfRangeBits(const BitMask361& mask) noexcept {
    return (mask.words[5] & ~BitMask361::kLastWordMask) != 0ULL;
}

/// Returns a copy of `mask` with out-of-range bits (>= 361) cleared.
[[nodiscard]] constexpr BitMask361 SanitizeMask(const BitMask361& mask) noexcept {
    BitMask361 out = mask;
    out.words[5] &= BitMask361::kLastWordMask;
    return out;
}

/// Returns a bitmask with only `idx` set (empty if `idx >= kBoardIntersections`).
[[nodiscard]] constexpr BitMask361 SinglePointMask(uint16_t idx) noexcept {
    BitMask361 mask;
    mask.set(idx);
    return mask;
}

/// Returns a bitmask with only `coord` set (empty if `coord` is invalid).
[[nodiscard]] constexpr BitMask361 SinglePointMask(Coord coord) noexcept {
    BitMask361 mask;
    mask.set(coord);
    return mask;
}

/// Returns the lowest set point index in `0..360`, or `kPassMoveIndex` (361) if `mask` is empty.
[[nodiscard]] constexpr uint16_t FirstPointIndex(const BitMask361& mask) noexcept {
    for (std::size_t w = 0; w < 6; ++w) {
        uint64_t word = mask.words[w];
        if (w == 5U) {
            word &= BitMask361::kLastWordMask;
        }
        if (word != 0ULL) {
            return static_cast<uint16_t>(w * 64U + static_cast<unsigned>(std::countr_zero(word)));
        }
    }
    return kPassMoveIndex;
}

/// Invokes `fn(uint16_t idx)` for every set bit in `0..360` in strictly ascending order.
template <typename Fn>
constexpr void ForEachPoint(const BitMask361& mask, Fn&& fn) {
    for (std::size_t w = 0; w < 6; ++w) {
        uint64_t word = mask.words[w];
        if (w == 5U) {
            word &= BitMask361::kLastWordMask;
        }
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const uint16_t idx = static_cast<uint16_t>(w * 64U + bit);
            fn(idx);
            word &= (word - 1ULL);
        }
    }
}

/// Shifts a 361-bit board mask toward higher point indices by `K` (`1 <= K < 64`) and clears bits >= 361.
template <unsigned K>
requires(K >= 1U && K < 64U)
[[nodiscard]] constexpr BitMask361 ShiftLeft(const BitMask361& b) noexcept {
    BitMask361 out;
    out.words[0] = b.words[0] << K;
    for (std::size_t w = 1; w < 6; ++w) {
        out.words[w] = (b.words[w] << K) | (b.words[w - 1] >> (64U - K));
    }
    out.words[5] &= BitMask361::kLastWordMask;
    return out;
}

/// Shifts a 361-bit board mask toward lower point indices by `K` (`1 <= K < 64`), ignoring bits >= 361.
template <unsigned K>
requires(K >= 1U && K < 64U)
[[nodiscard]] constexpr BitMask361 ShiftRight(const BitMask361& b) noexcept {
    BitMask361 out;
    const uint64_t w5 = b.words[5] & BitMask361::kLastWordMask;
    for (std::size_t w = 0; w < 4; ++w) {
        out.words[w] = (b.words[w] >> K) | (b.words[w + 1] << (64U - K));
    }
    out.words[4] = (b.words[4] >> K) | (w5 << (64U - K));
    out.words[5] = w5 >> K;
    return out;
}

/// Returns all orthogonal neighbors (up/down/left/right) of points in `mask` without row wraparound.
[[nodiscard]] constexpr BitMask361 OrthogonalNeighbors(const BitMask361& mask) noexcept {
    const BitMask361 clean = SanitizeMask(mask);
    return ShiftRight<1>(clean & kNotCol0Mask) |
           ShiftLeft<1>(clean & kNotCol18Mask) |
           ShiftRight<kDefaultBoardSize>(clean) |
           ShiftLeft<kDefaultBoardSize>(clean);
}

/// Returns all orthogonal neighbors of intersection `idx`.
[[nodiscard]] constexpr BitMask361 OrthogonalNeighbors(uint16_t idx) noexcept {
    return OrthogonalNeighbors(SinglePointMask(idx));
}

/// Returns all orthogonal neighbors of `coord`.
[[nodiscard]] constexpr BitMask361 OrthogonalNeighbors(Coord coord) noexcept {
    return OrthogonalNeighbors(SinglePointMask(coord));
}

/// Returns the mask of all empty intersections on `state`.
[[nodiscard]] constexpr BitMask361 EmptyPoints(const BoardState& state) noexcept {
    return ~(SanitizeMask(state.black_stones) | SanitizeMask(state.white_stones));
}

/// Returns the stone color at `idx`, or `Color::kEmpty` if unoccupied or out of range.
[[nodiscard]] constexpr Color StoneAt(const BoardState& state, uint16_t idx) noexcept {
    if (idx >= kBoardIntersections) {
        return Color::kEmpty;
    }
    if (state.black_stones.test(idx)) {
        return Color::kBlack;
    }
    if (state.white_stones.test(idx)) {
        return Color::kWhite;
    }
    return Color::kEmpty;
}

/// Returns the stone color at `coord`, or `Color::kEmpty` if unoccupied or invalid.
[[nodiscard]] constexpr Color StoneAt(const BoardState& state, Coord coord) noexcept {
    if (!coord.is_valid()) {
        return Color::kEmpty;
    }
    return StoneAt(state, MoveOrPass::from_coord(coord).index);
}

struct ChainInfo {
    Color color = Color::kEmpty;
    BitMask361 stones;
    BitMask361 liberties;
    uint32_t liberty_count = 0;
};

/// Expands `seed` within `domain` by 4-connectivity until fixed point.
[[nodiscard]] BitMask361 FloodFillComponent(const BitMask361& seed, const BitMask361& domain) noexcept;

/// Returns the liberty bitmask of `chain_stones` on `state`.
[[nodiscard]] BitMask361 ChainLibertiesMask(const BitMask361& chain_stones, const BoardState& state) noexcept;

/// Counts the liberties of `chain_stones` on `state`.
[[nodiscard]] uint32_t CountChainLiberties(const BitMask361& chain_stones, const BoardState& state) noexcept;

/// Extracts the connected chain containing `idx` together with its liberties.
[[nodiscard]] ChainInfo ExtractChain(const BoardState& state, uint16_t idx) noexcept;

/// Extracts the connected chain containing `coord` together with its liberties.
[[nodiscard]] ChainInfo ExtractChain(const BoardState& state, Coord coord) noexcept;

enum class BoardErrorCode : uint8_t {
    kUnsupportedBoardSize = 1,
    kInvalidPlayerColor   = 2,
    kInvalidMove          = 3,
    kOutOfRangeBitMask    = 4,
    kOverlappingStones    = 5,
    kZeroLibertyChain     = 6,
    kInvalidSimpleKoPoint = 7,
    kPointOccupied        = 8,
    kSimpleKoForbidden    = 9,
    kSuicideForbidden     = 10,
};

struct BoardError {
    BoardErrorCode code = BoardErrorCode::kInvalidMove;
    ErrorDetail detail;
};

struct MoveTransition {
    BoardState next_state;
    BitMask361 captured_stones;
    uint32_t captured_count = 0;
};

/// Validates 19x19 board invariants (size, bit bounds, non-overlap, simple ko point, no 0-liberty chains).
[[nodiscard]] Expected<void, BoardError> ValidateBoardState(const BoardState& state);

/// Validates the full `state` (including zero-liberty chains), computes the authoritative layout
/// hash from stone masks, and executes `move` by `player` under `chinese-ogs` basic rules.
[[nodiscard]] Expected<MoveTransition, BoardError> PlayMoveWithInfo(
    const BoardState& state,
    Color player,
    MoveOrPass move);

/// Validates the full `state`, computes the authoritative layout hash, executes `move`, and returns the resulting `BoardState`.
[[nodiscard]] Expected<BoardState, BoardError> PlayMove(
    const BoardState& state,
    Color player,
    MoveOrPass move);

/// Validates the full `state`, computes the authoritative layout hash, executes `colored_move`, and returns the resulting `BoardState`.
[[nodiscard]] Expected<BoardState, BoardError> PlayMove(
    const BoardState& state,
    ColoredMove colored_move);

/// Returns true iff `state` passes full board validation and `move` by `to_play` is legal under `chinese-ogs` basic legality.
[[nodiscard]] bool IsLegalMove(const BoardState& state, Color to_play, MoveOrPass move) noexcept;

/// Validates the full `state` and enumerates all legal moves (including pass) in canonical `MoveOrPass` ascending order (`0..360, 361`).
[[nodiscard]] Expected<std::vector<MoveOrPass>, BoardError> EnumerateLegalMoves(
    const BoardState& state,
    Color to_play);

/// Alias for `EnumerateLegalMoves`.
[[nodiscard]] Expected<std::vector<MoveOrPass>, BoardError> legal_moves(
    const BoardState& state,
    Color to_play);

/// Validated 19x19 board state machine tracking board state, side to play, and layout Zobrist hash.
/// Initial validation and hashing occur once in `create()`; subsequent `play()` transitions update `position_hash` incrementally.
class BoardStateMachine {
public:
    /// Creates a `BoardStateMachine` after validating `initial_board` and `to_play`, syncing `position_hash`.
    [[nodiscard]] static Expected<BoardStateMachine, BoardError> create(
        BoardState initial_board = BoardState{},
        Color to_play = Color::kBlack);

    [[nodiscard]] const BoardState& state() const noexcept { return state_; }
    [[nodiscard]] Color to_play() const noexcept { return to_play_; }
    [[nodiscard]] uint64_t position_hash() const noexcept { return state_.position_hash; }

    [[nodiscard]] Color stone_at(Coord coord) const noexcept { return StoneAt(state_, coord); }
    [[nodiscard]] ChainInfo chain_at(Coord coord) const noexcept { return ExtractChain(state_, coord); }

    [[nodiscard]] bool is_legal(MoveOrPass move) const noexcept;
    [[nodiscard]] std::vector<MoveOrPass> legal_moves() const;
    [[nodiscard]] Expected<MoveTransition, BoardError> play(MoveOrPass move);

private:
    BoardStateMachine(BoardState state, Color to_play) noexcept
        : state_(std::move(state)), to_play_(to_play) {}

    BoardState state_;
    Color to_play_ = Color::kBlack;
};

} // namespace tsumego::v1
