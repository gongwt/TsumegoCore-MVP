#include "framing/sente_dame.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

struct SenteDameCandidate {
    NeutralSenteDamePlacement placement;
    int32_t min_dist_to_forbidden = 0;
};

void AddPoint(BitMask361& mask, uint8_t row, uint8_t col) noexcept {
    mask.set(Coord{row, col});
}

int32_t ComputeMinManhattanDist(const BitMask361& footprint, const BitMask361& forbidden) noexcept {
    if (forbidden.empty()) {
        return 100;
    }
    BitMask361 frontier = SanitizeMask(footprint);
    const BitMask361 target = SanitizeMask(forbidden);
    for (int32_t dist = 0; dist <= 36; ++dist) {
        if (!(frontier & target).empty()) {
            return dist;
        }
        const BitMask361 next = (frontier | OrthogonalNeighbors(frontier)) & kAllBoardPointsMask;
        if (next == frontier) {
            break;
        }
        frontier = next;
    }
    return 100;
}

NeutralSenteDamePlacement MakeRectPlacement(
    uint8_t top,
    uint8_t left,
    uint8_t height,
    uint8_t width,
    const std::vector<std::pair<uint8_t, uint8_t>>& black_rel,
    const std::vector<std::pair<uint8_t, uint8_t>>& white_rel,
    uint8_t dame_dr,
    uint8_t dame_dc,
    int32_t ref_points_each) {
    NeutralSenteDamePlacement p;
    p.enabled = true;
    p.dame_coord = Coord{static_cast<uint8_t>(top + dame_dr), static_cast<uint8_t>(left + dame_dc)};
    for (uint8_t dr = 0; dr < height; ++dr) {
        for (uint8_t dc = 0; dc < width; ++dc) {
            AddPoint(p.footprint, static_cast<uint8_t>(top + dr), static_cast<uint8_t>(left + dc));
        }
    }
    p.guard_zone = OrthogonalNeighbors(p.footprint) & ~p.footprint;
    for (const auto& [dr, dc] : black_rel) {
        AddPoint(p.black_stones, static_cast<uint8_t>(top + dr), static_cast<uint8_t>(left + dc));
    }
    for (const auto& [dr, dc] : white_rel) {
        AddPoint(p.white_stones, static_cast<uint8_t>(top + dr), static_cast<uint8_t>(left + dc));
    }
    p.black_reference_points = ref_points_each;
    p.white_reference_points = ref_points_each;
    p.komi_delta = 0.0;
    p.black_occupy_delta_black = 1;
    p.white_occupy_delta_black = -1;
    return p;
}

struct DameShapeSpec {
    uint8_t height = 0;
    uint8_t width = 0;
    uint8_t dame_dr = 0;
    uint8_t dame_dc = 0;
    int32_t ref_points_each = 0;
    std::vector<std::pair<uint8_t, uint8_t>> black_rel;
    std::vector<std::pair<uint8_t, uint8_t>> white_rel;
};

DameShapeSpec TransposeSpec(const DameShapeSpec& s) {
    DameShapeSpec out;
    out.height = s.width;
    out.width = s.height;
    out.dame_dr = s.dame_dc;
    out.dame_dc = s.dame_dr;
    out.ref_points_each = s.ref_points_each;
    for (const auto& [r, c] : s.black_rel) {
        out.black_rel.emplace_back(c, r);
    }
    for (const auto& [r, c] : s.white_rel) {
        out.white_rel.emplace_back(c, r);
    }
    return out;
}

