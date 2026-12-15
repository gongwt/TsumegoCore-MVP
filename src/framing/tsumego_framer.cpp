#include "framing/tsumego_framer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

struct BoundingBox {
    uint8_t min_row = kDefaultBoardSize;
    uint8_t max_row = 0;
    uint8_t min_col = kDefaultBoardSize;
    uint8_t max_col = 0;
    bool valid = false;
};

BoundingBox ComputeMaskBBox(const BitMask361& mask) noexcept {
    BoundingBox box;
    ForEachPoint(mask, [&](uint16_t idx) {
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        box.min_row = std::min(box.min_row, r);
        box.max_row = std::max(box.max_row, r);
        box.min_col = std::min(box.min_col, c);
        box.max_col = std::max(box.max_col, c);
        box.valid = true;
    });
    return box;
}

BitMask361 RectMask(uint8_t r0, uint8_t c0, uint8_t r1, uint8_t c1) noexcept {
    BitMask361 mask;
    if (r0 > r1 || c0 > c1 || r1 >= kDefaultBoardSize || c1 >= kDefaultBoardSize) {
        return mask;
    }
    for (uint8_t r = r0; r <= r1; ++r) {
        for (uint8_t c = c0; c <= c1; ++c) {
            mask.set(Coord{r, c});
        }
    }
    return mask;
}

bool ContainsBox(const BoundingBox& box, Coord c) noexcept {
    return box.valid &&
           c.row >= box.min_row && c.row <= box.max_row &&
           c.col >= box.min_col && c.col <= box.max_col;
}

bool AllPointsInBox(const BitMask361& mask, const BoundingBox& box) noexcept {
    if (mask.empty()) {
        return true;
    }
    if (!box.valid) {
        return false;
    }
    bool ok = true;
    ForEachPoint(mask, [&](uint16_t idx) {
        if (!ok) {
            return;
        }
        const Coord c = MoveOrPass{idx}.to_coord();
        if (!ContainsBox(box, c)) {
            ok = false;
        }
    });
    return ok;
}

double NormalizeSignedZero(double v) noexcept {
    return (v == 0.0) ? 0.0 : v;
}

std::string ProbeVariantId(ProbeVariant variant) {
    switch (variant) {
        case ProbeVariant::kStrict:  return "strict";
        case ProbeVariant::kLenient: return "lenient";
        case ProbeVariant::kEqual:   return "equal";
    }
    return "unknown";
}

bool ExpectedKoThreatCounts(
    ProbeVariant variant,
    Color defender_color,
    uint32_t& out_black_threats,
    uint32_t& out_white_threats) noexcept {
    const bool def_is_black = (defender_color == Color::kBlack);
    switch (variant) {
        case ProbeVariant::kStrict:
            out_black_threats = def_is_black ? 0U : 3U;
            out_white_threats = def_is_black ? 3U : 0U;
            return true;
        case ProbeVariant::kLenient:
            out_black_threats = def_is_black ? 3U : 0U;
            out_white_threats = def_is_black ? 0U : 3U;
            return true;
        case ProbeVariant::kEqual:
            out_black_threats = 2U;
            out_white_threats = 2U;
            return true;
    }
    return false;
}

bool PreMovesEqual(const std::vector<ColoredMove>& a, const std::vector<ColoredMove>& b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].color != b[i].color || a[i].move.index != b[i].move.index) {
            return false;
        }
    }
    return true;
}

FramingFailure MakeFailure(
    FramingError err,
    std::string detail,
    HistoryAssumption assumption = HistoryAssumption::kFreshSetup,
    std::optional<ProbeVariant> probe = std::nullopt,
    std::optional<Coord> coord = std::nullopt) {
    FramingFailure f;
    f.error = err;
    f.stop_reason = StopReason::kFramingUnsupported;
    f.history_assumption = assumption;
    f.failing_probe = probe;
    f.offending_coord = coord;
    f.detail = std::move(detail);
    return f;
}

bool IsStrictIntegerJson(const nlohmann::json& j) noexcept {
    return (j.is_number_integer() || j.is_number_unsigned()) && !j.is_boolean();
}

bool IsStrictNumberJson(const nlohmann::json& j) noexcept {
    return j.is_number() && !j.is_boolean();
}

// Verifies that every stone chain in `orig_topo` keeps identical stones, liberties, and opponent contacts.
bool OriginalChainsTopologyUnchanged(
    const BoardTopology& orig_topo,
    const BoardState& framed_board) {
    const BitMask361 orig_b = SanitizeMask(orig_topo.board.black_stones);
    const BitMask361 orig_w = SanitizeMask(orig_topo.board.white_stones);
    const BitMask361 framed_b = SanitizeMask(framed_board.black_stones);
    const BitMask361 framed_w = SanitizeMask(framed_board.white_stones);
    const BitMask361 framed_all = framed_b | framed_w;
    const BitMask361 framed_empty = kAllBoardPointsMask & ~framed_all;

    if ((framed_b & orig_b) != orig_b || (framed_w & orig_w) != orig_w) {
        return false;
    }

    for (const ChainTopology& ch : orig_topo.chains) {
        const BitMask361 own_framed = (ch.color == Color::kBlack) ? framed_b : framed_w;
        const BitMask361 opp_framed = (ch.color == Color::kBlack) ? framed_w : framed_b;
        const BitMask361 reached = FloodFillComponent(
            SinglePointMask(ch.anchor_index), own_framed);
        if (reached != ch.stones) {
            return false;
        }
        const BitMask361 nbr = OrthogonalNeighbors(ch.stones);
        const BitMask361 libs = nbr & framed_empty;
        const BitMask361 adj_opp = nbr & opp_framed;
        if (libs != ch.liberties ||
            libs.count() != ch.liberty_count ||
            adj_opp != ch.adjacent_opponent_stones) {
            return false;
        }
    }
    return true;
}

// Identifies active unsettled target stones and directly bordering unsettled opponent chains.
BitMask361 CollectActiveTargetStones(
    const BoardTopology& topology,
    const ResolvedTarget& target) {
    const auto benson_def = ComputeBensonPassAlive(topology.board, target.defender_color);
    const BitMask361 seed =
        SanitizeMask(target.original_target_stones) | SanitizeMask(target.target_zone);

    BitMask361 active;
    for (const ChainTopology& ch : topology.chains) {
        if (ch.color != target.defender_color) {
            continue;
        }
        if ((ch.stones & seed).empty()) {
            continue;
        }
        if (benson_def.has_value() && benson_def->are_all_stones_alive(ch.stones)) {
            continue;
        }
        active = active | ch.stones;
    }
    if (active.empty()) {
        for (const ChainTopology& ch : topology.chains) {
            if (ch.color == target.defender_color && !(ch.stones & seed).empty()) {
                active = active | ch.stones;
            }
        }
    }
    return active;
}

BitMask361 CollectBorderingWeakOpponentChains(
    const BoardTopology& topology,
    const BitMask361& active_target_stones,
    Color opponent_color) {
    BitMask361 weak;
    if (active_target_stones.empty()) {
        return weak;
    }
    const BitMask361 opp_nbr = OrthogonalNeighbors(active_target_stones);
    for (const ChainTopology& ch : topology.chains) {
        if (ch.color != opponent_color || (ch.stones & opp_nbr).empty()) {
            continue;
        }
        if (ch.liberty_count <= 2U) {
            weak = weak | ch.stones;
        }
    }
    return weak;
}

// Checks whether a 1..2 liberty escaping chain can escape strictly outside `roi_box` under a bounded
// ladder / atari-escape search on the unframed board.
bool ChainCanEscapeOutsideRoiBox(
    const BoardState& board,
    const BitMask361& seed_chain_stones,
    Color escaping_color,
    const BoundingBox& roi_box) {
    if (seed_chain_stones.empty()) {
        return false;
    }
    const Color chasing_color = OppositeColor(escaping_color);

    auto run_ladder = [&](auto& self,
                          const BoardState& state,
                          const BitMask361& anchor_stones,
                          int depth) -> bool {
        const uint16_t anchor = FirstPointIndex(anchor_stones);
        if (anchor == kPassMoveIndex) {
            return false;
        }
        const BitMask361 own = SanitizeMask(
            (escaping_color == Color::kBlack) ? state.black_stones : state.white_stones);
        if (!own.test(anchor)) {
            return false; // Escaping chain captured
        }
        const BitMask361 chain = FloodFillComponent(SinglePointMask(anchor), own);
        if (!AllPointsInBox(chain, roi_box)) {
            return true;
        }
        const BitMask361 empty = kAllBoardPointsMask & EmptyPoints(state);
        const BitMask361 libs = OrthogonalNeighbors(chain) & empty;
        if (!AllPointsInBox(libs, roi_box)) {
            return true;
        }
        if (libs.count() >= 3U) {
            return false;
        }
        if (depth >= 12) {
            // Unresolved deep chase still running with >= 2 liberties signals non-contained ladder risk
            return libs.count() >= 2U;
        }

        // Escaping side extends along each liberty that increases/maintains liberties
        bool escaped = false;
        ForEachPoint(libs, [&](uint16_t lib_idx) {
            if (escaped) {
                return;
            }
            const auto after_esc = PlayMove(state, escaping_color, MoveOrPass{lib_idx});
            if (!after_esc) {
                return;
            }
            const BitMask361 esc_own = SanitizeMask(
                (escaping_color == Color::kBlack) ? after_esc->black_stones
                                                  : after_esc->white_stones);
            const BitMask361 esc_chain = FloodFillComponent(chain, esc_own);
            if (!AllPointsInBox(esc_chain, roi_box)) {
                escaped = true;
                return;
            }
            const BitMask361 esc_empty = kAllBoardPointsMask & EmptyPoints(*after_esc);
            const BitMask361 esc_libs = OrthogonalNeighbors(esc_chain) & esc_empty;
            if (!AllPointsInBox(esc_libs, roi_box)) {
                escaped = true;
                return;
            }
            if (esc_libs.count() == 0U || esc_libs.count() == 1U) {
                // Immediately captured or self-atari does not escape
                return;
            }
            if (esc_libs.count() >= 3U) {
                // Broke free (>= 3 liberties): check if connected open path reaches outside roi_box
                const BitMask361 open_reach = FloodFillComponent(esc_libs, esc_empty);
                if (!AllPointsInBox(open_reach, roi_box)) {
                    escaped = true;
                }
                return;
            }
            // esc_libs.count() == 2U -> chasing side must have at least one atari move keeping it trapped
            bool chaser_can_contain = false;
            ForEachPoint(esc_libs, [&](uint16_t chase_idx) {
                if (chaser_can_contain) {
                    return;
                }
                const auto after_chase = PlayMove(*after_esc, chasing_color, MoveOrPass{chase_idx});
                if (!after_chase) {
                    return;
                }
                if (!self(self, *after_chase, esc_chain, depth + 1)) {
                    chaser_can_contain = true;
                }
            });
            if (!chaser_can_contain) {
                escaped = true;
            }
        });
        return escaped;
    };

    return run_ladder(run_ladder, board, seed_chain_stones, 0);
}

