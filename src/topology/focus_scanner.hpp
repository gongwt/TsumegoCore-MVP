#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/board_history.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum FocusFeature : uint16_t {
    kFocusNone                  = 0U,
    kLocalSymmetryCenter        = 1U << 0U,
    kEyeVitalNakade             = 1U << 1U,
    kCapturesAdjacentOpponent   = 1U << 2U,
    kThrowInSacrifice           = 1U << 3U,
    kAtariOrRescueTactic        = 1U << 4U,
    kTigerMouthFirstSecondLine  = 1U << 5U,
    kCutOrConnectKeyPoint       = 1U << 6U,
};

struct FocusMoveCandidate {
    MoveOrPass move;
    int32_t score = 0;
    uint16_t features = kFocusNone;
};

/// Scans legal unframed moves in the local target zone for tactical vital points (symmetry centers,
/// nakade points, throw-ins, captures, atari/rescue moves, 1st/2nd-line tiger's mouths, and cuts).
/// Strictly respects `history` legality (simple ko and `chinese-ogs` PSK) and never emits `pass`.
[[nodiscard]] Expected<std::vector<FocusMoveCandidate>, TopologyError> ScanFocusMovesDetailed(
    const BoardHistory& history,
    const BoardTopology& topology,
    const ResolvedTarget& target,
    std::size_t max_candidates = kBoardIntersections);

/// Convenience overload using `ResolvedProblemContext`.
[[nodiscard]] Expected<std::vector<FocusMoveCandidate>, TopologyError> ScanFocusMovesDetailed(
    const ResolvedProblemContext& ctx,
    std::size_t max_candidates = kBoardIntersections);

/// Returns sorted focus moves (score descending, canonical `MoveOrPass` index ascending on ties).
[[nodiscard]] Expected<std::vector<MoveOrPass>, TopologyError> ScanFocusMoves(
    const ResolvedProblemContext& ctx,
    std::size_t max_candidates = kBoardIntersections);

} // namespace tsumego::v1