std::vector<DameShapeSpec> BuildDameShapeSpecs() {
    // Shape 1: 3x11 (33 cells, dame at (1,5)), each side has 14 stones + 2 1-pt eyes = 16 area pts.
    DameShapeSpec s3x11;
    s3x11.height = 3;
    s3x11.width = 11;
    s3x11.dame_dr = 1;
    s3x11.dame_dc = 5;
    s3x11.ref_points_each = 16;
    for (uint8_t c = 0; c <= 5; ++c) {
        s3x11.black_rel.emplace_back(0, c);
    }
    s3x11.black_rel.emplace_back(1, 0);
    s3x11.black_rel.emplace_back(1, 2);
    s3x11.black_rel.emplace_back(1, 4);
    for (uint8_t c = 0; c <= 4; ++c) {
        s3x11.black_rel.emplace_back(2, c);
    }
    for (const auto& [r, c] : s3x11.black_rel) {
        s3x11.white_rel.emplace_back(static_cast<uint8_t>(2U - r), static_cast<uint8_t>(10U - c));
    }

    // Shape 2: 7x5 (35 cells, dame at (3,2)), each side has 15 stones + 2 1-pt eyes = 17 area pts.
    DameShapeSpec s7x5;
    s7x5.height = 7;
    s7x5.width = 5;
    s7x5.dame_dr = 3;
    s7x5.dame_dc = 2;
    s7x5.ref_points_each = 17;
    for (uint8_t c = 0; c <= 4; ++c) {
        s7x5.black_rel.emplace_back(0, c);
        s7x5.black_rel.emplace_back(2, c);
    }
    s7x5.black_rel.emplace_back(1, 0);
    s7x5.black_rel.emplace_back(1, 2);
    s7x5.black_rel.emplace_back(1, 4);
    s7x5.black_rel.emplace_back(3, 0);
    s7x5.black_rel.emplace_back(3, 1);
    for (const auto& [r, c] : s7x5.black_rel) {
        s7x5.white_rel.emplace_back(static_cast<uint8_t>(6U - r), static_cast<uint8_t>(4U - c));
    }

    return {s3x11, TransposeSpec(s3x11), s7x5, TransposeSpec(s7x5)};
}

std::vector<NeutralSenteDamePlacement> GenerateEdgeDamePlacements() {
    // 9x4 (35-cell) edge-anchored symmetric neutral dame: flush against one board edge,
    // each side has 15 stones + 2 1-pt eyes (one interior, one on the board edge) = 17 area pts.
    // Canonical right-edge layout (r = 0..8, c = 0..3 where c = 3 lies on col 18):
    //   r=0..3, c=0..3: Black stones except eyes (1,1) and (1,3)
    //   r=4, c=0 excluded from footprint; (4,1)=B, (4,2)=dame, (4,3)=W
    //   r=5..8, c=0..3: White stones except eyes (7,1) and (7,3)
    auto map_edge_pt = [](uint8_t edge, uint8_t anchor, uint8_t lr, uint8_t lc) -> Coord {
        switch (edge) {
            case 0: // right edge: anchor = top row, lr in 0..8, lc=3 -> col 18
                return Coord{static_cast<uint8_t>(anchor + lr), static_cast<uint8_t>(15U + lc)};
            case 1: // left edge: anchor = top row, lr in 0..8, lc=3 -> col 0
                return Coord{static_cast<uint8_t>(anchor + lr), static_cast<uint8_t>(3U - lc)};
            case 2: // top edge: anchor = left col, lr in 0..8 -> col, lc=3 -> row 0
                return Coord{static_cast<uint8_t>(3U - lc), static_cast<uint8_t>(anchor + lr)};
            case 3: // bottom edge: anchor = left col, lr in 0..8 -> col, lc=3 -> row 18
            default:
                return Coord{static_cast<uint8_t>(15U + lc), static_cast<uint8_t>(anchor + lr)};
        }
    };

    std::vector<NeutralSenteDamePlacement> out;
    for (uint8_t edge = 0; edge < 4U; ++edge) {
        for (uint8_t anchor = 0; anchor + 9U <= kDefaultBoardSize; ++anchor) {
            NeutralSenteDamePlacement p;
            p.enabled = true;
            p.dame_coord = map_edge_pt(edge, anchor, 4U, 2U);
            for (uint8_t lr = 0; lr < 9U; ++lr) {
                for (uint8_t lc = 0; lc < 4U; ++lc) {
                    if (lr == 4U && lc == 0U) {
                        continue; // Keep total non-dame cells at 34 (17 vs 17 exact tie)
                    }
                    const Coord bc = map_edge_pt(edge, anchor, lr, lc);
                    p.footprint.set(bc);
                    if (lr <= 3U) {
                        if (!(lr == 1U && (lc == 1U || lc == 3U))) {
                            p.black_stones.set(bc);
                        }
                    } else if (lr >= 5U) {
                        if (!(lr == 7U && (lc == 1U || lc == 3U))) {
                            p.white_stones.set(bc);
                        }
                    } else if (lc == 1U) {
                        p.black_stones.set(bc);
                    } else if (lc == 3U) {
                        p.white_stones.set(bc);
                    }
                }
            }
            p.guard_zone = OrthogonalNeighbors(p.footprint) & ~p.footprint;
            p.black_reference_points = 17;
            p.white_reference_points = 17;
            p.komi_delta = 0.0;
            p.black_occupy_delta_black = 1;
            p.white_occupy_delta_black = -1;
            out.push_back(std::move(p));
        }
    }
    return out;
}

