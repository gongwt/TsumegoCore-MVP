#pragma once

#include <cstdint>
#include <optional>

#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Returns the deterministic 64-bit Zobrist key for a stone of `color` at `point_idx`.
/// Returns 0 if `point_idx >= kBoardIntersections` or `color` is `Color::kEmpty`.
[[nodiscard]] uint64_t ZobristStoneKey(Color color, uint16_t point_idx) noexcept;

/// Returns the deterministic 64-bit Zobrist key for a stone of `color` at `coord`.
/// Returns 0 if `coord` is out of bounds or `color` is `Color::kEmpty`.
[[nodiscard]] uint64_t ZobristStoneKey(Color color, Coord coord) noexcept;

/// Returns the deterministic 64-bit Zobrist key for the side to move (for TT keys, not position_hash).
/// Returns 0 for `Color::kEmpty`.
[[nodiscard]] uint64_t ZobristSideToMoveKey(Color to_play) noexcept;

/// Returns the deterministic 64-bit Zobrist key for a simple ko point (for TT keys, not position_hash).
/// Returns 0 if `simple_ko_point` is empty or invalid.
[[nodiscard]] uint64_t ZobristSimpleKoKey(std::optional<Coord> simple_ko_point) noexcept;

/// Computes the pure stone-layout 64-bit Zobrist hash (empty board hashes to 0).
[[nodiscard]] uint64_t ComputePositionHash(
    const BitMask361& black_stones,
    const BitMask361& white_stones) noexcept;

/// Computes the pure stone-layout 64-bit Zobrist hash for `state`.
[[nodiscard]] uint64_t ComputePositionHash(const BoardState& state) noexcept;

/// Updates `state.position_hash` in place to match its current stone masks.
void SyncPositionHash(BoardState& state) noexcept;

} // namespace tsumego::v1