bool ChainOrOneStepOpenExtensionEscapes(
    const BoardState& board,
    const BitMask361& chain_stones,
    Color color,
    const BitMask361& open_libs,
    const BoundingBox& box) {
    if (ChainCanEscapeOutsideRoiBox(board, chain_stones, color, box)) {
        return true;
    }
    bool one_step_escape = false;
    ForEachPoint(open_libs, [&](uint16_t lib_idx) {
        if (one_step_escape) {
            return;
        }
        const auto next = PlayMove(board, color, MoveOrPass{lib_idx});
        if (!next) {
            return;
        }
        const BitMask361 own_after = SanitizeMask(
            (color == Color::kBlack) ? next->black_stones : next->white_stones);
        const BitMask361 ch_after = FloodFillComponent(chain_stones, own_after);
        const BitMask361 empty_after = kAllBoardPointsMask & EmptyPoints(*next);
        const BitMask361 libs_after = OrthogonalNeighbors(ch_after) & empty_after;
        if (!AllPointsInBox(ch_after, box) || !AllPointsInBox(libs_after, box)) {
            one_step_escape = true;
            return;
        }
        if (libs_after.count() >= 3U) {
            const BitMask361 reach = FloodFillComponent(libs_after, empty_after);
            if (!AllPointsInBox(reach, box)) {
                one_step_escape = true;
            }
        }
    });
    return one_step_escape;
}

bool CheckBoxContainsAllDependencies(
    const BoardTopology& topology,
    const ResolvedTarget& target,
    const BitMask361& active_target_stones,
    const BitMask361& weak_opponent_stones,
    const BoundingBox& box) {
    const BitMask361 empty = kAllBoardPointsMask & EmptyPoints(topology.board);
    const BitMask361 active_libs = OrthogonalNeighbors(active_target_stones) & empty;
    const BitMask361 weak_opp_libs = OrthogonalNeighbors(weak_opponent_stones) & empty;

    if (!AllPointsInBox(target.target_zone, box) ||
        !AllPointsInBox(target.original_target_stones, box) ||
        !AllPointsInBox(active_target_stones, box) ||
        !AllPointsInBox(active_libs, box) ||
        !AllPointsInBox(weak_opponent_stones, box) ||
        !AllPointsInBox(weak_opp_libs, box)) {
        return false;
    }

    // 1-step open-exterior escape check on active defender chains
    for (const ChainTopology& ch : topology.chains) {
        if (ch.color != target.defender_color || (ch.stones & active_target_stones).empty()) {
            continue;
        }
        const BitMask361 open_libs = ch.liberties & topology.open_exterior_empty;
        if (!open_libs.empty()) {
            if (ChainOrOneStepOpenExtensionEscapes(
                    topology.board, ch.stones, ch.color, open_libs, box)) {
                return false;
            }
        } else if (ch.liberty_count <= 2U) {
            if (ChainCanEscapeOutsideRoiBox(topology.board, ch.stones, ch.color, box)) {
                return false;
            }
        }
    }

    // Open-exterior containment check for empty target_zone intersections (e.g. kLiveInZone)
    const BitMask361 open_zone_empty =
        (SanitizeMask(target.target_zone) & empty) & topology.open_exterior_empty;
    if (!open_zone_empty.empty()) {
        bool zone_escape = false;
        ForEachPoint(open_zone_empty, [&](uint16_t pt_idx) {
            if (zone_escape) {
                return;
            }
            const auto placed = PlayMove(topology.board, target.defender_color, MoveOrPass{pt_idx});
            if (!placed) {
                return;
            }
            const BitMask361 own_after = SanitizeMask(
                (target.defender_color == Color::kBlack) ? placed->black_stones
                                                         : placed->white_stones);
            const BitMask361 ch_after = FloodFillComponent(SinglePointMask(pt_idx), own_after);
            const BitMask361 empty_after = kAllBoardPointsMask & EmptyPoints(*placed);
            const BitMask361 libs_after = OrthogonalNeighbors(ch_after) & empty_after;
            if (!AllPointsInBox(ch_after, box) || !AllPointsInBox(libs_after, box)) {
                zone_escape = true;
                return;
            }
            if (libs_after.count() >= 3U) {
                const BitMask361 reach = FloodFillComponent(libs_after, empty_after);
                if (!AllPointsInBox(reach, box)) {
                    zone_escape = true;
                }
                return;
            }
            if (ChainOrOneStepOpenExtensionEscapes(
                    *placed,
                    ch_after,
                    target.defender_color,
                    libs_after & topology.open_exterior_empty,
                    box)) {
                zone_escape = true;
            }
        });
        if (zone_escape) {
            return false;
        }
    }

    // Ladder check on directly bordering weak attacker chains (`liberty_count <= 2`)
    for (const ChainTopology& ch : topology.chains) {
        if (ch.color != target.attacker_color || (ch.stones & weak_opponent_stones).empty()) {
            continue;
        }
        if (ChainCanEscapeOutsideRoiBox(topology.board, ch.stones, ch.color, box)) {
            return false;
        }
    }

    return true;
}

struct WallCandidate {
    BitMask361 footprint;
    BitMask361 stones;
    bool full_enclosure = false;
    std::string label;
};

// Adds a 3x5 (or 5x3 when transposed) 2-eye Benson-alive rectangular lobe at `(top, left)`
// into `fp` and `stones`. Eyes sit at (1, 1) and (1, 3) in canonical 3x5 frame.
void AddTwoEyeLobe(
    uint8_t top,
    uint8_t left,
    bool transposed,
    BitMask361& fp,
    BitMask361& stones) noexcept {
    const uint8_t h = transposed ? 5U : 3U;
    const uint8_t w = transposed ? 3U : 5U;
    for (uint8_t dr = 0; dr < h; ++dr) {
        for (uint8_t dc = 0; dc < w; ++dc) {
            const Coord pt{static_cast<uint8_t>(top + dr), static_cast<uint8_t>(left + dc)};
            fp.set(pt);
            const bool is_eye = transposed
                ? (dc == 1U && (dr == 1U || dr == 3U))
                : (dr == 1U && (dc == 1U || dc == 3U));
            if (!is_eye) {
                stones.set(pt);
            }
        }
    }
}

// Reflects a rectangle across center `(9, 9)` symmetrically by corner index `0..3`:
// 0=top-left, 1=top-right, 2=bottom-left, 3=bottom-right.
Coord TransformCornerCoord(uint8_t corner_id, uint8_t r, uint8_t c) noexcept {
    switch (corner_id) {
        case 0:  return Coord{r, c};
        case 1:  return Coord{r, static_cast<uint8_t>(18U - c)};
        case 2:  return Coord{static_cast<uint8_t>(18U - r), c};
        case 3:
        default: return Coord{static_cast<uint8_t>(18U - r), static_cast<uint8_t>(18U - c)};
    }
}