std::vector<NeutralSenteDamePlacement> GenerateCornerLDamePlacements() {
    // 25-cell corner-anchored symmetric neutral dame (12 vs 12 + 1 dame at (2, 0)).
    // 4 corners x 2 transpositions = 8 compact candidates.
    std::vector<NeutralSenteDamePlacement> out;
    out.reserve(8U);
    for (uint8_t corner_id = 0; corner_id < 4U; ++corner_id) {
        for (const bool transposed : {false, true}) {
            auto map_pt = [&](uint8_t dr, uint8_t dc) noexcept -> Coord {
                const uint8_t lr = transposed ? dc : dr;
                const uint8_t lc = transposed ? dr : dc;
                const uint8_t r = (corner_id >= 2U) ? static_cast<uint8_t>(18U - lr) : lr;
                const uint8_t c = ((corner_id & 1U) != 0U) ? static_cast<uint8_t>(18U - lc) : lc;
                return Coord{r, c};
            };
            NeutralSenteDamePlacement p;
            p.enabled = true;
            p.dame_coord = map_pt(2U, 0U);
            p.footprint.set(*p.dame_coord);
            for (uint8_t dr = 0; dr <= 1U; ++dr) {
                for (uint8_t dc = 0; dc <= 5U; ++dc) {
                    const Coord pt = map_pt(dr, dc);
                    p.footprint.set(pt);
                    if (!(dr == 0U && (dc == 2U || dc == 4U))) {
                        p.black_stones.set(pt);
                    }
                }
            }
            p.footprint.set(map_pt(2U, 1U));
            p.white_stones.set(map_pt(2U, 1U));
            p.footprint.set(map_pt(3U, 2U));
            p.white_stones.set(map_pt(3U, 2U));
            for (uint8_t dr = 3U; dr <= 7U; ++dr) {
                for (uint8_t dc = 0U; dc <= 1U; ++dc) {
                    const Coord pt = map_pt(dr, dc);
                    p.footprint.set(pt);
                    if (!(dc == 0U && (dr == 4U || dr == 6U))) {
                        p.white_stones.set(pt);
                    }
                }
            }
            p.guard_zone = OrthogonalNeighbors(p.footprint) & ~p.footprint;
            p.black_reference_points = 12;
            p.white_reference_points = 12;
            p.komi_delta = 0.0;
            p.black_occupy_delta_black = 1;
            p.white_occupy_delta_black = -1;
            out.push_back(std::move(p));
        }
    }
    return out;
}

std::vector<NeutralSenteDamePlacement> GenerateCompactEdgeDamePlacements() {
    // 25-cell 3x11 edge-flush symmetric neutral dame (12 vs 12 + 1 dame at (0, 5)).
    // 4 edges x 9 anchors = 36 candidates.
    auto map_edge_pt = [](uint8_t edge, uint8_t anchor, uint8_t dr, uint8_t dc) noexcept -> Coord {
        switch (edge) {
            case 0: // top edge
                return Coord{dr, static_cast<uint8_t>(anchor + dc)};
            case 1: // bottom edge
                return Coord{static_cast<uint8_t>(18U - dr), static_cast<uint8_t>(anchor + dc)};
            case 2: // left edge
                return Coord{static_cast<uint8_t>(anchor + dc), dr};
            case 3: // right edge
            default:
                return Coord{static_cast<uint8_t>(anchor + dc), static_cast<uint8_t>(18U - dr)};
        }
    };

    std::vector<NeutralSenteDamePlacement> out;
    out.reserve(36U);
    for (uint8_t edge = 0; edge < 4U; ++edge) {
        for (uint8_t anchor = 0; anchor + 11U <= kDefaultBoardSize; ++anchor) {
            NeutralSenteDamePlacement p;
            p.enabled = true;
            p.dame_coord = map_edge_pt(edge, anchor, 0U, 5U);
            p.footprint.set(*p.dame_coord);
            for (uint8_t dr = 0; dr <= 1U; ++dr) {
                for (uint8_t dc = 0; dc <= 4U; ++dc) {
                    const Coord pt = map_edge_pt(edge, anchor, dr, dc);
                    p.footprint.set(pt);
                    if (!(dr == 0U && (dc == 1U || dc == 3U))) {
                        p.black_stones.set(pt);
                    }
                }
            }
            p.footprint.set(map_edge_pt(edge, anchor, 1U, 5U));
            p.black_stones.set(map_edge_pt(edge, anchor, 1U, 5U));
            p.footprint.set(map_edge_pt(edge, anchor, 2U, 4U));
            p.black_stones.set(map_edge_pt(edge, anchor, 2U, 4U));

            for (uint8_t dr = 0; dr <= 1U; ++dr) {
                for (uint8_t dc = 6U; dc <= 10U; ++dc) {
                    const Coord pt = map_edge_pt(edge, anchor, dr, dc);
                    p.footprint.set(pt);
                    if (!(dr == 0U && (dc == 7U || dc == 9U))) {
                        p.white_stones.set(pt);
                    }
                }
            }
            p.footprint.set(map_edge_pt(edge, anchor, 2U, 5U));
            p.white_stones.set(map_edge_pt(edge, anchor, 2U, 5U));
            p.footprint.set(map_edge_pt(edge, anchor, 2U, 6U));
            p.white_stones.set(map_edge_pt(edge, anchor, 2U, 6U));

            p.guard_zone = OrthogonalNeighbors(p.footprint) & ~p.footprint;
            p.black_reference_points = 12;
            p.white_reference_points = 12;
            p.komi_delta = 0.0;
            p.black_occupy_delta_black = 1;
            p.white_occupy_delta_black = -1;
            out.push_back(std::move(p));
        }
    }
    return out;
}

