#include "topology/topology_analyzer.hpp"

#include <algorithm>
#include <cstdlib>
#include <numeric>
#include <string>
#include <utility>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

TopologyError MakeTopologyError(
    TopologyErrorCode code,
    StopReason stop_reason,
    HistoryAssumption assumption,
    std::string field,
    std::string reason) {
    return TopologyError{
        .code = code,
        .stop_reason = stop_reason,
        .history_assumption = assumption,
        .detail = ErrorDetail{
            .field = std::move(field),
            .reason = std::move(reason),
            .query_id = std::nullopt,
            .actual_rules = std::nullopt,
        },
    };
}

TopologyError FromBoardError(const BoardError& err, TopologyErrorCode code) {
    return TopologyError{
        .code = code,
        .stop_reason = StopReason::kInvalidProblemConfig,
        .history_assumption = HistoryAssumption::kFreshSetup,
        .detail = err.detail,
    };
}

TopologyError FromHistoryError(const HistoryError& err) {
    return TopologyError{
        .code = TopologyErrorCode::kHistoryError,
        .stop_reason = err.stop_reason,
        .history_assumption = err.history_assumption,
        .detail = err.detail,
    };
}

bool IsValidEnumValues(const TsumegoProblem& problem, TopologyError& err_out) {
    if (problem.to_play != Color::kBlack && problem.to_play != Color::kWhite) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidPlayerColor,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "to_play",
            "TsumegoProblem::to_play must be kBlack or kWhite.");
        return false;
    }
    if (problem.polarity != ProblemPolarity::kAuto &&
        problem.polarity != ProblemPolarity::kLive &&
        problem.polarity != ProblemPolarity::kKill) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidEnumValue,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "polarity",
            "Invalid ProblemPolarity enumerator.");
        return false;
    }
    if (problem.objective_mode != QueryObjectiveMode::kFindBestStatus &&
        problem.objective_mode != QueryObjectiveMode::kFindSatisfyingMove) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidEnumValue,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "objective_mode",
            "Invalid QueryObjectiveMode enumerator.");
        return false;
    }
    if (problem.survival_semantics != SurvivalSemantics::kLiveInZone &&
        problem.survival_semantics != SurvivalSemantics::kKeepOriginalChain) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidEnumValue,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "survival_semantics",
            "Invalid SurvivalSemantics enumerator.");
        return false;
    }
    if (problem.preference_order != LifePreferenceOrder::kFavorableKoOverSeki &&
        problem.preference_order != LifePreferenceOrder::kSekiOverKo) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidEnumValue,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "preference_order",
            "Invalid LifePreferenceOrder enumerator.");
        return false;
    }
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (problem.acceptable_statuses == 0U ||
            (problem.acceptable_statuses & ~kValidDefinedStatusMask) != 0U) {
            err_out = MakeTopologyError(
                TopologyErrorCode::kInvalidAcceptableStatuses,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "acceptable_statuses",
                "kFindSatisfyingMove requires non-empty acceptable_statuses within kValidDefinedStatusMask.");
            return false;
        }
    } else if (problem.acceptable_statuses != 0U) {
        err_out = MakeTopologyError(
            TopologyErrorCode::kInvalidAcceptableStatuses,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "acceptable_statuses",
            "kFindBestStatus must leave acceptable_statuses equal to 0.");
        return false;
    }
    return true;
}

void ComputeBoundingBox(
    const BitMask361& mask,
    uint8_t& min_row,
    uint8_t& max_row,
    uint8_t& min_col,
    uint8_t& max_col) noexcept {
    min_row = kDefaultBoardSize;
    max_row = 0;
    min_col = kDefaultBoardSize;
    max_col = 0;
    ForEachPoint(mask, [&](uint16_t idx) {
        const uint8_t r = static_cast<uint8_t>(idx / kDefaultBoardSize);
        const uint8_t c = static_cast<uint8_t>(idx % kDefaultBoardSize);
        if (r < min_row) {
            min_row = r;
        }
        if (r > max_row) {
            max_row = r;
        }
        if (c < min_col) {
            min_col = c;
        }
        if (c > max_col) {
            max_col = c;
        }
    });
}

void PushUniqueSorted(std::vector<uint16_t>& vec, uint16_t value) {
    if (std::find(vec.begin(), vec.end(), value) == vec.end()) {
        vec.push_back(value);
    }
}

uint32_t MinManhattanDistance(const BitMask361& lhs, const BitMask361& rhs) noexcept {
    uint32_t best = 100U;
    ForEachPoint(lhs, [&](uint16_t a) {
        const int ar = static_cast<int>(a / kDefaultBoardSize);
        const int ac = static_cast<int>(a % kDefaultBoardSize);
        ForEachPoint(rhs, [&](uint16_t b) {
            const int br = static_cast<int>(b / kDefaultBoardSize);
            const int bc = static_cast<int>(b % kDefaultBoardSize);
            const uint32_t dist = static_cast<uint32_t>(std::abs(ar - br) + std::abs(ac - bc));
            if (dist < best) {
                best = dist;
            }
        });
    });
    return best;
}