// Builds deterministic, color-agnostic candidate Iron Walls tailored to the ROI geometry.
std::vector<WallCandidate> GenerateWallCandidates(
    const DynamicRoiResult& roi,
    const BoardState& original_board) {
    const BitMask361 orig_all =
        SanitizeMask(original_board.black_stones) | SanitizeMask(original_board.white_stones);
    const BitMask361 roi_mask = roi.roi_mask;
    const BitMask361 wall_forbidden = roi_mask | orig_all | OrthogonalNeighbors(orig_all);

    std::vector<WallCandidate> out;

    auto push_if_disjoint = [&](BitMask361 fp, BitMask361 stones, bool full_enclosure, std::string lbl) {
        if (stones.empty() || !(stones & wall_forbidden).empty() || !(fp & roi_mask).empty()) {
            return;
        }
        // Avoid identical duplicate stone placements
        for (const WallCandidate& prev : out) {
            if (prev.stones == stones && prev.footprint == fp) {
                return;
            }
        }
        out.push_back(WallCandidate{fp, stones, full_enclosure, std::move(lbl)});
    };

    const bool touches_top = (roi.min_row == 0);
    const bool touches_bottom = (roi.max_row == kDefaultBoardSize - 1U);
    const bool touches_left = (roi.min_col == 0);
    const bool touches_right = (roi.max_col == kDefaultBoardSize - 1U);

    // 1. Corner ROI (touches exactly one vertical edge and one horizontal edge)
    if ((touches_top || touches_bottom) && (touches_left || touches_right) &&
        !(touches_top && touches_bottom) && !(touches_left && touches_right)) {
        const uint8_t corner_id = static_cast<uint8_t>(
            (touches_bottom ? 2U : 0U) | (touches_right ? 1U : 0U));
        const uint8_t local_r1 = touches_top
            ? roi.max_row
            : static_cast<uint8_t>(18U - roi.min_row);
        const uint8_t local_c1 = touches_left
            ? roi.max_col
            : static_cast<uint8_t>(18U - roi.min_col);

        for (uint8_t wr = static_cast<uint8_t>(local_r1 + 1U);
             wr <= static_cast<uint8_t>(local_r1 + 2U) && wr + 2U < kDefaultBoardSize;
             ++wr) {
            for (uint8_t wc = static_cast<uint8_t>(local_c1 + 1U);
                 wc <= static_cast<uint8_t>(local_c1 + 2U) && wc + 2U < kDefaultBoardSize;
                 ++wc) {
                auto add_corner_l = [&](int lobe_kind, const char* suffix) {
                    BitMask361 fp;
                    BitMask361 stones;
                    for (uint8_t c = 0; c <= wc; ++c) {
                        const Coord pt = TransformCornerCoord(corner_id, wr, c);
                        fp.set(pt);
                        stones.set(pt);
                    }
                    for (uint8_t r = 0; r <= wr; ++r) {
                        const Coord pt = TransformCornerCoord(corner_id, r, wc);
                        fp.set(pt);
                        stones.set(pt);
                    }
                    if (lobe_kind == 0 && wr + 2U < kDefaultBoardSize && wc >= 4U) {
                        // 3x5 lobe on horizontal arm flush with local col 0 (rows wr..wr+2, cols 0..4)
                        BitMask361 lfp, ls;
                        AddTwoEyeLobe(wr, 0U, false, lfp, ls);
                        ForEachPoint(lfp, [&](uint16_t idx) {
                            const Coord raw = MoveOrPass{idx}.to_coord();
                            const Coord mapped = TransformCornerCoord(corner_id, raw.row, raw.col);
                            fp.set(mapped);
                            if (ls.test(idx)) {
                                stones.set(mapped);
                            }
                        });
                    } else if (lobe_kind == 1 && wc + 2U < kDefaultBoardSize && wr >= 4U) {
                        // 5x3 lobe on vertical arm flush with local row 0 (rows 0..4, cols wc..wc+2)
                        BitMask361 lfp, ls;
                        AddTwoEyeLobe(0U, wc, true, lfp, ls);
                        ForEachPoint(lfp, [&](uint16_t idx) {
                            const Coord raw = MoveOrPass{idx}.to_coord();
                            const Coord mapped = TransformCornerCoord(corner_id, raw.row, raw.col);
                            fp.set(mapped);
                            if (ls.test(idx)) {
                                stones.set(mapped);
                            }
                        });
                    } else if (lobe_kind == 2 && wr + 2U < kDefaultBoardSize && wc + 4U < kDefaultBoardSize) {
                        // 3x5 lobe anchored at outer corner (wr..wr+2, wc..wc+4)
                        BitMask361 lfp, ls;
                        AddTwoEyeLobe(wr, wc, false, lfp, ls);
                        ForEachPoint(lfp, [&](uint16_t idx) {
                            const Coord raw = MoveOrPass{idx}.to_coord();
                            const Coord mapped = TransformCornerCoord(corner_id, raw.row, raw.col);
                            fp.set(mapped);
                            if (ls.test(idx)) {
                                stones.set(mapped);
                            }
                        });
                    } else {
                        return;
                    }
                    push_if_disjoint(fp, stones, true, std::string("corner_L_") + suffix);
                };

                add_corner_l(0, "horiz_lobe");
                add_corner_l(1, "vert_lobe");
                add_corner_l(2, "outer_corner_lobe");
            }
        }
    }

    // 2. General full box/U-wall enclosure around ROI (covers edge ROIs and interior ROIs)
    {
        const uint8_t box_r0 = touches_top ? 0U : (roi.min_row >= 1U ? static_cast<uint8_t>(roi.min_row - 1U) : 0U);
        const uint8_t box_r1 = touches_bottom ? 18U : (roi.max_row + 1U < kDefaultBoardSize ? static_cast<uint8_t>(roi.max_row + 1U) : 18U);
        const uint8_t box_c0 = touches_left ? 0U : (roi.min_col >= 1U ? static_cast<uint8_t>(roi.min_col - 1U) : 0U);
        const uint8_t box_c1 = touches_right ? 18U : (roi.max_col + 1U < kDefaultBoardSize ? static_cast<uint8_t>(roi.max_col + 1U) : 18U);

        for (uint8_t pad = 0U; pad <= 1U; ++pad) {
            const uint8_t r0 = touches_top ? 0U : (box_r0 >= pad ? static_cast<uint8_t>(box_r0 - pad) : 0U);
            const uint8_t r1 = touches_bottom ? 18U : (box_r1 + pad < kDefaultBoardSize ? static_cast<uint8_t>(box_r1 + pad) : 18U);
            const uint8_t c0 = touches_left ? 0U : (box_c0 >= pad ? static_cast<uint8_t>(box_c0 - pad) : 0U);
            const uint8_t c1 = touches_right ? 18U : (box_c1 + pad < kDefaultBoardSize ? static_cast<uint8_t>(box_c1 + pad) : 18U);

            BitMask361 wall_ring;
            if (!touches_top) {
                wall_ring = wall_ring | RectMask(r0, c0, r0, c1);
            }
            if (!touches_bottom) {
                wall_ring = wall_ring | RectMask(r1, c0, r1, c1);
            }
            if (!touches_left) {
                wall_ring = wall_ring | RectMask(r0, c0, r1, c0);
            }
            if (!touches_right) {
                wall_ring = wall_ring | RectMask(r0, c1, r1, c1);
            }

            // Attach a 3x5 / 5x3 eye lobe on whichever open side has room
            if (!touches_bottom && r1 + 2U < kDefaultBoardSize && c1 >= c0 + 4U) {
                BitMask361 fp = wall_ring;
                BitMask361 stones = wall_ring;
                const uint8_t lc = static_cast<uint8_t>(c0 + ((c1 - c0 + 1U - 5U) / 2U));
                AddTwoEyeLobe(r1, lc, false, fp, stones);
                push_if_disjoint(fp, stones, true, "enclosure_bottom_lobe");
            }
            if (!touches_top && r0 >= 2U && c1 >= c0 + 4U) {
                BitMask361 fp = wall_ring;
                BitMask361 stones = wall_ring;
                const uint8_t lc = static_cast<uint8_t>(c0 + ((c1 - c0 + 1U - 5U) / 2U));
                AddTwoEyeLobe(static_cast<uint8_t>(r0 - 2U), lc, false, fp, stones);
                push_if_disjoint(fp, stones, true, "enclosure_top_lobe");
            }
            if (!touches_right && c1 + 2U < kDefaultBoardSize && r1 >= r0 + 4U) {
                BitMask361 fp = wall_ring;
                BitMask361 stones = wall_ring;
                const uint8_t lr = static_cast<uint8_t>(r0 + ((r1 - r0 + 1U - 5U) / 2U));
                AddTwoEyeLobe(lr, c1, true, fp, stones);
                push_if_disjoint(fp, stones, true, "enclosure_right_lobe");
            }
            if (!touches_left && c0 >= 2U && r1 >= r0 + 4U) {
                BitMask361 fp = wall_ring;
                BitMask361 stones = wall_ring;
                const uint8_t lr = static_cast<uint8_t>(r0 + ((r1 - r0 + 1U - 5U) / 2U));
                AddTwoEyeLobe(lr, static_cast<uint8_t>(c0 - 2U), true, fp, stones);
                push_if_disjoint(fp, stones, true, "enclosure_left_lobe");
            }
        }
    }

    // 3. Compact 2x5 edge-flush 2-eye Benson-alive iron wall bastions near ROI (10 cells, 8 stones,
    //    2 edge eyes) followed by compact 3x5/5x3 bastions (15 cells, 13 stones). Ordering the
    //    10-cell edge bastions first preserves interior packing room when full enclosures fail.
    const int32_t r_center = static_cast<int32_t>(roi.min_row + roi.max_row);
    const int32_t c_center = static_cast<int32_t>(roi.min_col + roi.max_col);
    struct RankedBastion {
        WallCandidate cand;
        int32_t dist_to_roi = 0;
        int32_t edge_touch = 0;
    };

    std::vector<RankedBastion> edge_bastions;
    for (uint8_t edge = 0; edge < 4U; ++edge) {
        for (uint8_t anchor = 0; anchor + 5U <= kDefaultBoardSize; ++anchor) {
            BitMask361 fp;
            BitMask361 stones;
            uint8_t r_min = 19U;
            uint8_t r_max = 0U;
            uint8_t c_min = 19U;
            uint8_t c_max = 0U;
            for (uint8_t dr = 0; dr < 2U; ++dr) {
                for (uint8_t dc = 0; dc < 5U; ++dc) {
                    Coord pt;
                    switch (edge) {
                        case 0:
                            pt = Coord{dr, static_cast<uint8_t>(anchor + dc)};
                            break;
                        case 1:
                            pt = Coord{static_cast<uint8_t>(18U - dr), static_cast<uint8_t>(anchor + dc)};
                            break;
                        case 2:
                            pt = Coord{static_cast<uint8_t>(anchor + dc), dr};
                            break;
                        case 3:
                        default:
                            pt = Coord{static_cast<uint8_t>(anchor + dc), static_cast<uint8_t>(18U - dr)};
                            break;
                    }
                    fp.set(pt);
                    if (!(dr == 0U && (dc == 1U || dc == 3U))) {
                        stones.set(pt);
                    }
                    r_min = std::min(r_min, pt.row);
                    r_max = std::max(r_max, pt.row);
                    c_min = std::min(c_min, pt.col);
                    c_max = std::max(c_max, pt.col);
                }
            }
            if (!(fp & roi_mask).empty() || !(stones & wall_forbidden).empty()) {
                continue;
            }
            const bool near_roi =
                !(OrthogonalNeighbors(fp) & roi_mask).empty() ||
                !(OrthogonalNeighbors(OrthogonalNeighbors(fp)) & roi_mask).empty();
            if (!near_roi) {
                continue;
            }
            const int32_t dist =
                std::abs(r_center - static_cast<int32_t>(r_min + r_max)) +
                std::abs(c_center - static_cast<int32_t>(c_min + c_max));
            const int32_t touches_corner =
                ((r_min == 0U || r_max == kDefaultBoardSize - 1U) ? 1 : 0) +
                ((c_min == 0U || c_max == kDefaultBoardSize - 1U) ? 1 : 0);
            edge_bastions.push_back(RankedBastion{
                WallCandidate{fp, stones, false, "edge_2x5_bastion"},
                dist,
                touches_corner,
            });
        }
    }
    std::stable_sort(edge_bastions.begin(), edge_bastions.end(), [](const RankedBastion& a, const RankedBastion& b) {
        if (a.dist_to_roi != b.dist_to_roi) {
            return a.dist_to_roi < b.dist_to_roi;
        }
        return a.edge_touch > b.edge_touch;
    });
    const std::size_t before_edge_bastions = out.size();
    for (RankedBastion& rb : edge_bastions) {
        push_if_disjoint(rb.cand.footprint, rb.cand.stones, false, rb.cand.label);
        if (out.size() - before_edge_bastions >= 16U) {
            break;
        }
    }

    // 4. Compact 3x5 / 5x3 Benson-alive 2-eye bastion blocks near open ROI sides.
    std::vector<RankedBastion> bastions;
    for (const bool transposed : {false, true}) {
        const uint8_t h = transposed ? 5U : 3U;
        const uint8_t w = transposed ? 3U : 5U;
        for (uint8_t r = 0; r + h <= kDefaultBoardSize; ++r) {
            for (uint8_t c = 0; c + w <= kDefaultBoardSize; ++c) {
                BitMask361 fp;
                BitMask361 stones;
                AddTwoEyeLobe(r, c, transposed, fp, stones);
                if (!(fp & roi_mask).empty() || !(stones & wall_forbidden).empty()) {
                    continue;
                }
                const int32_t b_r = static_cast<int32_t>(2 * r + h - 1);
                const int32_t b_c = static_cast<int32_t>(2 * c + w - 1);
                const int32_t dist = std::abs(r_center - b_r) + std::abs(c_center - b_c);
                const int32_t touches_edge =
                    ((r == 0U || r + h == kDefaultBoardSize) ? 1 : 0) +
                    ((c == 0U || c + w == kDefaultBoardSize) ? 1 : 0);
                // Prefer bastions right outside ROI (distance <= 2 Manhattan from ROI boundary)
                const bool near_roi = !(OrthogonalNeighbors(fp) & roi_mask).empty() ||
                                      !(OrthogonalNeighbors(OrthogonalNeighbors(fp)) & roi_mask).empty();
                if (!near_roi) {
                    continue;
                }
                bastions.push_back(RankedBastion{
                    WallCandidate{fp, stones, false, "compact_2eye_bastion"},
                    dist,
                    touches_edge,
                });
            }
        }
    }
    std::stable_sort(bastions.begin(), bastions.end(), [](const RankedBastion& a, const RankedBastion& b) {
        if (a.dist_to_roi != b.dist_to_roi) {
            return a.dist_to_roi < b.dist_to_roi;
        }
        return a.edge_touch > b.edge_touch;
    });
    const std::size_t before_bastions = out.size();
    for (RankedBastion& rb : bastions) {
        push_if_disjoint(rb.cand.footprint, rb.cand.stones, false, rb.cand.label);
        if (out.size() - before_bastions >= 16U) {
            break;
        }
    }

    return out;
}