std::vector<NeutralSenteDamePlacement> GenerateInterior6x5DamePlacements() {
    // 29-cell (6x5 minus (5, 0)) edge-independent interior symmetric neutral dame
    // (14 vs 14 + 1 dame at (2, 2)), plus 5x6 transposed orientation.
    std::vector<NeutralSenteDamePlacement> out;
    for (const bool transposed : {false, true}) {
        const uint8_t h = transposed ? 5U : 6U;
        const uint8_t w = transposed ? 6U : 5U;
        for (uint8_t top = 0; top + h <= kDefaultBoardSize; ++top) {
            for (uint8_t left = 0; left + w <= kDefaultBoardSize; ++left) {
                auto mp = [&](uint8_t dr, uint8_t dc) noexcept -> Coord {
                    return transposed
                        ? Coord{static_cast<uint8_t>(top + dc), static_cast<uint8_t>(left + dr)}
                        : Coord{static_cast<uint8_t>(top + dr), static_cast<uint8_t>(left + dc)};
                };
                NeutralSenteDamePlacement p;
                p.enabled = true;
                p.dame_coord = mp(2U, 2U);
                for (uint8_t dr = 0; dr < 6U; ++dr) {
                    for (uint8_t dc = 0; dc < 5U; ++dc) {
                        if (dr == 5U && dc == 0U) {
                            continue; // Keep non-dame cells at 28 (14 vs 14 exact tie)
                        }
                        const Coord pt = mp(dr, dc);
                        p.footprint.set(pt);
                        if (dr == 2U && dc == 2U) {
                            continue;
                        }
                        if (dr <= 2U) {
                            if (!(dr == 1U && (dc == 1U || dc == 3U))) {
                                p.black_stones.set(pt);
                            }
                        } else {
                            if (!(dr == 4U && (dc == 1U || dc == 3U))) {
                                p.white_stones.set(pt);
                            }
                        }
                    }
                }
                p.guard_zone = OrthogonalNeighbors(p.footprint) & ~p.footprint;
                p.black_reference_points = 14;
                p.white_reference_points = 14;
                p.komi_delta = 0.0;
                p.black_occupy_delta_black = 1;
                p.white_occupy_delta_black = -1;
                out.push_back(std::move(p));
            }
        }
    }
    return out;
}