bool HasUncutDiagonalConnection(
    const ChainTopology& a,
    const ChainTopology& b,
    const BitMask361& opponent_stones) noexcept {
    if (a.color != b.color || a.color == Color::kEmpty) {
        return false;
    }
    if (static_cast<int>(a.max_row) + 1 < static_cast<int>(b.min_row) ||
        static_cast<int>(b.max_row) + 1 < static_cast<int>(a.min_row) ||
        static_cast<int>(a.max_col) + 1 < static_cast<int>(b.min_col) ||
        static_cast<int>(b.max_col) + 1 < static_cast<int>(a.min_col)) {
        return false;
    }
    bool connected = false;
    ForEachPoint(a.stones, [&](uint16_t idx_a) {
        if (connected) {
            return;
        }
        const int r1 = static_cast<int>(idx_a / kDefaultBoardSize);
        const int c1 = static_cast<int>(idx_a % kDefaultBoardSize);
        ForEachPoint(b.stones, [&](uint16_t idx_b) {
            if (connected) {
                return;
            }
            const int r2 = static_cast<int>(idx_b / kDefaultBoardSize);
            const int c2 = static_cast<int>(idx_b % kDefaultBoardSize);
            if (std::abs(r1 - r2) == 1 && std::abs(c1 - c2) == 1) {
                const Coord d1{static_cast<uint8_t>(r1), static_cast<uint8_t>(c2)};
                const Coord d2{static_cast<uint8_t>(r2), static_cast<uint8_t>(c1)};
                if (!opponent_stones.test(d1) || !opponent_stones.test(d2)) {
                    connected = true;
                }
            }
        });
    });
    return connected;
}

class UnionFind {
public:
    explicit UnionFind(std::size_t n) : parent_(n) {
        std::iota(parent_.begin(), parent_.end(), 0U);
    }

    std::size_t find(std::size_t x) {
        while (parent_[x] != x) {
            parent_[x] = parent_[parent_[x]];
            x = parent_[x];
        }
        return x;
    }

    void unite(std::size_t a, std::size_t b) {
        const std::size_t ra = find(a);
        const std::size_t rb = find(b);
        if (ra != rb) {
            parent_[std::max(ra, rb)] = std::min(ra, rb);
        }
    }

private:
    std::vector<std::size_t> parent_;
};

uint8_t ComputeBlockedDirections(
    const TacticalGroupTopology& group,
    const BitMask361& opponent_stones) noexcept {
    uint8_t blocked = 0U;
    const int min_r = group.min_row;
    const int max_r = group.max_row;
    const int min_c = group.min_col;
    const int max_c = group.max_col;

    // North
    if (min_r <= 2) {
        ++blocked;
    } else {
        const int r_lo = std::max(0, min_r - 4);
        bool hit = false;
        for (int r = r_lo; r < min_r && !hit; ++r) {
            for (int c = min_c; c <= max_c; ++c) {
                if (opponent_stones.test(Coord{static_cast<uint8_t>(r), static_cast<uint8_t>(c)})) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            ++blocked;
        }
    }

    // South
    if (max_r >= static_cast<int>(kDefaultBoardSize) - 3) {
        ++blocked;
    } else {
        const int r_hi = std::min(static_cast<int>(kDefaultBoardSize) - 1, max_r + 4);
        bool hit = false;
        for (int r = max_r + 1; r <= r_hi && !hit; ++r) {
            for (int c = min_c; c <= max_c; ++c) {
                if (opponent_stones.test(Coord{static_cast<uint8_t>(r), static_cast<uint8_t>(c)})) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            ++blocked;
        }
    }

    // West
    if (min_c <= 2) {
        ++blocked;
    } else {
        const int c_lo = std::max(0, min_c - 4);
        bool hit = false;
        for (int c = c_lo; c < min_c && !hit; ++c) {
            for (int r = min_r; r <= max_r; ++r) {
                if (opponent_stones.test(Coord{static_cast<uint8_t>(r), static_cast<uint8_t>(c)})) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            ++blocked;
        }
    }

    // East
    if (max_c >= static_cast<int>(kDefaultBoardSize) - 3) {
        ++blocked;
    } else {
        const int c_hi = std::min(static_cast<int>(kDefaultBoardSize) - 1, max_c + 4);
        bool hit = false;
        for (int c = max_c + 1; c <= c_hi && !hit; ++c) {
            for (int r = min_r; r <= max_r; ++r) {
                if (opponent_stones.test(Coord{static_cast<uint8_t>(r), static_cast<uint8_t>(c)})) {
                    hit = true;
                    break;
                }
            }
        }
        if (hit) {
            ++blocked;
        }
    }

    return blocked;
}

ProblemPolarity PolarityForDefenderAndPlayer(Color defender_color, Color to_play) noexcept {
    return (defender_color == to_play) ? ProblemPolarity::kLive : ProblemPolarity::kKill;
}

BitMask361 SynthesizeLocalTargetZone(
    const BoardTopology& topology,
    Color defender_color,
    const BitMask361& original_target_stones) {
    BitMask361 zone = original_target_stones |
                      ChainLibertiesMask(original_target_stones, topology.board);

    for (const EmptyRegionTopology& region : topology.empty_regions) {
        if (region.is_open_exterior) {
            continue;
        }
        const BitMask361& same_border = (defender_color == Color::kBlack)
                                            ? region.bordering_black_stones
                                            : region.bordering_white_stones;
        if (!(same_border & original_target_stones).empty()) {
            zone = zone | region.points;
        }
    }

    // Include small completely trapped opponent throw-in / cutting chains bordering the local zone
    const Color attacker_color = OppositeColor(defender_color);
    for (const ChainTopology& ch : topology.chains) {
        if (ch.color != attacker_color) {
            continue;
        }
        const uint32_t ext_libs = (ch.liberties & topology.open_exterior_empty).count();
        if (ext_libs == 0U && ch.stone_count <= 8U && ch.liberty_count <= 3U &&
            !(OrthogonalNeighbors(ch.stones) & zone).empty()) {
            zone = zone | ch.stones | ch.liberties;
        }
    }

    return SanitizeMask(zone);
}

Expected<void, TopologyError> CheckExplicitPolarityAgainstDefender(
    ProblemPolarity requested_polarity,
    Color defender_color,
    Color to_play) {
    if (requested_polarity == ProblemPolarity::kAuto) {
        return {};
    }
    const ProblemPolarity implied = PolarityForDefenderAndPlayer(defender_color, to_play);
    if (requested_polarity != implied) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kExplicitPolarityContradiction,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "polarity",
            "Explicit polarity contradicts target defender_color and problem to_play."));
    }
    return {};
}

} // namespace