// Places an optional compact 3x5 / 5x3 opposite-color balancing anchor in single-color exterior space
// so blank territory outside the ROI / wall / threat slots stays balanced instead of biasing komi.
void TryPlaceBalancingAnchor(
    FramedProbe& probe,
    Color defender_color,
    const BitMask361& roi_mask,
    const BitMask361& history_avoid_mask) {
    const BitMask361 fixed_all_fps =
        roi_mask | probe.iron_wall_footprint | probe.ko_bank.occupied_points;
    const BitMask361 exterior_empty =
        (kAllBoardPointsMask & EmptyPoints(probe.framed_board)) & ~fixed_all_fps;
    const BitMask361 framed_b = SanitizeMask(probe.framed_board.black_stones);
    const BitMask361 framed_w = SanitizeMask(probe.framed_board.white_stones);
    const BitMask361 existing_all = framed_b | framed_w;

    bool has_large_attacker_only_component = false;
    BitMask361 rem = exterior_empty;
    while (!rem.empty()) {
        const uint16_t a = FirstPointIndex(rem);
        const BitMask361 comp = FloodFillComponent(SinglePointMask(a), exterior_empty);
        rem = rem & ~comp;
        if (comp.count() < 24U) {
            continue;
        }
        const BitMask361 nbr = OrthogonalNeighbors(comp);
        const bool touches_b = !(nbr & framed_b).empty();
        const bool touches_w = !(nbr & framed_w).empty();
        if ((defender_color == Color::kWhite && touches_b && !touches_w) ||
            (defender_color == Color::kBlack && touches_w && !touches_b)) {
            has_large_attacker_only_component = true;
            break;
        }
    }
    if (!has_large_attacker_only_component) {
        return;
    }

    const BitMask361 anchor_forbidden =
        fixed_all_fps | existing_all | OrthogonalNeighbors(existing_all) | history_avoid_mask;

    for (const bool transposed : {false, true}) {
        const uint8_t h = transposed ? 5U : 3U;
        const uint8_t w = transposed ? 3U : 5U;
        for (uint8_t r = 0; r + h <= kDefaultBoardSize; ++r) {
            for (uint8_t c = 0; c + w <= kDefaultBoardSize; ++c) {
                BitMask361 afp;
                BitMask361 astones;
                AddTwoEyeLobe(r, c, transposed, afp, astones);
                if (!(afp & anchor_forbidden).empty()) {
                    continue;
                }
                if (!(OrthogonalNeighbors(afp) & existing_all).empty()) {
                    continue;
                }
                BoardState trial = probe.framed_board;
                if (defender_color == Color::kBlack) {
                    trial.black_stones = trial.black_stones | astones;
                } else {
                    trial.white_stones = trial.white_stones | astones;
                }
                SyncPositionHash(trial);
                if (!ValidateBoardState(trial).has_value()) {
                    continue;
                }
                const auto benson = ComputeBensonPassAlive(trial, defender_color);
                if (!benson || !benson->are_all_stones_alive(astones)) {
                    continue;
                }
                probe.background_anchor_footprint = afp;
                if (defender_color == Color::kBlack) {
                    probe.background_anchor_black_stones = astones;
                } else {
                    probe.background_anchor_white_stones = astones;
                }
                probe.framed_board = std::move(trial);
                return;
            }
        }
    }
}

// Computes exact non-ROI Chinese area `(A_B, A_W)` using verified settled slot reference scores,
// neutral sente dame reference points (0 diff), and flood-filled exterior non-ROI territory.
std::pair<int32_t, int32_t> ComputeNonRoiReferenceArea(
    const FramedProbe& probe,
    const BitMask361& roi_mask) {
    int32_t black_pts = probe.ko_bank.total_reference_black_points;
    int32_t white_pts = probe.ko_bank.total_reference_white_points;

    const BitMask361 covered_modules = roi_mask | probe.ko_bank.occupied_points;
    const BitMask361 exterior_mask = kAllBoardPointsMask & ~covered_modules;
    const BitMask361 b_ext = SanitizeMask(probe.framed_board.black_stones) & exterior_mask;
    const BitMask361 w_ext = SanitizeMask(probe.framed_board.white_stones) & exterior_mask;
    const BitMask361 empty_ext = exterior_mask & ~(b_ext | w_ext);

    black_pts += static_cast<int32_t>(b_ext.count());
    white_pts += static_cast<int32_t>(w_ext.count());

    // Any point bordering a ko threat slot's outer border sees the color of that slot's outer border,
    // which is identical in both the initial probe board and its verified response-settled board.
    const BitMask361 b_all = SanitizeMask(probe.framed_board.black_stones);
    const BitMask361 w_all = SanitizeMask(probe.framed_board.white_stones);

    BitMask361 rem = empty_ext;
    while (!rem.empty()) {
        const uint16_t anchor = FirstPointIndex(rem);
        const BitMask361 comp = FloodFillComponent(SinglePointMask(anchor), empty_ext);
        rem = rem & ~comp;
        const BitMask361 nbr = OrthogonalNeighbors(comp);
        const bool touches_b = !(nbr & b_all).empty();
        const bool touches_w = !(nbr & w_all).empty();
        if (touches_b && !touches_w) {
            black_pts += static_cast<int32_t>(comp.count());
        } else if (touches_w && !touches_b) {
            white_pts += static_cast<int32_t>(comp.count());
        }
    }
    return {black_pts, white_pts};
}

} // namespace

FramingConfig MakeFramingConfig(
    const SolverConfig& solver_cfg,
    uint32_t max_roi_area,
    double komi_alpha) {
    FramingConfig cfg;
    cfg.max_roi_area = max_roi_area;
    cfg.komi_alpha = komi_alpha;
    cfg.ko_swing_alpha = solver_cfg.ko_swing_alpha;
    cfg.closed_roi_margin = solver_cfg.closed_roi_margin;
    cfg.semi_open_roi_margin_min = solver_cfg.semi_open_roi_margin_min;
    cfg.semi_open_roi_margin_max = solver_cfg.semi_open_roi_margin_max;
    cfg.sente_dame_enabled = solver_cfg.enable_neutral_sente_dame_test;
    cfg.allow_until_depth = solver_cfg.allow_until_depth;
    cfg.komi_clamp_abs = kKomiClampAbs;
    return cfg;
}

Expected<void, FramingConfigError> ValidateFramingConfig(const FramingConfig& config) {
    if (config.max_roi_area < 4U || config.max_roi_area > kBoardIntersections) {
        return tl::unexpected(FramingConfigError{"max_roi_area must be in [4, 361]."});
    }
    if (!std::isfinite(config.komi_alpha) || config.komi_alpha < 0.0 || config.komi_alpha > 1.0) {
        return tl::unexpected(FramingConfigError{"komi_alpha must be finite in [0.0, 1.0]."});
    }
    if (!std::isfinite(config.ko_swing_alpha) || config.ko_swing_alpha < 1.0 ||
        config.ko_swing_alpha > 100.0) {
        return tl::unexpected(FramingConfigError{"ko_swing_alpha must be finite in [1.0, 100.0]."});
    }
    if (config.closed_roi_margin >= kDefaultBoardSize ||
        config.semi_open_roi_margin_min >= kDefaultBoardSize ||
        config.semi_open_roi_margin_max >= kDefaultBoardSize ||
        config.semi_open_roi_margin_min > config.semi_open_roi_margin_max) {
        return tl::unexpected(FramingConfigError{"ROI margin settings are invalid."});
    }
    if (config.allow_until_depth != kFixedAllowUntilDepth) {
        return tl::unexpected(FramingConfigError{"allow_until_depth must equal 1000000000."});
    }
    if (!std::isfinite(config.komi_clamp_abs) || config.komi_clamp_abs != kKomiClampAbs) {
        return tl::unexpected(FramingConfigError{"komi_clamp_abs must equal 400.0."});
    }
    if (!IsSupportedKoThreatTemplateSetVersion(config.ko_threat_template_set_version)) {
        return tl::unexpected(FramingConfigError{
            "Unsupported ko_threat_template_set_version '" +
            config.ko_threat_template_set_version +
            "'; currently only '" + std::string(kDefaultKoThreatTemplateSetVersion) +
            "' is supported."});
    }
    return {};
}