std::pair<int32_t, int32_t> ScoreAreaInsideFootprint(
    const BoardState& board,
    const BitMask361& footprint) noexcept {
    const BitMask361 b = SanitizeMask(board.black_stones) & footprint;
    const BitMask361 w = SanitizeMask(board.white_stones) & footprint;
    const BitMask361 empty = footprint & ~(b | w);

    int32_t black_area = static_cast<int32_t>(b.count());
    int32_t white_area = static_cast<int32_t>(w.count());

    BitMask361 rem = empty;
    while (!rem.empty()) {
        const uint16_t anchor = FirstPointIndex(rem);
        const BitMask361 comp = FloodFillComponent(SinglePointMask(anchor), empty);
        rem = rem & ~comp;
        const BitMask361 nbr = OrthogonalNeighbors(comp) & footprint;
        const bool touches_b = !(nbr & b).empty();
        const bool touches_w = !(nbr & w).empty();
        if (touches_b && !touches_w) {
            black_area += static_cast<int32_t>(comp.count());
        } else if (touches_w && !touches_b) {
            white_area += static_cast<int32_t>(comp.count());
        }
    }
    return {black_area, white_area};
}

struct EdgeSpanInfo {
    int32_t edge_touches = 0;
    int32_t max_side = 19;
    int32_t edge_mid_offset = 0;
};

EdgeSpanInfo MeasurePlacementSpan(const BitMask361& fp) noexcept {
    int r_min = 19;
    int r_max = -1;
    int c_min = 19;
    int c_max = -1;
    ForEachPoint(fp, [&](uint16_t idx) {
        const int r = static_cast<int>(idx / kDefaultBoardSize);
        const int c = static_cast<int>(idx % kDefaultBoardSize);
        r_min = std::min(r_min, r);
        r_max = std::max(r_max, r);
        c_min = std::min(c_min, c);
        c_max = std::max(c_max, c);
    });
    const bool touch_r = (r_min == 0 || r_max == 18);
    const bool touch_c = (c_min == 0 || c_max == 18);
    const int32_t touches = (touch_r ? 1 : 0) + (touch_c ? 1 : 0);
    const int32_t h = (r_max >= r_min) ? (r_max - r_min + 1) : 19;
    const int32_t w = (c_max >= c_min) ? (c_max - c_min + 1) : 19;
    int32_t mid_offset = 0;
    if (touches == 1) {
        if (touch_r) {
            mid_offset = std::abs((c_min + c_max) - 18);
        } else {
            mid_offset = std::abs((r_min + r_max) - 18);
        }
    }
    return EdgeSpanInfo{touches, std::max(h, w), mid_offset};
}

struct RankedDameCandidate {
    NeutralSenteDamePlacement placement;
    int32_t min_dist_to_forbidden = 0;
    int32_t edge_touches = 0;
    int32_t max_side = 19;
    int32_t edge_mid_offset = 0;
};

std::vector<RankedDameCandidate> CollectValidDameCandidates(
    const BoardState& base_board,
    const BitMask361& forbidden_mask) {
    const BitMask361 existing_stones =
        SanitizeMask(base_board.black_stones) | SanitizeMask(base_board.white_stones);
    const BitMask361 occupied_or_forbidden = existing_stones | SanitizeMask(forbidden_mask);

    std::vector<RankedDameCandidate> all;
    auto push_if_valid = [&](NeutralSenteDamePlacement&& p) {
        if (!(p.footprint & occupied_or_forbidden).empty()) {
            return;
        }
        if (!(p.guard_zone & occupied_or_forbidden).empty()) {
            return;
        }
        const int32_t dist = ComputeMinManhattanDist(p.footprint, occupied_or_forbidden);
        const EdgeSpanInfo span = MeasurePlacementSpan(p.footprint);
        all.push_back(RankedDameCandidate{
            .placement = std::move(p),
            .min_dist_to_forbidden = dist,
            .edge_touches = span.edge_touches,
            .max_side = span.max_side,
            .edge_mid_offset = span.edge_mid_offset,
        });
    };

    // Collect compact 25-cell corner L, 25-cell 3x11 edge, and 29-cell 6x5/5x6 interior placements,
    // plus standard 7x5 / 5x7, 3x11 / 11x3, and 9x4 / 4x9 edge placements.
    for (NeutralSenteDamePlacement& cp : GenerateCornerLDamePlacements()) {
        push_if_valid(std::move(cp));
    }
    for (NeutralSenteDamePlacement& ep_compact : GenerateCompactEdgeDamePlacements()) {
        push_if_valid(std::move(ep_compact));
    }
    for (NeutralSenteDamePlacement& ip_compact : GenerateInterior6x5DamePlacements()) {
        push_if_valid(std::move(ip_compact));
    }
    const std::vector<DameShapeSpec> raw_shapes = BuildDameShapeSpecs();
    const std::array<std::size_t, 4> shape_order = {{2U, 3U, 0U, 1U}};
    for (const std::size_t s_idx : shape_order) {
        const DameShapeSpec& spec = raw_shapes[s_idx];
        for (uint8_t top = 0; top + spec.height <= kDefaultBoardSize; ++top) {
            for (uint8_t left = 0; left + spec.width <= kDefaultBoardSize; ++left) {
                push_if_valid(MakeRectPlacement(
                    top, left, spec.height, spec.width,
                    spec.black_rel, spec.white_rel,
                    spec.dame_dr, spec.dame_dc, spec.ref_points_each));
            }
        }
    }
    for (NeutralSenteDamePlacement& ep : GenerateEdgeDamePlacements()) {
        push_if_valid(std::move(ep));
    }
    return all;
}

} // namespace