const ChainTopology* BoardTopology::chain_at(uint16_t idx) const noexcept {
    if (idx >= kBoardIntersections) {
        return nullptr;
    }
    const int16_t id = chain_id_at[idx];
    return (id >= 0) ? &chains[static_cast<std::size_t>(id)] : nullptr;
}

const ChainTopology* BoardTopology::chain_at(Coord coord) const noexcept {
    if (!coord.is_valid(kDefaultBoardSize)) {
        return nullptr;
    }
    return chain_at(MoveOrPass::from_coord(coord).index);
}

const EmptyRegionTopology* BoardTopology::empty_region_at(uint16_t idx) const noexcept {
    if (idx >= kBoardIntersections) {
        return nullptr;
    }
    const int16_t id = empty_region_id_at[idx];
    return (id >= 0) ? &empty_regions[static_cast<std::size_t>(id)] : nullptr;
}

const EmptyRegionTopology* BoardTopology::empty_region_at(Coord coord) const noexcept {
    if (!coord.is_valid(kDefaultBoardSize)) {
        return nullptr;
    }
    return empty_region_at(MoveOrPass::from_coord(coord).index);
}

const TacticalGroupTopology* BoardTopology::tactical_group_at(uint16_t idx) const noexcept {
    if (idx >= kBoardIntersections) {
        return nullptr;
    }
    const int16_t id = tactical_group_id_at[idx];
    return (id >= 0) ? &tactical_groups[static_cast<std::size_t>(id)] : nullptr;
}

const TacticalGroupTopology* BoardTopology::tactical_group_at(Coord coord) const noexcept {
    if (!coord.is_valid(kDefaultBoardSize)) {
        return nullptr;
    }
    return tactical_group_at(MoveOrPass::from_coord(coord).index);
}