Expected<FramingConfig, FramingConfigError> LoadFramingConfigFromManifestJson(
    std::string_view json_text,
    const SolverConfig& fallback) {
    const nlohmann::json root = nlohmann::json::parse(json_text, nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return tl::unexpected(FramingConfigError{"Manifest JSON is malformed or not a JSON object."});
    }

    if (!root.contains("freeze_stage") || !root.at("freeze_stage").is_string()) {
        return tl::unexpected(FramingConfigError{"Manifest is missing string freeze_stage."});
    }
    const std::string stage = root.at("freeze_stage").get<std::string>();
    if (stage != "engine" && stage != "pre_blind") {
        return tl::unexpected(FramingConfigError{"Manifest has unsupported freeze_stage."});
    }

    FramingConfig cfg = MakeFramingConfig(fallback);
    if (!root.contains("solver_config") || root.at("solver_config").is_null()) {
        if (stage == "pre_blind") {
            return tl::unexpected(FramingConfigError{
                "pre_blind manifest must contain solver_config."});
        }
        auto valid = ValidateFramingConfig(cfg);
        if (!valid) {
            return tl::unexpected(valid.error());
        }
        return cfg;
    }

    const nlohmann::json& sc = root.at("solver_config");
    if (!sc.is_object()) {
        return tl::unexpected(FramingConfigError{"solver_config must be a JSON object."});
    }

    if (stage == "pre_blind") {
        constexpr std::array<std::string_view, 9> kRequiredPreBlindFields = {
            "max_roi_area",
            "komi_alpha",
            "ko_swing_alpha",
            "sente_dame_enabled",
            "closed_roi_margin",
            "semi_open_roi_margin_min",
            "semi_open_roi_margin_max",
            "allow_until_depth",
            "ko_threat_template_set_version",
        };
        for (const std::string_view key : kRequiredPreBlindFields) {
            if (!sc.contains(key)) {
                return tl::unexpected(FramingConfigError{
                    "pre_blind manifest solver_config is missing required field: " +
                    std::string(key)});
            }
        }
    }

    if (sc.contains("max_roi_area")) {
        const auto& v = sc.at("max_roi_area");
        if (!IsStrictIntegerJson(v) || v.get<int64_t>() < 4 || v.get<int64_t>() > 361) {
            return tl::unexpected(FramingConfigError{"solver_config.max_roi_area must be integer in [4, 361]."});
        }
        cfg.max_roi_area = static_cast<uint32_t>(v.get<int64_t>());
    }
    if (sc.contains("komi_alpha")) {
        const auto& v = sc.at("komi_alpha");
        if (!IsStrictNumberJson(v)) {
            return tl::unexpected(FramingConfigError{"solver_config.komi_alpha must be numeric."});
        }
        cfg.komi_alpha = v.get<double>();
    }
    if (sc.contains("ko_swing_alpha")) {
        const auto& v = sc.at("ko_swing_alpha");
        if (!IsStrictNumberJson(v)) {
            return tl::unexpected(FramingConfigError{"solver_config.ko_swing_alpha must be numeric."});
        }
        cfg.ko_swing_alpha = v.get<double>();
    }
    if (sc.contains("sente_dame_enabled")) {
        const auto& v = sc.at("sente_dame_enabled");
        if (!v.is_boolean()) {
            return tl::unexpected(FramingConfigError{"solver_config.sente_dame_enabled must be boolean."});
        }
        cfg.sente_dame_enabled = v.get<bool>();
    }
    if (sc.contains("closed_roi_margin")) {
        const auto& v = sc.at("closed_roi_margin");
        if (!IsStrictIntegerJson(v) || v.get<int64_t>() < 0 || v.get<int64_t>() > 18) {
            return tl::unexpected(FramingConfigError{"solver_config.closed_roi_margin must be integer in [0, 18]."});
        }
        cfg.closed_roi_margin = static_cast<uint8_t>(v.get<int64_t>());
    }
    if (sc.contains("semi_open_roi_margin_min")) {
        const auto& v = sc.at("semi_open_roi_margin_min");
        if (!IsStrictIntegerJson(v) || v.get<int64_t>() < 0 || v.get<int64_t>() > 18) {
            return tl::unexpected(FramingConfigError{"solver_config.semi_open_roi_margin_min out of range."});
        }
        cfg.semi_open_roi_margin_min = static_cast<uint8_t>(v.get<int64_t>());
    }
    if (sc.contains("semi_open_roi_margin_max")) {
        const auto& v = sc.at("semi_open_roi_margin_max");
        if (!IsStrictIntegerJson(v) || v.get<int64_t>() < 0 || v.get<int64_t>() > 18) {
            return tl::unexpected(FramingConfigError{"solver_config.semi_open_roi_margin_max out of range."});
        }
        cfg.semi_open_roi_margin_max = static_cast<uint8_t>(v.get<int64_t>());
    }
    if (sc.contains("allow_until_depth")) {
        const auto& v = sc.at("allow_until_depth");
        if (!IsStrictIntegerJson(v) || v.get<int64_t>() != static_cast<int64_t>(kFixedAllowUntilDepth)) {
            return tl::unexpected(FramingConfigError{"solver_config.allow_until_depth must equal 1000000000."});
        }
        cfg.allow_until_depth = kFixedAllowUntilDepth;
    }
    if (sc.contains("ko_threat_template_set_version")) {
        const auto& v = sc.at("ko_threat_template_set_version");
        if (!v.is_string() || v.get<std::string>().empty()) {
            return tl::unexpected(FramingConfigError{"solver_config.ko_threat_template_set_version must be non-empty string."});
        }
        cfg.ko_threat_template_set_version = v.get<std::string>();
    }

    auto valid = ValidateFramingConfig(cfg);
    if (!valid) {
        return tl::unexpected(valid.error());
    }
    return cfg;
}