Expected<NeutralSenteDamePlacement, FramingError> BuildNeutralSenteDame(
    const BoardState& base_board,
    const BitMask361& forbidden_mask,
    bool enabled) {
    if (!enabled) {
        return NeutralSenteDamePlacement{};
    }
    if (!ValidateBoardState(base_board).has_value() || HasOutOfRangeBits(forbidden_mask)) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    std::vector<RankedDameCandidate> candidates =
        CollectValidDameCandidates(base_board, forbidden_mask);
    std::optional<SenteDameCandidate> best;
    for (RankedDameCandidate& c : candidates) {
        if (!best.has_value() || c.min_dist_to_forbidden > best->min_dist_to_forbidden) {
            best = SenteDameCandidate{
                .placement = std::move(c.placement),
                .min_dist_to_forbidden = c.min_dist_to_forbidden,
            };
        }
    }

    if (best.has_value()) {
        return std::move(best->placement);
    }
    return tl::unexpected(FramingError::kFrameInvariantFailed);
}

std::vector<NeutralSenteDamePlacement> EnumerateNeutralSenteDameCandidates(
    const BoardState& base_board,
    const BitMask361& forbidden_mask,
    std::size_t max_candidates) {
    std::vector<NeutralSenteDamePlacement> out;
    if (max_candidates == 0U ||
        !ValidateBoardState(base_board).has_value() ||
        HasOutOfRangeBits(forbidden_mask)) {
        return out;
    }

    std::vector<RankedDameCandidate> ranked =
        CollectValidDameCandidates(base_board, forbidden_mask);

    std::stable_sort(ranked.begin(), ranked.end(), [](const RankedDameCandidate& a, const RankedDameCandidate& b) {
        if (a.placement.footprint.count() != b.placement.footprint.count()) {
            return a.placement.footprint.count() < b.placement.footprint.count();
        }
        if (a.edge_touches != b.edge_touches) {
            return a.edge_touches > b.edge_touches;
        }
        if (a.max_side != b.max_side) {
            return a.max_side < b.max_side;
        }
        if (a.edge_mid_offset != b.edge_mid_offset) {
            return a.edge_mid_offset < b.edge_mid_offset;
        }
        if (a.min_dist_to_forbidden != b.min_dist_to_forbidden) {
            return a.min_dist_to_forbidden > b.min_dist_to_forbidden;
        }
        return MoveOrPass::from_coord(*a.placement.dame_coord).index <
               MoveOrPass::from_coord(*b.placement.dame_coord).index;
    });

    const std::size_t limit = std::min(max_candidates, ranked.size());
    out.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        out.push_back(std::move(ranked[i].placement));
    }
    return out;
}

void ApplyNeutralSenteDameToAllowMoves(
    const NeutralSenteDamePlacement& placement,
    BitMask361& allow_moves_black,
    BitMask361& allow_moves_white) noexcept {
    if (!placement.enabled || !placement.dame_coord.has_value()) {
        return;
    }
    allow_moves_black.set(*placement.dame_coord);
    allow_moves_white.set(*placement.dame_coord);
}