Expected<BoardTopology, TopologyError> AnalyzeBoardTopology(const BoardState& board) {
    if (auto val = ValidateBoardState(board); !val) {
        return tl::unexpected(FromBoardError(val.error(), TopologyErrorCode::kInvalidBoardState));
    }

    BoardTopology topo;
    topo.board = board;
    SyncPositionHash(topo.board);
    topo.chain_id_at.fill(-1);
    topo.empty_region_id_at.fill(-1);
    topo.tactical_group_id_at.fill(-1);

    const BitMask361 black = SanitizeMask(topo.board.black_stones);
    const BitMask361 white = SanitizeMask(topo.board.white_stones);
    const BitMask361 empty = ~(black | white);

    // 1. Extract connected stone chains in ascending anchor order
    BitMask361 remaining_stones = black | white;
    while (!remaining_stones.empty()) {
        const uint16_t anchor = FirstPointIndex(remaining_stones);
        const Color color = black.test(anchor) ? Color::kBlack : Color::kWhite;
        const BitMask361& domain = (color == Color::kBlack) ? black : white;
        const BitMask361& opp_domain = (color == Color::kBlack) ? white : black;

        ChainTopology ch;
        ch.chain_id = static_cast<uint16_t>(topo.chains.size());
        ch.anchor_index = anchor;
        ch.color = color;
        ch.stones = FloodFillComponent(SinglePointMask(anchor), domain);
        ch.stone_count = ch.stones.count();
        const BitMask361 nbrs = OrthogonalNeighbors(ch.stones);
        ch.liberties = nbrs & empty;
        ch.liberty_count = ch.liberties.count();
        ch.adjacent_opponent_stones = nbrs & opp_domain;
        ComputeBoundingBox(ch.stones, ch.min_row, ch.max_row, ch.min_col, ch.max_col);
        ch.touches_board_edge = (ch.min_row == 0U || ch.max_row == kDefaultBoardSize - 1U ||
                                 ch.min_col == 0U || ch.max_col == kDefaultBoardSize - 1U);

        ForEachPoint(ch.stones, [&](uint16_t idx) {
            topo.chain_id_at[idx] = static_cast<int16_t>(ch.chain_id);
        });
        topo.chains.push_back(std::move(ch));
        remaining_stones = remaining_stones & ~topo.chains.back().stones;
    }

    // 2. Extract connected empty regions in ascending anchor order
    BitMask361 remaining_empty = empty;
    while (!remaining_empty.empty()) {
        const uint16_t anchor = FirstPointIndex(remaining_empty);
        EmptyRegionTopology reg;
        reg.region_id = static_cast<uint16_t>(topo.empty_regions.size());
        reg.anchor_index = anchor;
        reg.points = FloodFillComponent(SinglePointMask(anchor), empty);
        reg.point_count = reg.points.count();
        const BitMask361 nbrs = OrthogonalNeighbors(reg.points);
        reg.bordering_black_stones = nbrs & black;
        reg.bordering_white_stones = nbrs & white;
        ForEachPoint(reg.bordering_black_stones, [&](uint16_t idx) {
            const uint16_t cid = static_cast<uint16_t>(topo.chain_id_at[idx]);
            PushUniqueSorted(reg.bordering_black_chain_ids, cid);
        });
        ForEachPoint(reg.bordering_white_stones, [&](uint16_t idx) {
            const uint16_t cid = static_cast<uint16_t>(topo.chain_id_at[idx]);
            PushUniqueSorted(reg.bordering_white_chain_ids, cid);
        });
        std::sort(reg.bordering_black_chain_ids.begin(), reg.bordering_black_chain_ids.end());
        std::sort(reg.bordering_white_chain_ids.begin(), reg.bordering_white_chain_ids.end());
        reg.enclosed_by_black_only =
            !reg.bordering_black_stones.empty() && reg.bordering_white_stones.empty();
        reg.enclosed_by_white_only =
            !reg.bordering_white_stones.empty() && reg.bordering_black_stones.empty();
        reg.is_open_exterior = (reg.point_count >= kOpenExteriorEmptyThreshold);
        if (reg.is_open_exterior) {
            topo.open_exterior_empty = topo.open_exterior_empty | reg.points;
        }

        ForEachPoint(reg.points, [&](uint16_t idx) {
            topo.empty_region_id_at[idx] = static_cast<int16_t>(reg.region_id);
        });
        topo.empty_regions.push_back(std::move(reg));
        remaining_empty = remaining_empty & ~topo.empty_regions.back().points;
    }

    // 3. Populate chain adjacencies to opponent chains and empty regions
    for (ChainTopology& ch : topo.chains) {
        ForEachPoint(ch.adjacent_opponent_stones, [&](uint16_t idx) {
            PushUniqueSorted(
                ch.adjacent_opponent_chain_ids,
                static_cast<uint16_t>(topo.chain_id_at[idx]));
        });
        ForEachPoint(ch.liberties, [&](uint16_t idx) {
            PushUniqueSorted(
                ch.adjacent_empty_region_ids,
                static_cast<uint16_t>(topo.empty_region_id_at[idx]));
        });
        std::sort(ch.adjacent_opponent_chain_ids.begin(), ch.adjacent_opponent_chain_ids.end());
        std::sort(ch.adjacent_empty_region_ids.begin(), ch.adjacent_empty_region_ids.end());
    }

    // 4. Cluster same-color chains into tactical groups
    const std::size_t num_chains = topo.chains.size();
    UnionFind uf(num_chains);

    for (const EmptyRegionTopology& reg : topo.empty_regions) {
        if (reg.is_open_exterior) {
            continue;
        }
        if ((reg.enclosed_by_black_only && reg.point_count <= 12U) ||
            (!reg.bordering_black_chain_ids.empty() && reg.point_count <= 3U)) {
            for (std::size_t i = 1; i < reg.bordering_black_chain_ids.size(); ++i) {
                uf.unite(reg.bordering_black_chain_ids[0], reg.bordering_black_chain_ids[i]);
            }
        }
        if ((reg.enclosed_by_white_only && reg.point_count <= 12U) ||
            (!reg.bordering_white_chain_ids.empty() && reg.point_count <= 3U)) {
            for (std::size_t i = 1; i < reg.bordering_white_chain_ids.size(); ++i) {
                uf.unite(reg.bordering_white_chain_ids[0], reg.bordering_white_chain_ids[i]);
            }
        }
    }

    for (std::size_t i = 0; i < num_chains; ++i) {
        for (std::size_t j = i + 1U; j < num_chains; ++j) {
            const ChainTopology& a = topo.chains[i];
            const ChainTopology& b = topo.chains[j];
            if (a.color != b.color) {
                continue;
            }
            if (!(a.liberties & b.liberties).empty()) {
                uf.unite(i, j);
                continue;
            }
            const BitMask361& opp = (a.color == Color::kBlack) ? white : black;
            if (HasUncutDiagonalConnection(a, b, opp)) {
                uf.unite(i, j);
                continue;
            }
            const uint32_t a_ext = (a.liberties & topo.open_exterior_empty).count();
            const uint32_t b_ext = (b.liberties & topo.open_exterior_empty).count();
            if (a_ext <= 2U && b_ext <= 2U && MinManhattanDistance(a.stones, b.stones) <= 3U) {
                bool shares_opp = false;
                for (const uint16_t opp_id : a.adjacent_opponent_chain_ids) {
                    if (std::binary_search(
                            b.adjacent_opponent_chain_ids.begin(),
                            b.adjacent_opponent_chain_ids.end(),
                            opp_id)) {
                        shares_opp = true;
                        break;
                    }
                }
                if (shares_opp) {
                    uf.unite(i, j);
                }
            }
        }
    }

    std::vector<std::size_t> root_to_group(num_chains, num_chains);
    for (std::size_t i = 0; i < num_chains; ++i) {
        const std::size_t root = uf.find(i);
        if (root_to_group[root] == num_chains) {
            root_to_group[root] = topo.tactical_groups.size();
            TacticalGroupTopology group;
            group.group_id = static_cast<uint16_t>(root_to_group[root]);
            group.anchor_index = topo.chains[i].anchor_index;
            group.color = topo.chains[i].color;
            topo.tactical_groups.push_back(std::move(group));
        }
        TacticalGroupTopology& group = topo.tactical_groups[root_to_group[root]];
        group.chain_ids.push_back(static_cast<uint16_t>(i));
        group.stones = group.stones | topo.chains[i].stones;
        group.liberties = group.liberties | topo.chains[i].liberties;
        if (topo.chains[i].anchor_index < group.anchor_index) {
            group.anchor_index = topo.chains[i].anchor_index;
        }
    }

    for (TacticalGroupTopology& group : topo.tactical_groups) {
        group.total_liberties = group.liberties.count();
        group.exterior_liberties = (group.liberties & topo.open_exterior_empty).count();
        ComputeBoundingBox(group.stones, group.min_row, group.max_row, group.min_col, group.max_col);
        const BitMask361& opp_stones = (group.color == Color::kBlack) ? white : black;
        group.blocked_directions = ComputeBlockedDirections(group, opp_stones);

        BitMask361 nearby_opp_stones;
        BitMask361 nearby_opp_ext_libs;
        for (const ChainTopology& ch : topo.chains) {
            if (ch.color != OppositeColor(group.color)) {
                continue;
            }
            if (MinManhattanDistance(group.stones, ch.stones) <= 4U) {
                nearby_opp_stones = nearby_opp_stones | ch.stones;
                nearby_opp_ext_libs = nearby_opp_ext_libs | (ch.liberties & topo.open_exterior_empty);
            }
        }
        const uint32_t opp_ext_libs = nearby_opp_ext_libs.count();
        const bool has_nearby_opp = !nearby_opp_stones.empty();
        const bool sealed_inside =
            has_nearby_opp && !topo.open_exterior_empty.empty() && group.exterior_liberties == 0U;
        const bool semi_open_enclosed =
            has_nearby_opp &&
            group.blocked_directions == 4U &&
            group.exterior_liberties <= 3U &&
            opp_ext_libs >= group.exterior_liberties + 3U &&
            opp_ext_libs >= 5U;
        const bool tight_corner_semeai =
            has_nearby_opp &&
            !(group.stones & OrthogonalNeighbors(nearby_opp_stones)).empty() &&
            group.blocked_directions >= 3U &&
            group.exterior_liberties <= 1U &&
            group.total_liberties <= 3U;
        group.is_enclosed_target_candidate =
            sealed_inside || semi_open_enclosed || tight_corner_semeai;

        ForEachPoint(group.stones, [&](uint16_t idx) {
            topo.tactical_group_id_at[idx] = static_cast<int16_t>(group.group_id);
        });
    }

    return topo;
}

