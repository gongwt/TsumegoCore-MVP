#include "topology/focus_scanner.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <utility>

#include "common/board_state.hpp"

namespace tsumego::v1 {
namespace {

bool MatchesBoundingBox(uint8_t val, uint8_t min_val, uint8_t max_val) noexcept {
    return val >= min_val && val <= max_val;
}

bool HasHorizontalSymmetry(
    const BitMask361& pocket,
    uint8_t min_c,
    uint8_t max_c) noexcept {
    bool ok = true;
    ForEachPoint(pocket, [&](uint16_t idx) {
        if (!ok) {
            return;
        }
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        const uint8_t mir_c = static_cast<uint8_t>(min_c + max_c - c);
        if (!pocket.test(Coord{r, mir_c})) {
            ok = false;
        }
    });
    return ok;
}

bool HasVerticalSymmetry(
    const BitMask361& pocket,
    uint8_t min_r,
    uint8_t max_r) noexcept {
    bool ok = true;
    ForEachPoint(pocket, [&](uint16_t idx) {
        if (!ok) {
            return;
        }
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        const uint8_t mir_r = static_cast<uint8_t>(min_r + max_r - r);
        if (!pocket.test(Coord{mir_r, c})) {
            ok = false;
        }
    });
    return ok;
}

bool HasRotational180Symmetry(
    const BitMask361& pocket,
    uint8_t min_r,
    uint8_t max_r,
    uint8_t min_c,
    uint8_t max_c) noexcept {
    bool ok = true;
    ForEachPoint(pocket, [&](uint16_t idx) {
        if (!ok) {
            return;
        }
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        const uint8_t mir_r = static_cast<uint8_t>(min_r + max_r - r);
        const uint8_t mir_c = static_cast<uint8_t>(min_c + max_c - c);
        if (!pocket.test(Coord{mir_r, mir_c})) {
            ok = false;
        }
    });
    return ok;
}

bool IsDiagonalNeighborOnColor(
    const BitMask361& stones,
    Coord pt,
    int dr,
    int dc) noexcept {
    const int nr = static_cast<int>(pt.row) + dr;
    const int nc = static_cast<int>(pt.col) + dc;
    if (nr < 0 || nr >= kDefaultBoardSize || nc < 0 || nc >= kDefaultBoardSize) {
        return false;
    }
    return stones.test(Coord{static_cast<uint8_t>(nr), static_cast<uint8_t>(nc)});
}

bool HasFirstOrSecondLineTigerMouthSignal(
    Coord pt,
    const BoardState& board,
    const BitMask361& core_area) noexcept {
    const uint8_t edge_r = std::min<uint8_t>(pt.row, static_cast<uint8_t>(kDefaultBoardSize - 1U - pt.row));
    const uint8_t edge_c = std::min<uint8_t>(pt.col, static_cast<uint8_t>(kDefaultBoardSize - 1U - pt.col));
    const uint8_t line_depth = std::min(edge_r, edge_c);
    if (line_depth > 1U) {
        return false;
    }
    const BitMask361 pt_mask = SinglePointMask(pt);
    if ((OrthogonalNeighbors(pt_mask) & core_area).empty() && !core_area.test(pt)) {
        return false;
    }

    const auto has_mouth_pattern = [&](const BitMask361& color_stones) -> bool {
        // Check each of 4 diagonal orientations for a tiger's mouth (2 diagonal + 1 orthogonal support
        // forming an eye-making or edge-clamp jaw around `pt`).
        static constexpr std::array<std::pair<int, int>, 4> kDiags{{
            {-1, -1}, {-1, 1}, {1, -1}, {1, 1},
        }};
        for (const auto& [dr, dc] : kDiags) {
            if (!IsDiagonalNeighborOnColor(color_stones, pt, dr, dc)) {
                continue;
            }
            const bool ortho_r = IsDiagonalNeighborOnColor(color_stones, pt, dr, 0);
            const bool ortho_c = IsDiagonalNeighborOnColor(color_stones, pt, 0, dc);
            const bool opp_diag_r = IsDiagonalNeighborOnColor(color_stones, pt, dr, -dc);
            const bool opp_diag_c = IsDiagonalNeighborOnColor(color_stones, pt, -dr, dc);
            // Classic tiger's mouth: two opposite-side diagonal/orthogonal jaws or 1st/2nd-line eye mouth
            if ((ortho_r && (opp_diag_c || ortho_c || line_depth == 0U)) ||
                (ortho_c && (opp_diag_r || ortho_r || line_depth == 0U)) ||
                (opp_diag_r && !ortho_r) ||
                (opp_diag_c && !ortho_c)) {
                return true;
            }
        }
        return false;
    };

    return has_mouth_pattern(board.black_stones) || has_mouth_pattern(board.white_stones);
}

struct PocketAnalysis {
    BitMask361 points;
    uint8_t min_r = 0;
    uint8_t max_r = 0;
    uint8_t min_c = 0;
    uint8_t max_c = 0;
    uint8_t max_internal_degree = 0;
    bool horiz_sym = false;
    bool vert_sym = false;
    bool rot_sym = false;
};

PocketAnalysis AnalyzePocket(const BitMask361& pocket_points) noexcept {
    PocketAnalysis pa;
    pa.points = pocket_points;
    pa.min_r = kDefaultBoardSize;
    pa.min_c = kDefaultBoardSize;
    ForEachPoint(pocket_points, [&](uint16_t idx) {
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        pa.min_r = std::min(pa.min_r, r);
        pa.max_r = std::max(pa.max_r, r);
        pa.min_c = std::min(pa.min_c, c);
        pa.max_c = std::max(pa.max_c, c);
        const uint8_t deg = static_cast<uint8_t>((OrthogonalNeighbors(idx) & pocket_points).count());
        pa.max_internal_degree = std::max(pa.max_internal_degree, deg);
    });
    pa.horiz_sym = HasHorizontalSymmetry(pocket_points, pa.min_c, pa.max_c);
    pa.vert_sym = HasVerticalSymmetry(pocket_points, pa.min_r, pa.max_r);
    pa.rot_sym = HasRotational180Symmetry(pocket_points, pa.min_r, pa.max_r, pa.min_c, pa.max_c);
    return pa;
}

} // namespace

Expected<std::vector<FocusMoveCandidate>, TopologyError> ScanFocusMovesDetailed(
    const BoardHistory& history,
    const BoardTopology& topology,
    const ResolvedTarget& target,
    std::size_t max_candidates) {
    const BoardState& board = history.board();
    if (auto val = ValidateBoardState(board); !val) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = std::move(val.error().detail),
        });
    }
    if (SanitizeMask(board.black_stones) != SanitizeMask(topology.board.black_stones) ||
        SanitizeMask(board.white_stones) != SanitizeMask(topology.board.white_stones)) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidBoardState,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = ErrorDetail{
                .field = "topology",
                .reason = "BoardTopology stone masks do not match history.board().",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }
    if (HasOutOfRangeBits(target.target_zone) || target.target_zone.empty()) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kInvalidTargetZone,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = ErrorDetail{
                .field = "target_zone",
                .reason = "ResolvedTarget::target_zone must be non-empty and within 19x19 bounds.",
                .query_id = std::nullopt,
                .actual_rules = std::nullopt,
            },
        });
    }

    const Color to_play = history.to_play();
    const Color opp_color = OppositeColor(to_play);

    const BitMask361 core = SanitizeMask(target.target_zone | target.original_target_stones);
    BitMask361 local_area = core | OrthogonalNeighbors(core);
    local_area = local_area | OrthogonalNeighbors(local_area);

    BitMask361 opp_near_core;
    for (const ChainTopology& ch : topology.chains) {
        const bool touches_core =
            !(ch.stones & core).empty() || !(OrthogonalNeighbors(ch.stones) & core).empty();
        if (touches_core) {
            if (ch.liberty_count <= 3U) {
                local_area = local_area | ch.liberties;
            }
            if (ch.color == opp_color) {
                opp_near_core = opp_near_core | ch.stones;
            }
        }
    }

    // Collect local tactical pockets (both enclosed small empty regions and target_zone empty pockets)
    std::vector<PocketAnalysis> pockets;
    for (const EmptyRegionTopology& reg : topology.empty_regions) {
        if (!reg.is_open_exterior && reg.point_count >= 3U && reg.point_count <= 15U &&
            !(reg.points & local_area).empty()) {
            pockets.push_back(AnalyzePocket(reg.points));
        }
    }
    BitMask361 zone_empty = target.target_zone & EmptyPoints(board);
    while (!zone_empty.empty()) {
        const uint16_t anchor = FirstPointIndex(zone_empty);
        const BitMask361 comp = FloodFillComponent(SinglePointMask(anchor), zone_empty);
        zone_empty = zone_empty & ~comp;
        const uint32_t cnt = comp.count();
        if (cnt >= 3U && cnt <= 15U) {
            bool already = false;
            for (const PocketAnalysis& existing : pockets) {
                if (existing.points == comp) {
                    already = true;
                    break;
                }
            }
            if (!already) {
                pockets.push_back(AnalyzePocket(comp));
            }
        }
    }

    const BitMask361 candidate_empty = SanitizeMask(local_area & EmptyPoints(board));
    std::vector<FocusMoveCandidate> results;

    ForEachPoint(candidate_empty, [&](uint16_t idx) {
        const MoveOrPass move{idx};
        if (!history.is_legal(move)) {
            return;
        }
        const Coord pt = move.to_coord();
        const BitMask361 pt_mask = SinglePointMask(idx);
        const BitMask361 nbrs = OrthogonalNeighbors(idx);

        int32_t score = 0;
        uint16_t features = kFocusNone;

        // 1. Pocket symmetry center & eye-vital nakade point
        for (const PocketAnalysis& pa : pockets) {
            if (!pa.points.test(idx) ||
                !MatchesBoundingBox(pt.row, pa.min_r, pa.max_r) ||
                !MatchesBoundingBox(pt.col, pa.min_c, pa.max_c)) {
                continue;
            }
            const bool exact_r = (static_cast<int>(pt.row) * 2 ==
                                  static_cast<int>(pa.min_r) + static_cast<int>(pa.max_r));
            const bool exact_c = (static_cast<int>(pt.col) * 2 ==
                                  static_cast<int>(pa.min_c) + static_cast<int>(pa.max_c));
            const bool on_sym_center =
                (pa.horiz_sym && pa.vert_sym && exact_r && exact_c) ||
                (pa.horiz_sym && exact_c && !pa.vert_sym) ||
                (pa.vert_sym && exact_r && !pa.horiz_sym) ||
                (pa.rot_sym && exact_r && exact_c);
            if (on_sym_center) {
                features |= kLocalSymmetryCenter;
                score += (pa.horiz_sym && pa.vert_sym) ? 35 : 25;
            }

            const uint8_t deg = static_cast<uint8_t>((nbrs & pa.points).count());
            if (deg >= 2U && deg == pa.max_internal_degree) {
                features |= kEyeVitalNakade;
                score += 20 + static_cast<int32_t>(deg) * 6;
            }
        }

        // 2. Adjacent capture, throw-in sacrifice, atari, rescue, and cut/connect
        std::vector<uint16_t> adj_friendly_cids;
        std::vector<uint16_t> adj_opp_cids;
        bool rescues_atari = false;
        bool puts_opp_in_atari = false;
        ForEachPoint(nbrs, [&](uint16_t nbr_idx) {
            const ChainTopology* ch = topology.chain_at(nbr_idx);
            if (ch == nullptr) {
                return;
            }
            if (ch->color == to_play) {
                if (std::find(adj_friendly_cids.begin(), adj_friendly_cids.end(), ch->chain_id) ==
                    adj_friendly_cids.end()) {
                    adj_friendly_cids.push_back(ch->chain_id);
                    if (ch->liberty_count == 1U && !(OrthogonalNeighbors(ch->stones) & core).empty()) {
                        rescues_atari = true;
                    }
                }
            } else {
                if (std::find(adj_opp_cids.begin(), adj_opp_cids.end(), ch->chain_id) ==
                    adj_opp_cids.end()) {
                    adj_opp_cids.push_back(ch->chain_id);
                    if (ch->liberty_count == 2U && !(ch->stones & opp_near_core).empty()) {
                        puts_opp_in_atari = true;
                    }
                }
            }
        });

        auto sim = PlayMoveWithInfo(board, to_play, move);
        if (!sim) {
            return;
        }
        const ChainInfo placed = ExtractChain(sim->next_state, pt);

        if (sim->captured_count > 0U &&
            !(sim->captured_stones & (core | OrthogonalNeighbors(core))).empty()) {
            features |= kCapturesAdjacentOpponent;
            score += 40 + static_cast<int32_t>(std::min<uint32_t>(sim->captured_count, 6U)) * 4;
        }

        if (placed.stones.count() <= 2U && placed.liberty_count == 1U &&
            !(OrthogonalNeighbors(placed.stones) & opp_near_core).empty()) {
            features |= kThrowInSacrifice;
            score += 36;
        }

        if ((rescues_atari && placed.liberty_count >= 2U) || puts_opp_in_atari) {
            features |= kAtariOrRescueTactic;
            score += rescues_atari ? 32 : 24;
        }

        if (adj_friendly_cids.size() >= 2U || adj_opp_cids.size() >= 2U) {
            features |= kCutOrConnectKeyPoint;
            score += 18;
        }

        // 3. 1st / 2nd-line tiger's mouth formation or vital strike
        if (HasFirstOrSecondLineTigerMouthSignal(pt, board, core)) {
            features |= kTigerMouthFirstSecondLine;
            score += 22;
        }

        if (!(pt_mask & core).empty()) {
            score += 2;
        }

        if (features != kFocusNone) {
            results.push_back(FocusMoveCandidate{
                .move = move,
                .score = score,
                .features = features,
            });
        }
    });

    std::sort(results.begin(), results.end(), [](const FocusMoveCandidate& a, const FocusMoveCandidate& b) {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return a.move.index < b.move.index;
    });

    if (results.size() > max_candidates) {
        results.resize(max_candidates);
    }
    return results;
}

Expected<std::vector<FocusMoveCandidate>, TopologyError> ScanFocusMovesDetailed(
    const ResolvedProblemContext& ctx,
    std::size_t max_candidates) {
    return ScanFocusMovesDetailed(
        ctx.history.history, ctx.topology, ctx.target, max_candidates);
}

Expected<std::vector<MoveOrPass>, TopologyError> ScanFocusMoves(
    const ResolvedProblemContext& ctx,
    std::size_t max_candidates) {
    auto detailed = ScanFocusMovesDetailed(ctx, max_candidates);
    if (!detailed) {
        return tl::unexpected(std::move(detailed.error()));
    }
    std::vector<MoveOrPass> moves;
    moves.reserve(detailed->size());
    for (const FocusMoveCandidate& cand : *detailed) {
        moves.push_back(cand.move);
    }
    return moves;
}

} // namespace tsumego::v1