Expected<void, FramingError> VerifyNeutralSenteDame(
    const BoardState& board_with_dame,
    const NeutralSenteDamePlacement& placement,
    const BitMask361& allow_moves_black,
    const BitMask361& allow_moves_white) {
    if (!placement.enabled) {
        if (placement.dame_coord.has_value() ||
            !placement.footprint.empty() ||
            !placement.guard_zone.empty() ||
            !placement.black_stones.empty() ||
            !placement.white_stones.empty() ||
            placement.black_reference_points != 0 ||
            placement.white_reference_points != 0 ||
            placement.komi_delta != 0.0 ||
            placement.black_occupy_delta_black != 0 ||
            placement.white_occupy_delta_black != 0) {
            return tl::unexpected(FramingError::kFrameInvariantFailed);
        }
        return {};
    }

    if (!ValidateBoardState(board_with_dame).has_value() ||
        !placement.dame_coord.has_value() ||
        !placement.dame_coord->is_valid() ||
        HasOutOfRangeBits(placement.footprint) ||
        HasOutOfRangeBits(placement.black_stones) ||
        HasOutOfRangeBits(placement.white_stones) ||
        placement.footprint.empty() ||
        !placement.footprint.test(*placement.dame_coord) ||
        !(placement.black_stones & placement.white_stones).empty() ||
        !((placement.black_stones | placement.white_stones) & ~placement.footprint).empty() ||
        placement.black_stones.empty() ||
        placement.white_stones.empty()) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    // Verify allowMoves wiring: BOTH sides must be allowed to play at dame_coord, and nowhere else in footprint.
    const BitMask361 dame_mask = SinglePointMask(*placement.dame_coord);
    if ((SanitizeMask(allow_moves_black) & placement.footprint) != dame_mask ||
        (SanitizeMask(allow_moves_white) & placement.footprint) != dame_mask) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    const BitMask361 all_board_b = SanitizeMask(board_with_dame.black_stones);
    const BitMask361 all_board_w = SanitizeMask(board_with_dame.white_stones);
    if ((all_board_b & placement.footprint) != placement.black_stones ||
        (all_board_w & placement.footprint) != placement.white_stones) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    // Check isolation from exterior stones
    const BitMask361 outside_stones = (all_board_b | all_board_w) & ~placement.footprint;
    const BitMask361 guard = OrthogonalNeighbors(placement.footprint) & ~placement.footprint;
    if (!(guard & outside_stones).empty()) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    // Build isolated board inside footprint and verify both protector groups are Benson pass-alive.
    BoardState isolated;
    isolated.black_stones = placement.black_stones;
    isolated.white_stones = placement.white_stones;
    SyncPositionHash(isolated);
    if (!ValidateBoardState(isolated).has_value()) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    const auto black_benson = ComputeBensonPassAlive(isolated, Color::kBlack);
    const auto white_benson = ComputeBensonPassAlive(isolated, Color::kWhite);
    if (!black_benson || !white_benson ||
        !black_benson->are_all_stones_alive(placement.black_stones) ||
        !white_benson->are_all_stones_alive(placement.white_stones)) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    // Verify neutral point adjacency to both protectors and empty status
    if (all_board_b.test(*placement.dame_coord) || all_board_w.test(*placement.dame_coord)) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }
    const BitMask361 dame_nbrs = OrthogonalNeighbors(dame_mask);
    if ((dame_nbrs & placement.black_stones).empty() ||
        (dame_nbrs & placement.white_stones).empty()) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    // Verify neutral baseline scoring (delta == 0) and symmetric +1 / -1 occupy swings
    const auto [base_b_pts, base_w_pts] = ScoreAreaInsideFootprint(isolated, placement.footprint);
    if (base_b_pts != placement.black_reference_points ||
        base_w_pts != placement.white_reference_points ||
        base_b_pts != base_w_pts ||
        placement.komi_delta != 0.0) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    const MoveOrPass dame_move = MoveOrPass::from_coord(*placement.dame_coord);
    const auto black_play = PlayMoveWithInfo(isolated, Color::kBlack, dame_move);
    const auto white_play = PlayMoveWithInfo(isolated, Color::kWhite, dame_move);
    if (!black_play || !white_play ||
        !black_play->captured_stones.empty() || !white_play->captured_stones.empty()) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    const auto [b_after_b, w_after_b] = ScoreAreaInsideFootprint(black_play->next_state, placement.footprint);
    const auto [b_after_w, w_after_w] = ScoreAreaInsideFootprint(white_play->next_state, placement.footprint);
    const int32_t b_delta_black = (b_after_b - w_after_b) - (base_b_pts - base_w_pts);
    const int32_t w_delta_black = (b_after_w - w_after_w) - (base_b_pts - base_w_pts);
    if (b_delta_black != 1 || w_delta_black != -1 ||
        placement.black_occupy_delta_black != 1 || placement.white_occupy_delta_black != -1) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    return {};
}

} // namespace tsumego::v1