Expected<ResolvedTarget, TopologyError> ResolveProblemTargetFromTopology(
    const TsumegoProblem& problem,
    const BoardTopology& topo) {
    if (problem.target_coord.has_value()) {
        if (!problem.target_coord->is_valid(kDefaultBoardSize)) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kInvalidTargetCoord,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_coord",
                "target_coord is outside 19x19 board bounds."));
        }
        if (StoneAt(topo.board, *problem.target_coord) == Color::kEmpty) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kEmptyTargetCoord,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_coord",
                "target_coord points to an empty intersection (must contain a stone)."));
        }
    }

    if (problem.target_zone.has_value()) {
        if (HasOutOfRangeBits(*problem.target_zone)) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kInvalidTargetZone,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_zone",
                "target_zone contains out-of-range bits at indices >= 361."));
        }
        if (problem.target_zone->empty()) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kInvalidTargetZone,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_zone",
                "Explicit target_zone must not be empty."));
        }
    }

    ResolvedTarget resolved;
    resolved.survival_semantics = problem.survival_semantics;
    resolved.target_coord = problem.target_coord;
    resolved.explicit_target_zone = problem.target_zone.has_value();

    // Mode A: explicit target_coord (with optional target_zone requiring joint overlap with target chain)
    if (problem.target_coord.has_value()) {
        const ChainTopology* target_chain = topo.chain_at(*problem.target_coord);
        if (target_chain == nullptr) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kEmptyTargetCoord,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_coord",
                "target_coord does not resolve to an occupied chain."));
        }
        if (problem.target_zone.has_value() &&
            (target_chain->stones & *problem.target_zone).empty()) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kDisjointTargetCoordAndZone,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "target_zone",
                "Joint target_coord chain and target_zone do not intersect."));
        }
        if (auto pol_ok = CheckExplicitPolarityAgainstDefender(
                problem.polarity, target_chain->color, problem.to_play);
            !pol_ok) {
            return tl::unexpected(std::move(pol_ok.error()));
        }

        resolved.defender_color = target_chain->color;
        resolved.attacker_color = OppositeColor(target_chain->color);
        resolved.resolved_polarity =
            PolarityForDefenderAndPlayer(target_chain->color, problem.to_play);
        resolved.original_target_chain_masks = {target_chain->stones};
        resolved.original_target_stones = target_chain->stones;
        resolved.target_zone = problem.target_zone.has_value()
                                   ? SanitizeMask(*problem.target_zone)
                                   : SynthesizeLocalTargetZone(
                                         topo, resolved.defender_color, resolved.original_target_stones);
        return resolved;
    }

    // Mode B: target_zone supplied without target_coord
    if (problem.target_zone.has_value()) {
        const BitMask361 zone = SanitizeMask(*problem.target_zone);
        std::vector<uint16_t> black_groups;
        std::vector<uint16_t> white_groups;
        std::vector<uint16_t> enclosed_groups;
        for (const TacticalGroupTopology& g : topo.tactical_groups) {
            if ((g.stones & zone).empty()) {
                continue;
            }
            if (g.color == Color::kBlack) {
                black_groups.push_back(g.group_id);
            } else {
                white_groups.push_back(g.group_id);
            }
            if (g.is_enclosed_target_candidate) {
                enclosed_groups.push_back(g.group_id);
            }
        }

        if (black_groups.empty() && white_groups.empty()) {
            if (problem.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
                return tl::unexpected(MakeTopologyError(
                    TopologyErrorCode::kMissingOriginalChainForKeepSemantics,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "target_zone",
                    "kKeepOriginalChain requires at least one original target stone in target_zone."));
            }
            if (problem.polarity == ProblemPolarity::kAuto) {
                return tl::unexpected(MakeTopologyError(
                    TopologyErrorCode::kAmbiguousTargetOrPolarity,
                    StopReason::kAmbiguousGoal,
                    HistoryAssumption::kFreshSetup,
                    "target_zone",
                    "target_zone contains no stones and kAuto cannot determine defender color."));
            }
            resolved.defender_color = (problem.polarity == ProblemPolarity::kLive)
                                          ? problem.to_play
                                          : OppositeColor(problem.to_play);
            resolved.attacker_color = OppositeColor(resolved.defender_color);
            resolved.resolved_polarity = problem.polarity;
            resolved.target_zone = zone;
            return resolved;
        }

        std::optional<uint16_t> chosen_group_id;
        if (black_groups.empty() || white_groups.empty()) {
            const std::vector<uint16_t>& only_color_groups =
                !black_groups.empty() ? black_groups : white_groups;
            const Color single_color = !black_groups.empty() ? Color::kBlack : Color::kWhite;
            if (auto pol_ok = CheckExplicitPolarityAgainstDefender(
                    problem.polarity, single_color, problem.to_play);
                !pol_ok) {
                return tl::unexpected(std::move(pol_ok.error()));
            }
            if (only_color_groups.size() > 1U) {
                return tl::unexpected(MakeTopologyError(
                    TopologyErrorCode::kAmbiguousTargetOrPolarity,
                    StopReason::kAmbiguousGoal,
                    HistoryAssumption::kFreshSetup,
                    "target_zone",
                    "target_zone contains multiple unrelated groups of the same color."));
            }
            chosen_group_id = only_color_groups[0];
        } else {
            // Confirm unique attacked target object in target_zone first, regardless of explicit polarity
            if (enclosed_groups.size() != 1U) {
                return tl::unexpected(MakeTopologyError(
                    TopologyErrorCode::kAmbiguousTargetOrPolarity,
                    StopReason::kAmbiguousGoal,
                    HistoryAssumption::kFreshSetup,
                    "target_zone",
                    "target_zone contains both colors without a unique enclosed target."));
            }
            const TacticalGroupTopology& candidate = topo.tactical_groups[enclosed_groups[0]];
            const std::vector<uint16_t>& same_color_groups =
                (candidate.color == Color::kBlack) ? black_groups : white_groups;
            if (same_color_groups.size() != 1U) {
                return tl::unexpected(MakeTopologyError(
                    TopologyErrorCode::kAmbiguousTargetOrPolarity,
                    StopReason::kAmbiguousGoal,
                    HistoryAssumption::kFreshSetup,
                    "target_zone",
                    "target_zone contains unrelated groups sharing the target color."));
            }
            if (auto pol_ok = CheckExplicitPolarityAgainstDefender(
                    problem.polarity, candidate.color, problem.to_play);
                !pol_ok) {
                return tl::unexpected(std::move(pol_ok.error()));
            }
            chosen_group_id = candidate.group_id;
        }

        const TacticalGroupTopology& chosen = topo.tactical_groups[*chosen_group_id];
        resolved.defender_color = chosen.color;
        resolved.attacker_color = OppositeColor(chosen.color);
        resolved.resolved_polarity = PolarityForDefenderAndPlayer(chosen.color, problem.to_play);
        for (const uint16_t cid : chosen.chain_ids) {
            const ChainTopology& ch = topo.chains[cid];
            if (!(ch.stones & zone).empty()) {
                resolved.original_target_chain_masks.push_back(ch.stones);
                resolved.original_target_stones = resolved.original_target_stones | ch.stones;
            }
        }
        resolved.target_zone = zone;
        return resolved;
    }

    // Mode C: Neither target_coord nor target_zone specified -> confirm unique enclosed target first
    if (topo.chains.empty() &&
        problem.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kMissingOriginalChainForKeepSemantics,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "target_coord",
            "kKeepOriginalChain requires an original target stone on the board."));
    }

    std::vector<uint16_t> enclosed_all;
    for (const TacticalGroupTopology& g : topo.tactical_groups) {
        if (g.is_enclosed_target_candidate) {
            enclosed_all.push_back(g.group_id);
        }
    }

    if (enclosed_all.size() != 1U) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kAmbiguousTargetOrPolarity,
            StopReason::kAmbiguousGoal,
            HistoryAssumption::kFreshSetup,
            "polarity",
            enclosed_all.empty()
                ? "Cannot identify a unique enclosed target group on the board without target_coord."
                : "Detected multiple enclosed candidate groups (possible semeai or multi-target)."));
    }

    const TacticalGroupTopology& chosen = topo.tactical_groups[enclosed_all[0]];
    if (auto pol_ok = CheckExplicitPolarityAgainstDefender(
            problem.polarity, chosen.color, problem.to_play);
        !pol_ok) {
        return tl::unexpected(std::move(pol_ok.error()));
    }
    resolved.defender_color = chosen.color;
    resolved.attacker_color = OppositeColor(chosen.color);
    resolved.resolved_polarity = PolarityForDefenderAndPlayer(chosen.color, problem.to_play);
    for (const uint16_t cid : chosen.chain_ids) {
        const ChainTopology& ch = topo.chains[cid];
        resolved.original_target_chain_masks.push_back(ch.stones);
        resolved.original_target_stones = resolved.original_target_stones | ch.stones;
    }
    resolved.target_zone =
        SynthesizeLocalTargetZone(topo, resolved.defender_color, resolved.original_target_stones);
    return resolved;
}