Expected<FramingConfig, FramingConfigError> LoadFramingConfigFromManifestFile(
    const std::filesystem::path& manifest_path,
    const SolverConfig& fallback) {
    std::ifstream ifs(manifest_path, std::ios::binary);
    if (!ifs.is_open()) {
        return tl::unexpected(FramingConfigError{
            "Could not open manifest file: " + manifest_path.string()});
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return LoadFramingConfigFromManifestJson(oss.str(), fallback);
}

Expected<KomiCalibrationResult, FramingError> CalibrateProbeKomi(
    const KomiCalibrationInput& input) {
    if (input.roi_area == 0U ||
        !std::isfinite(input.komi_alpha) || input.komi_alpha < 0.0 || input.komi_alpha > 1.0 ||
        !std::isfinite(input.sente_dame_delta) ||
        !std::isfinite(input.komi_clamp_abs) || input.komi_clamp_abs != kKomiClampAbs ||
        (input.defender_color != Color::kBlack && input.defender_color != Color::kWhite) ||
        input.defender_stones_in_roi + input.empty_points_in_roi > input.roi_area) {
        return tl::unexpected(FramingError::kFrameInvariantFailed);
    }

    KomiCalibrationResult out;
    out.non_roi_black_points = input.non_roi_black_points;
    out.non_roi_white_points = input.non_roi_white_points;
    out.estimated_alive_points =
        static_cast<double>(input.defender_stones_in_roi) +
        input.komi_alpha * static_cast<double>(input.empty_points_in_roi);

    const double s_d = (input.defender_color == Color::kBlack) ? 1.0 : -1.0;
    out.target_delta =
        s_d * (out.estimated_alive_points - static_cast<double>(input.roi_area));
    out.sente_dame_delta = input.sente_dame_delta;
    out.raw_komi = NormalizeSignedZero(
        static_cast<double>(input.non_roi_black_points - input.non_roi_white_points) +
        out.target_delta +
        input.sente_dame_delta);

    out.rounded_komi = NormalizeSignedZero(std::round(out.raw_komi * 2.0) * 0.5);
    out.clamped_komi = NormalizeSignedZero(
        std::clamp(out.rounded_komi, -input.komi_clamp_abs, input.komi_clamp_abs));
    out.komi_clamped = (out.clamped_komi != out.rounded_komi);
    if (out.komi_clamped) {
        out.probe_qualitative_enabled = false;
        out.disabled_reason = "calibrated komi hit [-400, +400] clamp boundary.";
    } else {
        out.probe_qualitative_enabled = true;
    }
    return out;
}

Expected<DynamicRoiResult, FramingFailure> ComputeDynamicRoi(
    const BoardTopology& topology,
    const ResolvedTarget& target,
    const FramingConfig& config) {
    if (!ValidateFramingConfig(config).has_value() ||
        !ValidateBoardState(topology.board).has_value()) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Invalid framing config or board state in ComputeDynamicRoi."));
    }

    const BitMask361 active_target = CollectActiveTargetStones(topology, target);
    const BitMask361 weak_opp = CollectBorderingWeakOpponentChains(
        topology, active_target, target.attacker_color);
    const BitMask361 core_stones = active_target | weak_opp;

    const BitMask361 empty = kAllBoardPointsMask & EmptyPoints(topology.board);
    const BitMask361 active_libs = OrthogonalNeighbors(active_target) & empty;
    const BitMask361 weak_opp_libs = OrthogonalNeighbors(weak_opp) & empty;

    // Seed bounding box comes from explicit target_zone / original target stones and their liberties
    const BitMask361 seed_mask =
        SanitizeMask(target.target_zone) |
        SanitizeMask(target.original_target_stones) |
        active_target;
    const BoundingBox seed_box = ComputeMaskBBox(seed_mask);
    if (!seed_box.valid) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Cannot compute dynamic ROI from empty target seed."));
    }

    // Check which directions leak into open exterior empty points from active target, weak opponent chains,
    // or empty target_zone intersections (e.g. kLiveInZone on an open board).
    const BitMask361 target_zone_empty = SanitizeMask(target.target_zone) & empty;
    const BitMask361 open_contact_pts =
        (active_libs | weak_opp_libs | target_zone_empty |
         (OrthogonalNeighbors(target_zone_empty) & empty)) &
        topology.open_exterior_empty;
    BitMask361 open_reach_8;
    if (!open_contact_pts.empty()) {
        BitMask361 frontier = open_contact_pts;
        open_reach_8 = frontier;
        for (int step = 0; step < static_cast<int>(config.semi_open_roi_margin_max) + 3; ++step) {
            frontier = (OrthogonalNeighbors(frontier) & empty) & ~open_reach_8;
            if (frontier.empty()) {
                break;
            }
            open_reach_8 = open_reach_8 | frontier;
        }
    }

    auto classify_dir = [&](bool at_edge, int dr_dir, int dc_dir) -> DirectionBoundaryKind {
        if (at_edge) {
            return DirectionBoundaryKind::kBoardEdge;
        }
        bool open_in_dir = false;
        ForEachPoint(open_reach_8, [&](uint16_t idx) {
            if (open_in_dir) {
                return;
            }
            const Coord c = MoveOrPass{idx}.to_coord();
            if (dr_dir < 0 && c.row < seed_box.min_row) {
                open_in_dir = true;
            } else if (dr_dir > 0 && c.row > seed_box.max_row) {
                open_in_dir = true;
            } else if (dc_dir < 0 && c.col < seed_box.min_col) {
                open_in_dir = true;
            } else if (dc_dir > 0 && c.col > seed_box.max_col) {
                open_in_dir = true;
            }
        });
        return open_in_dir ? DirectionBoundaryKind::kSemiOpen : DirectionBoundaryKind::kClosed;
    };

    const DirectionBoundaryKind dir_up = classify_dir(seed_box.min_row == 0U, -1, 0);
    const DirectionBoundaryKind dir_down = classify_dir(seed_box.max_row == kDefaultBoardSize - 1U, +1, 0);
    const DirectionBoundaryKind dir_left = classify_dir(seed_box.min_col == 0U, 0, -1);
    const DirectionBoundaryKind dir_right = classify_dir(seed_box.max_col == kDefaultBoardSize - 1U, 0, +1);

    auto expand_box = [&](uint8_t semi_margin,
                          uint8_t& out_m_up,
                          uint8_t& out_m_down,
                          uint8_t& out_m_left,
                          uint8_t& out_m_right) -> BoundingBox {
        auto margin_for = [&](DirectionBoundaryKind kind) -> uint8_t {
            if (kind == DirectionBoundaryKind::kBoardEdge) {
                return 0U;
            }
            return (kind == DirectionBoundaryKind::kSemiOpen)
                       ? semi_margin
                       : config.closed_roi_margin;
        };

        out_m_up = margin_for(dir_up);
        out_m_down = margin_for(dir_down);
        out_m_left = margin_for(dir_left);
        out_m_right = margin_for(dir_right);

        // Closed enclosure: if target_zone was explicitly given, it often already covers immediate wall;
        // expand from active_target_stones by closed_roi_margin, taking union with target_zone so compact
        // corner/edge problems (e.g. 4x4 or 5x5) stay minimal while covering all core target stones + liberties.
        const BoundingBox active_box = ComputeMaskBBox(
            active_target.empty() ? seed_mask : active_target);
        const BoundingBox expand_base = target.explicit_target_zone ? seed_box : active_box;

        BoundingBox res;
        res.valid = true;
        res.min_row = (expand_base.min_row > out_m_up)
            ? static_cast<uint8_t>(expand_base.min_row - out_m_up)
            : 0U;
        res.max_row = (expand_base.max_row + out_m_down < kDefaultBoardSize)
            ? static_cast<uint8_t>(expand_base.max_row + out_m_down)
            : static_cast<uint8_t>(kDefaultBoardSize - 1U);
        res.min_col = (expand_base.min_col > out_m_left)
            ? static_cast<uint8_t>(expand_base.min_col - out_m_left)
            : 0U;
        res.max_col = (expand_base.max_col + out_m_right < kDefaultBoardSize)
            ? static_cast<uint8_t>(expand_base.max_col + out_m_right)
            : static_cast<uint8_t>(kDefaultBoardSize - 1U);

        // Always include target_zone / original_target_stones bounding box
        res.min_row = std::min(res.min_row, seed_box.min_row);
        res.max_row = std::max(res.max_row, seed_box.max_row);
        res.min_col = std::min(res.min_col, seed_box.min_col);
        res.max_col = std::max(res.max_col, seed_box.max_col);
        return res;
    };

    const bool has_semi_open =
        (dir_up == DirectionBoundaryKind::kSemiOpen) ||
        (dir_down == DirectionBoundaryKind::kSemiOpen) ||
        (dir_left == DirectionBoundaryKind::kSemiOpen) ||
        (dir_right == DirectionBoundaryKind::kSemiOpen);

    const uint8_t m_start = has_semi_open ? config.semi_open_roi_margin_min : 0U;
    const uint8_t m_end = has_semi_open ? config.semi_open_roi_margin_max : 0U;

    std::optional<DynamicRoiResult> selected;
    for (uint8_t m = m_start; m <= m_end; ++m) {
        uint8_t m_up = 0, m_down = 0, m_left = 0, m_right = 0;
        const BoundingBox candidate_box = expand_box(m, m_up, m_down, m_left, m_right);
        const BitMask361 candidate_mask = RectMask(
            candidate_box.min_row, candidate_box.min_col,
            candidate_box.max_row, candidate_box.max_col);
        const uint32_t candidate_area = candidate_mask.count();

        if (!CheckBoxContainsAllDependencies(
                topology, target, active_target, weak_opp, candidate_box)) {
            continue;
        }
        if (candidate_area > config.max_roi_area) {
            return tl::unexpected(MakeFailure(
                FramingError::kRoiTooLarge,
                "Dynamic ROI area " + std::to_string(candidate_area) +
                " exceeds max_roi_area " + std::to_string(config.max_roi_area) + "."));
        }

        DynamicRoiResult res;
        res.roi_mask = candidate_mask;
        res.roi_area = candidate_area;
        res.min_row = candidate_box.min_row;
        res.max_row = candidate_box.max_row;
        res.min_col = candidate_box.min_col;
        res.max_col = candidate_box.max_col;
        res.up = dir_up;
        res.down = dir_down;
        res.left = dir_left;
        res.right = dir_right;
        res.margin_up = m_up;
        res.margin_down = m_down;
        res.margin_left = m_left;
        res.margin_right = m_right;
        res.core_stones = core_stones;
        res.active_target_stones = active_target;
        selected = std::move(res);
        break;
    }

    if (!selected.has_value()) {
        return tl::unexpected(MakeFailure(
            FramingError::kOpenLadderEscapeRisk,
            "Active target or border chain can escape/run ladder across proposed ROI boundary."));
    }
    return *selected;
}

