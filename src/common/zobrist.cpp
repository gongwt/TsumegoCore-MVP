#include "common/zobrist.hpp"

#include <array>
#include <bit>
#include <cstddef>

namespace tsumego::v1 {
namespace {

constexpr uint64_t kZobristSeed = 0x5473756D65676F31ULL; // "Tsumego1"

constexpr uint64_t SplitMix64Next(uint64_t& state) noexcept {
    state += 0x9E3779B97F4A7C15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
}

constexpr uint64_t NextNonZeroKey(uint64_t& state) noexcept {
    uint64_t val = 0ULL;
    while (val == 0ULL) {
        val = SplitMix64Next(state);
    }
    return val;
}

struct ZobristTable {
    std::array<uint64_t, kBoardIntersections> black_stones{};
    std::array<uint64_t, kBoardIntersections> white_stones{};
    std::array<uint64_t, kBoardIntersections> simple_ko{};
    uint64_t black_to_move = 0ULL;
    uint64_t white_to_move = 0ULL;
};

constexpr ZobristTable BuildZobristTable() noexcept {
    ZobristTable table{};
    uint64_t state = kZobristSeed;
    for (std::size_t i = 0; i < kBoardIntersections; ++i) {
        table.black_stones[i] = NextNonZeroKey(state);
    }
    for (std::size_t i = 0; i < kBoardIntersections; ++i) {
        table.white_stones[i] = NextNonZeroKey(state);
    }
    for (std::size_t i = 0; i < kBoardIntersections; ++i) {
        table.simple_ko[i] = NextNonZeroKey(state);
    }
    table.black_to_move = NextNonZeroKey(state);
    table.white_to_move = NextNonZeroKey(state);
    return table;
}

inline constexpr ZobristTable kZobristTable = BuildZobristTable();

uint64_t HashStoneMask(const BitMask361& stones, const std::array<uint64_t, kBoardIntersections>& keys) noexcept {
    uint64_t h = 0ULL;
    for (std::size_t w = 0; w < 6; ++w) {
        uint64_t word = stones.words[w];
        if (w == 5U) {
            word &= BitMask361::kLastWordMask;
        }
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const std::size_t idx = w * 64U + bit;
            h ^= keys[idx];
            word &= (word - 1ULL);
        }
    }
    return h;
}

} // namespace

uint64_t ZobristStoneKey(Color color, uint16_t point_idx) noexcept {
    if (point_idx >= kBoardIntersections) {
        return 0ULL;
    }
    if (color == Color::kBlack) {
        return kZobristTable.black_stones[point_idx];
    }
    if (color == Color::kWhite) {
        return kZobristTable.white_stones[point_idx];
    }
    return 0ULL;
}

uint64_t ZobristStoneKey(Color color, Coord coord) noexcept {
    if (!coord.is_valid()) {
        return 0ULL;
    }
    return ZobristStoneKey(color, MoveOrPass::from_coord(coord).index);
}

uint64_t ZobristSideToMoveKey(Color to_play) noexcept {
    if (to_play == Color::kBlack) {
        return kZobristTable.black_to_move;
    }
    if (to_play == Color::kWhite) {
        return kZobristTable.white_to_move;
    }
    return 0ULL;
}

uint64_t ZobristSimpleKoKey(std::optional<Coord> simple_ko_point) noexcept {
    if (!simple_ko_point.has_value() || !simple_ko_point->is_valid()) {
        return 0ULL;
    }
    return kZobristTable.simple_ko[MoveOrPass::from_coord(*simple_ko_point).index];
}

uint64_t ComputePositionHash(
    const BitMask361& black_stones,
    const BitMask361& white_stones) noexcept {
    return HashStoneMask(black_stones, kZobristTable.black_stones) ^
           HashStoneMask(white_stones, kZobristTable.white_stones);
}

uint64_t ComputePositionHash(const BoardState& state) noexcept {
    return ComputePositionHash(state.black_stones, state.white_stones);
}

void SyncPositionHash(BoardState& state) noexcept {
    state.position_hash = ComputePositionHash(state.black_stones, state.white_stones);
}

} // namespace tsumego::v1