Expected<ResolvedTarget, TopologyError> ResolveProblemTarget(const TsumegoProblem& problem) {
    TopologyError enum_err;
    if (!IsValidEnumValues(problem, enum_err)) {
        return tl::unexpected(std::move(enum_err));
    }

    auto topo_res = AnalyzeBoardTopology(problem.initial_board);
    if (!topo_res) {
        return tl::unexpected(std::move(topo_res.error()));
    }
    return ResolveProblemTargetFromTopology(problem, *topo_res);
}

Expected<SurvivalTracker, TopologyError> SurvivalTracker::create(
    BoardHistory root_history,
    const ResolvedTarget& target) {
    if (target.defender_color != Color::kBlack && target.defender_color != Color::kWhite) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kInvalidPlayerColor,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "defender_color",
            "ResolvedTarget::defender_color must be kBlack or kWhite."));
    }
    if (target.attacker_color != OppositeColor(target.defender_color)) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kInvalidPlayerColor,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "attacker_color",
            "ResolvedTarget::attacker_color must oppose defender_color."));
    }
    if (target.resolved_polarity !=
        PolarityForDefenderAndPlayer(target.defender_color, root_history.to_play())) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kExplicitPolarityContradiction,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "polarity",
            "ResolvedTarget::resolved_polarity conflicts with root_history.to_play() and defender_color."));
    }
    if (HasOutOfRangeBits(target.target_zone) || target.target_zone.empty()) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kInvalidTargetZone,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "target_zone",
            "ResolvedTarget::target_zone must be non-empty and within 19x19 bounds."));
    }
    if (target.survival_semantics == SurvivalSemantics::kKeepOriginalChain &&
        target.original_target_chain_masks.empty()) {
        return tl::unexpected(MakeTopologyError(
            TopologyErrorCode::kMissingOriginalChainForKeepSemantics,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "original_target_chain_masks",
            "kKeepOriginalChain requires non-empty original_target_chain_masks."));
    }

    const BoardState& root_board = root_history.board();
    const BitMask361& root_def_stones = (target.defender_color == Color::kBlack)
                                            ? root_board.black_stones
                                            : root_board.white_stones;
    BitMask361 union_masks;
    for (const BitMask361& m : target.original_target_chain_masks) {
        if (HasOutOfRangeBits(m) || m.empty()) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kInvalidTargetCoord,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "original_target_chain_masks",
                "Original target chain mask must be non-empty and within 19x19 bounds."));
        }
        const uint16_t anchor = FirstPointIndex(m);
        if (!root_def_stones.test(anchor) ||
            FloodFillComponent(SinglePointMask(anchor), root_def_stones) != m) {
            return tl::unexpected(MakeTopologyError(
                TopologyErrorCode::kInvalidTargetCoord,
                StopReason::kInvalidProblemConfig,
                HistoryAssumption::kFreshSetup,
                "original_target_chain_masks",
                "Original target chain mask does not match a connected defender chain on root_history.board()."));
        }
        union_masks = union_masks | m;
    }

    ResolvedTarget normalized = target;
    normalized.original_target_stones = union_masks;
    normalized.target_zone = SanitizeMask(target.target_zone);

    return SurvivalTracker(std::move(root_history), std::move(normalized), union_masks);
}