Expected<void, FramingFailure> VerifyFramedProbeInvariants(
    const FramedProbe& probe,
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const BitMask361& roi_mask,
    const FramingConfig& config) {
    const HistoryAssumption assumption = ctx.history.history_assumption;
    const BitMask361 clean_roi = SanitizeMask(roi_mask);
    if (!ValidateFramingConfig(config).has_value() ||
        !ValidateBoardState(probe.framed_board).has_value() ||
        HasOutOfRangeBits(roi_mask) ||
        clean_roi.empty()) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Invalid board state, ROI mask, or framing config in VerifyFramedProbeInvariants.",
            assumption,
            probe.variant));
    }
    if (clean_roi.count() > config.max_roi_area) {
        return tl::unexpected(MakeFailure(
            FramingError::kRoiTooLarge,
            "ROI area exceeds framing config max_roi_area.",
            assumption,
            probe.variant));
    }

    // 0. AllowMoves & depth verification
    if (probe.allow_moves.allow_until_depth != kFixedAllowUntilDepth ||
        !probe.allow_moves.allow_pass_black ||
        !probe.allow_moves.allow_pass_white ||
        HasOutOfRangeBits(probe.allow_moves.black_coords) ||
        HasOutOfRangeBits(probe.allow_moves.white_coords)) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe allowMoves violates pass or allow_until_depth = 1000000000 invariant.",
            assumption,
            probe.variant));
    }

    BitMask361 expected_allow_b = clean_roi;
    BitMask361 expected_allow_w = clean_roi;
    for (const KoThreatSlot& s : probe.ko_bank.slots) {
        if (s.owner == Color::kBlack) {
            expected_allow_b.set(s.trigger_move);
            expected_allow_b.set(s.ignore_cashin_move);
            expected_allow_w.set(s.response_move);
        } else {
            expected_allow_w.set(s.trigger_move);
            expected_allow_w.set(s.ignore_cashin_move);
            expected_allow_b.set(s.response_move);
        }
    }
    if (probe.sente_dame_enabled != config.sente_dame_enabled) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe sente_dame_enabled does not match framing config.",
            assumption,
            probe.variant));
    }
    if (probe.sente_dame_enabled) {
        if (!probe.ko_bank.sente_dame.enabled || !probe.ko_bank.sente_dame.dame_coord.has_value()) {
            return tl::unexpected(MakeFailure(
                FramingError::kFrameInvariantFailed,
                "sente_dame_enabled is true but probe ko_bank has no enabled neutral dame.",
                assumption,
                probe.variant));
        }
        expected_allow_b.set(*probe.ko_bank.sente_dame.dame_coord);
        expected_allow_w.set(*probe.ko_bank.sente_dame.dame_coord);
    } else if (probe.ko_bank.sente_dame.enabled) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "sente_dame_enabled is false but probe ko_bank contains active neutral dame.",
            assumption,
            probe.variant));
    }
    if (probe.allow_moves.black_coords != expected_allow_b ||
        probe.allow_moves.white_coords != expected_allow_w) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe allowMoves coordinates do not exactly match ROI union side-specific bank + dame.",
            assumption,
            probe.variant));
    }

    // 1. Invariant #1 (Positive): Artificial fixed iron walls & anchors are 100% Benson pass-alive.
    const BitMask361 wall_all =
        SanitizeMask(probe.iron_wall_black_stones) | SanitizeMask(probe.iron_wall_white_stones);
    const BitMask361 anchor_all =
        SanitizeMask(probe.background_anchor_black_stones) |
        SanitizeMask(probe.background_anchor_white_stones);
    if (wall_all.empty()) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe has empty artificial iron wall stones.",
            assumption,
            probe.variant));
    }

    const BitMask361 orig_b = SanitizeMask(problem.initial_board.black_stones);
    const BitMask361 orig_w = SanitizeMask(problem.initial_board.white_stones);
    const BitMask361 orig_all = orig_b | orig_w;
    if (!((wall_all | anchor_all) & (clean_roi | orig_all)).empty()) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Artificial iron wall or anchor overlaps ROI or original stones.",
            assumption,
            probe.variant));
    }

    const BitMask361 fixed_b =
        SanitizeMask(probe.iron_wall_black_stones) | SanitizeMask(probe.background_anchor_black_stones);
    const BitMask361 fixed_w =
        SanitizeMask(probe.iron_wall_white_stones) | SanitizeMask(probe.background_anchor_white_stones);
    if (!fixed_b.empty()) {
        const auto b_alive = ComputeBensonPassAlive(probe.framed_board, Color::kBlack);
        if (!b_alive || !b_alive->are_all_stones_alive(fixed_b)) {
            return tl::unexpected(MakeFailure(
                FramingError::kFrameInvariantFailed,
                "Black artificial iron wall / anchor stones failed Benson pass-alive invariant.",
                assumption,
                probe.variant));
        }
    }
    if (!fixed_w.empty()) {
        const auto w_alive = ComputeBensonPassAlive(probe.framed_board, Color::kWhite);
        if (!w_alive || !w_alive->are_all_stones_alive(fixed_w)) {
            return tl::unexpected(MakeFailure(
                FramingError::kFrameInvariantFailed,
                "White artificial iron wall / anchor stones failed Benson pass-alive invariant.",
                assumption,
                probe.variant));
        }
    }

    // 2. Invariant #2 (Negative): Original ROI stone layout and original chain liberties/adjacencies unchanged.
    const BitMask361 framed_b = SanitizeMask(probe.framed_board.black_stones);
    const BitMask361 framed_w = SanitizeMask(probe.framed_board.white_stones);
    if ((framed_b & clean_roi) != (orig_b & clean_roi) ||
        (framed_w & clean_roi) != (orig_w & clean_roi)) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Framed board altered stone layout inside ROI.",
            assumption,
            probe.variant));
    }
    if (!OriginalChainsTopologyUnchanged(ctx.topology, probe.framed_board)) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Framed board modified original stone chain liberties, connectivity, or opponent contacts.",
            assumption,
            probe.variant));
    }

    const BitMask361 anchor_fp = SanitizeMask(probe.background_anchor_footprint);
    const BitMask361 ko_stones =
        SanitizeMask(probe.ko_bank.board_with_bank.black_stones) |
        SanitizeMask(probe.ko_bank.board_with_bank.white_stones);
    if (!anchor_all.empty()) {
        if (!(anchor_fp & (clean_roi | orig_all | wall_all | probe.ko_bank.occupied_points)).empty() ||
            !(OrthogonalNeighbors(anchor_fp) & (orig_all | wall_all | ko_stones)).empty() ||
            !(OrthogonalNeighbors(anchor_all) & probe.ko_bank.occupied_points).empty()) {
            return tl::unexpected(MakeFailure(
                FramingError::kFrameInvariantFailed,
                "Balancing anchor overlaps or touches ROI, walls, original stones, or ko threat bank.",
                assumption,
                probe.variant));
        }
    }
    if (framed_b != (SanitizeMask(probe.ko_bank.board_with_bank.black_stones) |
                     SanitizeMask(probe.background_anchor_black_stones)) ||
        framed_w != (SanitizeMask(probe.ko_bank.board_with_bank.white_stones) |
                     SanitizeMask(probe.background_anchor_white_stones))) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Framed board stones mismatch ko_bank board union balancing anchor.",
            assumption,
            probe.variant));
    }

    // Re-verify F3 ko threat bank against verified root history final board (preserving derived ko)
    const BoardState& verified_root_board = ctx.history.history.board();
    if (!ValidateBoardState(verified_root_board).has_value() ||
        SanitizeMask(verified_root_board.black_stones) != orig_b ||
        SanitizeMask(verified_root_board.white_stones) != orig_w ||
        ctx.history.history.to_play() != problem.to_play) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Verified root history board diverges from problem stone layout or player to play.",
            assumption,
            probe.variant));
    }
    if (probe.framed_board.simple_ko_point != verified_root_board.simple_ko_point) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Framed board simple_ko_point diverges from verified root history board.",
            assumption,
            probe.variant));
    }

    uint32_t expected_b_threats = 0U;
    uint32_t expected_w_threats = 0U;
    if (!ExpectedKoThreatCounts(
            probe.variant, ctx.target.defender_color, expected_b_threats, expected_w_threats) ||
        probe.probe_id != ProbeVariantId(probe.variant) ||
        probe.ko_bank.variant != probe.variant ||
        probe.ko_bank.defender_color != ctx.target.defender_color) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe variant, probe_id, or ko_bank metadata disagrees with resolved target.",
            assumption,
            probe.variant));
    }

    if (probe.ko_bank.ko_swing_alpha != config.ko_swing_alpha) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Probe ko_bank.ko_swing_alpha does not match framing config.",
            assumption,
            probe.variant));
    }

    BoardState base_with_wall = verified_root_board;
    base_with_wall.simple_ko_point.reset();
    base_with_wall.black_stones = orig_b | SanitizeMask(probe.iron_wall_black_stones);
    base_with_wall.white_stones = orig_w | SanitizeMask(probe.iron_wall_white_stones);
    SyncPositionHash(base_with_wall);
    const auto bank_ok = VerifyKoThreatProbeBank(
        probe.ko_bank,
        base_with_wall,
        clean_roi,
        expected_b_threats,
        expected_w_threats);
    if (!bank_ok) {
        return tl::unexpected(MakeFailure(
            bank_ok.error().framing_error,
            "Probe ko threat bank failed re-verification: " + bank_ok.error().message,
            assumption,
            probe.variant,
            bank_ok.error().offending_coord));
    }

    // 3. Invariant #3 (kGameHistory): Replay pre_moves on framed_history_base_board and verify full equivalence.
    if (problem.history_origin == HistoryOrigin::kGameHistory) {
        if (!problem.history_base_board.has_value() ||
            !probe.framed_history_base_board.has_value() ||
            assumption != HistoryAssumption::kVerifiedHistory) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "kGameHistory framing is missing framed_history_base_board or verified root history.",
                assumption,
                probe.variant));
        }
        if (!PreMovesEqual(probe.pre_moves, problem.pre_moves)) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Delivered probe.pre_moves does not match problem.pre_moves.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }

        const BitMask361 added_b = framed_b & ~orig_b;
        const BitMask361 added_w = framed_w & ~orig_w;
        const BitMask361 added_all = added_b | added_w;

        const BitMask361 hist_base_all =
            SanitizeMask(problem.history_base_board->black_stones) |
            SanitizeMask(problem.history_base_board->white_stones);
        if (!(added_all & hist_base_all).empty()) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Artificial framing stones overlap history_base_board stones.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }
        for (const ColoredMove& cm : probe.pre_moves) {
            if (!cm.move.is_pass() && added_all.test(cm.move.to_coord())) {
                return tl::unexpected(MakeFailure(
                    FramingError::kHistoryFrameConflict,
                    "Artificial framing stone collides with historical pre_moves coordinate.",
                    HistoryAssumption::kVerifiedHistory,
                    probe.variant,
                    cm.move.to_coord()));
            }
        }

        BoardState expected_base = *problem.history_base_board;
        expected_base.black_stones = SanitizeMask(expected_base.black_stones) | added_b;
        expected_base.white_stones = SanitizeMask(expected_base.white_stones) | added_w;
        SyncPositionHash(expected_base);
        if (SanitizeMask(probe.framed_history_base_board->black_stones) != expected_base.black_stones ||
            SanitizeMask(probe.framed_history_base_board->white_stones) != expected_base.white_stones) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "framed_history_base_board does not match history_base_board + artificial framing stones.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }

        auto replayed = BoardHistory::from_game_replay(*probe.framed_history_base_board, probe.pre_moves);
        if (!replayed) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Replaying pre_moves on framed_history_base_board failed: " + replayed.error().detail.reason,
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }
        if (SanitizeMask(replayed->board().black_stones) != framed_b ||
            SanitizeMask(replayed->board().white_stones) != framed_w ||
            replayed->to_play() != problem.to_play ||
            replayed->board().simple_ko_point != probe.framed_board.simple_ko_point ||
            replayed->board().simple_ko_point != verified_root_board.simple_ko_point) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Framed history replay final board/player/simple_ko diverges from unframed root history.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }

        if (replayed->is_legal(MoveOrPass::pass()) != ctx.history.history.is_legal(MoveOrPass::pass())) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Framed history replay pass legality differs from unframed history.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant));
        }
        bool roi_legality_match = true;
        std::optional<Coord> bad_coord;
        ForEachPoint(clean_roi, [&](uint16_t idx) {
            if (!roi_legality_match) {
                return;
            }
            const MoveOrPass mv{idx};
            if (replayed->is_legal(mv) != ctx.history.history.is_legal(mv)) {
                roi_legality_match = false;
                bad_coord = mv.to_coord();
            }
        });
        if (!roi_legality_match) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Framed history replay altered ROI ko/PSK move legality.",
                HistoryAssumption::kVerifiedHistory,
                probe.variant,
                bad_coord));
        }
    } else {
        if (!probe.pre_moves.empty() || probe.framed_history_base_board.has_value()) {
            return tl::unexpected(MakeFailure(
                FramingError::kFrameInvariantFailed,
                "Non-kGameHistory probe must not carry pre_moves or framed_history_base_board.",
                assumption,
                probe.variant));
        }
    }

    return {};
}

