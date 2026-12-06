#pragma once

#include <cstdint>
#include <optional>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "topology/benson.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Describes the optional neutral symmetric 1-point sente dame probe module (`T2.3` / F2).
/// - When `enabled == false`: occupies 0 intersections, does not touch `allowMoves`, `komi_delta == 0.0`.
/// - When `enabled == true`: constructs a 180-degree symmetric neutral enclosure around `dame_coord`
///   where both protector groups are independently Benson pass-alive, `dame_coord` is wired into BOTH
///   `allow_moves_black` and `allow_moves_white`, `black_reference_points == white_reference_points`,
///   and occupying `dame_coord` gives +1 / -1 Chinese area swing (2-point spread, 0 baseline komi delta).
struct NeutralSenteDamePlacement {
    bool enabled = false;
    std::optional<Coord> dame_coord;
    BitMask361 footprint;
    BitMask361 guard_zone;
    BitMask361 black_stones;
    BitMask361 white_stones;
    int32_t black_reference_points = 0;
    int32_t white_reference_points = 0;
    double komi_delta = 0.0;
    int32_t black_occupy_delta_black = 0;
    int32_t white_occupy_delta_black = 0;
};

/// Places the optional neutral sente dame module on `base_board`, disjoint from `forbidden_mask`.
/// If `enabled == false`, returns an empty `NeutralSenteDamePlacement` occupying no intersections.
[[nodiscard]] Expected<NeutralSenteDamePlacement, FramingError> BuildNeutralSenteDame(
    const BoardState& base_board,
    const BitMask361& forbidden_mask,
    bool enabled);

/// Enumerates up to `max_candidates` isolated neutral sente dame placements (corner/edge-flush first),
/// each disjoint from `forbidden_mask` and existing stones and with zero stone contact outside its footprint.
[[nodiscard]] std::vector<NeutralSenteDamePlacement> EnumerateNeutralSenteDameCandidates(
    const BoardState& base_board,
    const BitMask361& forbidden_mask,
    std::size_t max_candidates = 32U);

/// Wires `placement.dame_coord` into BOTH `allow_moves_black` and `allow_moves_white` iff enabled.
void ApplyNeutralSenteDameToAllowMoves(
    const NeutralSenteDamePlacement& placement,
    BitMask361& allow_moves_black,
    BitMask361& allow_moves_white) noexcept;

/// Independently verifies that `placement` on `board_with_dame` respects enablement state,
/// isolation, Benson pass-alive protectors, dual-side `allowMoves` wiring, +1/-1 occupancy deltas,
/// and exact 0 outer reference score contribution.
[[nodiscard]] Expected<void, FramingError> VerifyNeutralSenteDame(
    const BoardState& board_with_dame,
    const NeutralSenteDamePlacement& placement,
    const BitMask361& allow_moves_black,
    const BitMask361& allow_moves_white);

} // namespace tsumego::v1