Expected<MoveTransition, TopologyError> SurvivalTracker::play(MoveOrPass move) {
    return play(ColoredMove{.color = history_.to_play(), .move = move});
}

Expected<MoveTransition, TopologyError> SurvivalTracker::play(Color player, MoveOrPass move) {
    return play(ColoredMove{.color = player, .move = move});
}

Expected<MoveTransition, TopologyError> SurvivalTracker::play(ColoredMove colored_move) {
    auto trans = history_.play(colored_move);
    if (!trans) {
        return tl::unexpected(TopologyError{
            .code = TopologyErrorCode::kIllegalMove,
            .stop_reason = StopReason::kInvalidProblemConfig,
            .history_assumption = HistoryAssumption::kFreshSetup,
            .detail = std::move(trans.error().detail),
        });
    }

    surviving_original_stones_ = surviving_original_stones_ & ~trans->captured_stones;
    zone_spawned_defender_stones_ = zone_spawned_defender_stones_ & ~trans->captured_stones;

    if (colored_move.color == target_.defender_color && !colored_move.move.is_pass()) {
        const Coord c = colored_move.move.to_coord();
        if (target_.target_zone.test(c)) {
            zone_spawned_defender_stones_.set(c);
        }
    }

    return std::move(*trans);
}

SurvivalSnapshot SurvivalTracker::snapshot() const {
    SurvivalSnapshot snap;
    snap.defender_color = target_.defender_color;
    snap.survival_semantics = target_.survival_semantics;
    snap.target_zone = target_.target_zone;
    snap.original_target_stones = target_.original_target_stones;
    snap.surviving_original_stones = surviving_original_stones_;
    snap.captured_original_stones =
        target_.original_target_stones & ~surviving_original_stones_;

    const BitMask361& current_board_def = (target_.defender_color == Color::kBlack)
                                              ? board().black_stones
                                              : board().white_stones;
    const BitMask361 current_def = SanitizeMask(current_board_def);
    snap.reoccupied_original_coords =
        (current_def & target_.original_target_stones) & ~surviving_original_stones_;

    snap.total_original_chain_count =
        static_cast<uint32_t>(target_.original_target_chain_masks.size());
    for (const BitMask361& orig_chain : target_.original_target_chain_masks) {
        if (!(orig_chain & surviving_original_stones_).empty()) {
            ++snap.surviving_original_chain_count;
        }
    }
    snap.all_original_chains_captured =
        (snap.total_original_chain_count > 0U && surviving_original_stones_.empty());
    snap.all_original_chains_surviving =
        (snap.total_original_chain_count > 0U &&
         surviving_original_stones_ == target_.original_target_stones);

    // Extract connected current defender chains once in ascending anchor order
    BitMask361 remaining = current_def;
    const BitMask361 zone_seeds = surviving_original_stones_ | zone_spawned_defender_stones_;
    while (!remaining.empty()) {
        const uint16_t anchor = FirstPointIndex(remaining);
        const BitMask361 chain = FloodFillComponent(SinglePointMask(anchor), current_def);
        remaining = remaining & ~chain;

        if (!(chain & surviving_original_stones_).empty()) {
            snap.current_original_carrier_chains.push_back(chain);
            snap.current_original_carrier_stones = snap.current_original_carrier_stones | chain;
        }
        if (!(chain & target_.target_zone).empty() && !(chain & zone_seeds).empty()) {
            snap.attributed_zone_witness_chains.push_back(chain);
            snap.attributed_zone_witness_stones = snap.attributed_zone_witness_stones | chain;
        }
    }

    snap.in_zone_witness_coords = snap.attributed_zone_witness_stones & target_.target_zone;
    snap.unattributed_defender_stones_in_zone =
        (current_def & target_.target_zone) & ~snap.in_zone_witness_coords;

    if (target_.survival_semantics == SurvivalSemantics::kKeepOriginalChain) {
        snap.active_witness_chains = snap.current_original_carrier_chains;
        snap.active_witness_stones = snap.current_original_carrier_stones;
    } else {
        snap.active_witness_chains = snap.attributed_zone_witness_chains;
        snap.active_witness_stones = snap.attributed_zone_witness_stones;
    }

    return snap;
}