Expected<FramedProbeSet, FramingFailure> FrameTsumegoProblem(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramingConfig& config) {
    const HistoryAssumption assumption = ctx.history.history_assumption;
    const BoardState& verified_root_board = ctx.history.history.board();
    if (!ValidateFramingConfig(config).has_value() ||
        !ValidateBoardState(problem.initial_board).has_value() ||
        !ValidateBoardState(verified_root_board).has_value() ||
        SanitizeMask(verified_root_board.black_stones) != SanitizeMask(problem.initial_board.black_stones) ||
        SanitizeMask(verified_root_board.white_stones) != SanitizeMask(problem.initial_board.white_stones) ||
        ctx.history.history.to_play() != problem.to_play) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Invalid FramingConfig, board state, or verified root history in FrameTsumegoProblem.",
            assumption));
    }

    // 1. Dynamic ROI calculation & open-ladder / size validation
    auto roi_res = ComputeDynamicRoi(ctx.topology, ctx.target, config);
    if (!roi_res) {
        FramingFailure fail = std::move(roi_res.error());
        fail.history_assumption = assumption;
        return tl::unexpected(std::move(fail));
    }
    const DynamicRoiResult roi = std::move(*roi_res);

    // Collect pre-move & base-board coordinates to avoid for kGameHistory
    BitMask361 history_avoid_mask;
    if (problem.history_origin == HistoryOrigin::kGameHistory) {
        if (!problem.history_base_board.has_value() ||
            assumption != HistoryAssumption::kVerifiedHistory) {
            return tl::unexpected(MakeFailure(
                FramingError::kHistoryFrameConflict,
                "kGameHistory framing requires verified history_base_board + pre_moves.",
                assumption));
        }
        history_avoid_mask =
            SanitizeMask(problem.history_base_board->black_stones) |
            SanitizeMask(problem.history_base_board->white_stones);
        for (const ColoredMove& cm : problem.pre_moves) {
            if (!cm.move.is_pass()) {
                history_avoid_mask.set(cm.move.to_coord());
            }
        }
    }

    // 2. Generate and evaluate compact Benson-alive Iron Wall candidates
    const std::vector<WallCandidate> wall_candidates =
        GenerateWallCandidates(roi, problem.initial_board);
    if (wall_candidates.empty()) {
        return tl::unexpected(MakeFailure(
            FramingError::kFrameInvariantFailed,
            "Could not place a disjoint artificial iron wall around ROI without touching original stones.",
            assumption));
    }

    const Color attacker = ctx.target.attacker_color;
    const Color defender = ctx.target.defender_color;

    bool any_wall_benson_valid = false;
    bool saw_history_conflict_on_valid_wall = false;
    std::optional<FramingFailure> last_failure;

    for (const WallCandidate& cand : wall_candidates) {
        BoardState board_with_wall = verified_root_board;
        if (attacker == Color::kBlack) {
            board_with_wall.black_stones = SanitizeMask(board_with_wall.black_stones) | cand.stones;
        } else {
            board_with_wall.white_stones = SanitizeMask(board_with_wall.white_stones) | cand.stones;
        }
        SyncPositionHash(board_with_wall);

        if (!ValidateBoardState(board_with_wall).has_value() ||
            !OriginalChainsTopologyUnchanged(ctx.topology, board_with_wall)) {
            continue;
        }
        const auto wall_benson = ComputeBensonPassAlive(board_with_wall, attacker);
        if (!wall_benson || !wall_benson->are_all_stones_alive(cand.stones)) {
            continue;
        }
        any_wall_benson_valid = true;

        if (!(cand.stones & history_avoid_mask).empty()) {
            saw_history_conflict_on_valid_wall = true;
            last_failure = MakeFailure(
                FramingError::kHistoryFrameConflict,
                "Proposed iron wall overlaps historical base stones or pre_moves coordinates.",
                HistoryAssumption::kVerifiedHistory);
            continue;
        }

        // 3. Build 3-state verified ko threat probes (`kStrict`, `kLenient`, `kEqual`)
        KoThreatInjectionRequest ko_req;
        ko_req.base_board = board_with_wall;
        ko_req.base_board.simple_ko_point.reset();
        SyncPositionHash(ko_req.base_board);
        ko_req.roi_mask = roi.roi_mask;
        ko_req.forbidden_mask = roi.roi_mask | cand.footprint | history_avoid_mask;
        ko_req.defender_color = defender;
        ko_req.ko_swing_alpha = config.ko_swing_alpha;
        ko_req.enable_neutral_sente_dame = config.sente_dame_enabled;

        auto three_probes = BuildThreeStateKoProbes(ko_req);
        if (!three_probes) {
            last_failure = MakeFailure(
                three_probes.error().framing_error,
                three_probes.error().message,
                assumption,
                std::nullopt,
                three_probes.error().offending_coord);
            continue;
        }

        const BitMask361 roi_b = SanitizeMask(problem.initial_board.black_stones) & roi.roi_mask;
        const BitMask361 roi_w = SanitizeMask(problem.initial_board.white_stones) & roi.roi_mask;
        const uint32_t def_stones_in_roi =
            (defender == Color::kBlack) ? roi_b.count() : roi_w.count();
        const uint32_t empty_in_roi =
            (roi.roi_mask & ~(roi_b | roi_w)).count();

        FramedProbeSet result_set;
        result_set.roi = roi;
        result_set.defender_color = defender;
        result_set.attacker_color = attacker;
        result_set.history_assumption = assumption;
        result_set.effective_config = config;

        bool all_three_ok = true;
        for (std::size_t p = 0; p < 3U; ++p) {
            FramedProbe fp;
            fp.variant = (*three_probes)[p].variant;
            fp.probe_id = ProbeVariantId(fp.variant);
            fp.ko_bank = std::move((*three_probes)[p]);
            fp.framed_board = fp.ko_bank.board_with_bank;
            fp.framed_board.simple_ko_point = verified_root_board.simple_ko_point;
            SyncPositionHash(fp.framed_board);
            fp.iron_wall_footprint = cand.footprint;
            if (attacker == Color::kBlack) {
                fp.iron_wall_black_stones = cand.stones;
            } else {
                fp.iron_wall_white_stones = cand.stones;
            }
            fp.sente_dame_enabled = config.sente_dame_enabled;

            TryPlaceBalancingAnchor(fp, defender, roi.roi_mask, history_avoid_mask);

            // Recompute final allowMoves (explicit ROI + side's ko threats + enabled dame + pass)
            fp.allow_moves.black_coords = fp.ko_bank.allow_moves_black;
            fp.allow_moves.white_coords = fp.ko_bank.allow_moves_white;
            fp.allow_moves.allow_pass_black = true;
            fp.allow_moves.allow_pass_white = true;
            fp.allow_moves.allow_until_depth = config.allow_until_depth;

            // Compute exact non-ROI Chinese area and calibrate per-probe komi
            const auto [non_roi_b, non_roi_w] = ComputeNonRoiReferenceArea(fp, roi.roi_mask);
            const double dame_delta = fp.sente_dame_enabled ? fp.ko_bank.sente_dame.komi_delta : 0.0;

            KomiCalibrationInput k_in;
            k_in.non_roi_black_points = non_roi_b;
            k_in.non_roi_white_points = non_roi_w;
            k_in.roi_area = roi.roi_area;
            k_in.defender_stones_in_roi = def_stones_in_roi;
            k_in.empty_points_in_roi = empty_in_roi;
            k_in.defender_color = defender;
            k_in.komi_alpha = config.komi_alpha;
            k_in.sente_dame_delta = dame_delta;
            k_in.komi_clamp_abs = config.komi_clamp_abs;

            auto k_res = CalibrateProbeKomi(k_in);
            if (!k_res) {
                last_failure = MakeFailure(
                    k_res.error(),
                    "Per-probe komi calibration failed.",
                    assumption,
                    fp.variant);
                all_three_ok = false;
                break;
            }
            fp.komi = std::move(*k_res);

            if (problem.history_origin == HistoryOrigin::kGameHistory) {
                const BitMask361 added_b =
                    SanitizeMask(fp.framed_board.black_stones) &
                    ~SanitizeMask(problem.initial_board.black_stones);
                const BitMask361 added_w =
                    SanitizeMask(fp.framed_board.white_stones) &
                    ~SanitizeMask(problem.initial_board.white_stones);
                BoardState framed_hist_base = *problem.history_base_board;
                framed_hist_base.black_stones = SanitizeMask(framed_hist_base.black_stones) | added_b;
                framed_hist_base.white_stones = SanitizeMask(framed_hist_base.white_stones) | added_w;
                SyncPositionHash(framed_hist_base);
                fp.framed_history_base_board = std::move(framed_hist_base);
                fp.pre_moves = problem.pre_moves;
            }

            auto inv_ok = VerifyFramedProbeInvariants(fp, problem, ctx, roi.roi_mask, config);
            if (!inv_ok) {
                last_failure = std::move(inv_ok.error());
                all_three_ok = false;
                break;
            }
            fp.invariants_verified = true;
            result_set.probes[p] = std::move(fp);
        }

        if (all_three_ok) {
            return result_set;
        }
        if (last_failure.has_value() && last_failure->error == FramingError::kHistoryFrameConflict) {
            saw_history_conflict_on_valid_wall = true;
        }
    }

    if (saw_history_conflict_on_valid_wall) {
        return tl::unexpected(MakeFailure(
            FramingError::kHistoryFrameConflict,
            last_failure.has_value()
                ? last_failure->detail
                : "Framed history replay conflicts with historical base stones or pre_moves.",
            HistoryAssumption::kVerifiedHistory,
            last_failure.has_value() ? last_failure->failing_probe : std::nullopt,
            last_failure.has_value() ? last_failure->offending_coord : std::nullopt));
    }
    if (last_failure.has_value()) {
        return tl::unexpected(std::move(*last_failure));
    }
    return tl::unexpected(MakeFailure(
        any_wall_benson_valid ? FramingError::kKoBankInfeasible : FramingError::kFrameInvariantFailed,
        any_wall_benson_valid
            ? "Could not construct 3-state ko threat probes alongside framing walls."
            : "Could not verify Benson pass-alive invariant for any candidate iron wall.",
        assumption));
}

SolveReport BuildFramingUnsupportedReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramingFailure& failure) {
    SolveReport report;
    report.resolved_polarity = ctx.target.resolved_polarity;
    report.best_status = LifeStatus::kUnknown;
    report.evidence_level = EvidenceLevel::kUnresolved;
    report.goal_proving_move = std::nullopt;
    report.all_candidates_evaluated = false;
    report.root_optimality_confirmed = false;
    report.stop_reason = StopReason::kFramingUnsupported;
    report.history_assumption = ctx.history.history_assumption;
    report.status_goal_achieved = false;
    report.tiebreak_optimization_completed = false;
    report.framing_error = failure.error;
    report.error_detail = ErrorDetail{
        "FramingError",
        failure.detail,
        std::nullopt,
        std::nullopt,
    };

    report.flywheel_record.resolved_polarity = ctx.target.resolved_polarity;
    report.flywheel_record.survival_semantics = problem.survival_semantics;
    report.flywheel_record.objective_mode = problem.objective_mode;
    report.flywheel_record.acceptable_statuses = problem.acceptable_statuses;
    report.flywheel_record.goal_proving_move = std::nullopt;
    report.flywheel_record.status_goal_achieved = false;
    report.flywheel_record.tiebreak_optimization_completed = false;
    report.flywheel_record.all_candidates_evaluated = false;
    report.flywheel_record.root_optimality_confirmed = false;
    report.flywheel_record.stop_reason = StopReason::kFramingUnsupported;
    report.flywheel_record.history_assumption = ctx.history.history_assumption;
    report.flywheel_record.framing_error = failure.error;
    return report;
}

} // namespace tsumego::v1