Expected<ResolvedProblemContext, TopologyError> AnalyzeProblemF1(const TsumegoProblem& problem) {
    auto history_res = ResolveProblemHistory(problem);

    TopologyError enum_err;
    std::optional<BoardTopology> topo_opt;
    std::optional<TopologyError> target_err;
    std::optional<ResolvedTarget> target_opt;

    if (!IsValidEnumValues(problem, enum_err)) {
        target_err = std::move(enum_err);
    } else {
        const BoardState& effective_board =
            history_res.has_value() ? history_res->history.board() : problem.initial_board;
        auto topo_res = AnalyzeBoardTopology(effective_board);
        if (!topo_res) {
            target_err = std::move(topo_res.error());
        } else {
            topo_opt.emplace(std::move(*topo_res));
            auto t_res = ResolveProblemTargetFromTopology(problem, *topo_opt);
            if (!t_res) {
                target_err = std::move(t_res.error());
            } else {
                target_opt.emplace(std::move(*t_res));
            }
        }
    }

    if (!history_res && target_err.has_value()) {
        if (StopReasonPriority(history_res.error().stop_reason) >=
            StopReasonPriority(target_err->stop_reason)) {
            return tl::unexpected(FromHistoryError(history_res.error()));
        }
        target_err->history_assumption = history_res.error().history_assumption;
        return tl::unexpected(std::move(*target_err));
    }
    if (!history_res) {
        return tl::unexpected(FromHistoryError(history_res.error()));
    }
    if (target_err.has_value()) {
        target_err->history_assumption = history_res->history_assumption;
        return tl::unexpected(std::move(*target_err));
    }

    auto tracker_res = SurvivalTracker::create(history_res->history, *target_opt);
    if (!tracker_res) {
        TopologyError err = std::move(tracker_res.error());
        err.history_assumption = history_res->history_assumption;
        return tl::unexpected(std::move(err));
    }

    return ResolvedProblemContext{
        .topology = std::move(*topo_opt),
        .target = std::move(*target_opt),
        .survival_tracker = std::move(*tracker_res),
        .history = std::move(*history_res),
    };
}

} // namespace tsumego::v1
