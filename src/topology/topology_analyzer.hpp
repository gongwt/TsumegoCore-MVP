#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

inline constexpr uint32_t kOpenExteriorEmptyThreshold = 25U;

enum class TopologyErrorCode : uint8_t {
    kInvalidBoardState                   = 1,
    kInvalidPlayerColor                  = 2,
    kInvalidEnumValue                    = 3,
    kInvalidAcceptableStatuses         = 4,
    kInvalidTargetCoord                  = 5,
    kEmptyTargetCoord                    = 6,
    kInvalidTargetZone                   = 7,
    kDisjointTargetCoordAndZone          = 8,
    kExplicitPolarityContradiction       = 9,
    kMissingOriginalChainForKeepSemantics = 10,
    kAmbiguousTargetOrPolarity           = 11,
    kHistoryError                        = 12,
    kIllegalMove                         = 13,
};

struct TopologyError {
    TopologyErrorCode code = TopologyErrorCode::kInvalidBoardState;
    StopReason stop_reason = StopReason::kInvalidProblemConfig;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    ErrorDetail detail;
};

struct ChainTopology {
    uint16_t chain_id = 0;
    uint16_t anchor_index = kPassMoveIndex;
    Color color = Color::kEmpty;
    BitMask361 stones;
    uint32_t stone_count = 0;
    BitMask361 liberties;
    uint32_t liberty_count = 0;
    BitMask361 adjacent_opponent_stones;
    std::vector<uint16_t> adjacent_opponent_chain_ids;
    std::vector<uint16_t> adjacent_empty_region_ids;
    uint8_t min_row = 0;
    uint8_t max_row = 0;
    uint8_t min_col = 0;
    uint8_t max_col = 0;
    bool touches_board_edge = false;
};

struct EmptyRegionTopology {
    uint16_t region_id = 0;
    uint16_t anchor_index = kPassMoveIndex;
    BitMask361 points;
    uint32_t point_count = 0;
    BitMask361 bordering_black_stones;
    BitMask361 bordering_white_stones;
    std::vector<uint16_t> bordering_black_chain_ids;
    std::vector<uint16_t> bordering_white_chain_ids;
    bool enclosed_by_black_only = false;
    bool enclosed_by_white_only = false;
    bool is_open_exterior = false;
};

struct TacticalGroupTopology {
    uint16_t group_id = 0;
    uint16_t anchor_index = kPassMoveIndex;
    Color color = Color::kEmpty;
    std::vector<uint16_t> chain_ids;
    BitMask361 stones;
    BitMask361 liberties;
    uint32_t total_liberties = 0;
    uint32_t exterior_liberties = 0;
    uint8_t min_row = 0;
    uint8_t max_row = 0;
    uint8_t min_col = 0;
    uint8_t max_col = 0;
    uint8_t blocked_directions = 0;
    bool is_enclosed_target_candidate = false;
};

struct BoardTopology {
    BoardState board;
    BitMask361 open_exterior_empty;
    std::vector<ChainTopology> chains;
    std::vector<EmptyRegionTopology> empty_regions;
    std::vector<TacticalGroupTopology> tactical_groups;
    std::array<int16_t, kBoardIntersections> chain_id_at{};
    std::array<int16_t, kBoardIntersections> empty_region_id_at{};
    std::array<int16_t, kBoardIntersections> tactical_group_id_at{};

    [[nodiscard]] const ChainTopology* chain_at(uint16_t idx) const noexcept;
    [[nodiscard]] const ChainTopology* chain_at(Coord coord) const noexcept;
    [[nodiscard]] const EmptyRegionTopology* empty_region_at(uint16_t idx) const noexcept;
    [[nodiscard]] const EmptyRegionTopology* empty_region_at(Coord coord) const noexcept;
    [[nodiscard]] const TacticalGroupTopology* tactical_group_at(uint16_t idx) const noexcept;
    [[nodiscard]] const TacticalGroupTopology* tactical_group_at(Coord coord) const noexcept;
};

struct ResolvedTarget {
    Color defender_color = Color::kBlack;
    Color attacker_color = Color::kWhite;
    ProblemPolarity resolved_polarity = ProblemPolarity::kLive;
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    std::optional<Coord> target_coord;
    bool explicit_target_zone = false;
    BitMask361 target_zone;
    std::vector<BitMask361> original_target_chain_masks;
    BitMask361 original_target_stones;
};

struct SurvivalSnapshot {
    Color defender_color = Color::kBlack;
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    BitMask361 target_zone;
    BitMask361 original_target_stones;
    BitMask361 surviving_original_stones;
    BitMask361 captured_original_stones;
    BitMask361 reoccupied_original_coords;
    uint32_t total_original_chain_count = 0;
    uint32_t surviving_original_chain_count = 0;
    bool all_original_chains_captured = false;
    bool all_original_chains_surviving = false;
    std::vector<BitMask361> current_original_carrier_chains;
    BitMask361 current_original_carrier_stones;
    std::vector<BitMask361> attributed_zone_witness_chains;
    BitMask361 attributed_zone_witness_stones;
    BitMask361 in_zone_witness_coords;
    BitMask361 unattributed_defender_stones_in_zone;
    std::vector<BitMask361> active_witness_chains;
    BitMask361 active_witness_stones;
};

/// Tracks target survival across unframed legal moves under `kKeepOriginalChain` or `kLiveInZone`.
/// Backed directly by `BoardHistory` so `simple_ko_point` and `chinese-ogs` PSK superko are enforced
/// consistently on every transition. Under `kKeepOriginalChain`, original stone identity is strictly
/// monotonic: once captured, re-occupying the same intersection creates a NEW chain. Under `kLiveInZone`,
/// unrelated pre-existing alive defender groups are excluded unless joined by target-zone play.
class SurvivalTracker {
public:
    [[nodiscard]] static Expected<SurvivalTracker, TopologyError> create(
        BoardHistory root_history,
        const ResolvedTarget& target);

    [[nodiscard]] const BoardState& board() const noexcept { return history_.board(); }
    [[nodiscard]] const BoardHistory& history() const noexcept { return history_; }
    [[nodiscard]] Color to_play() const noexcept { return history_.to_play(); }
    [[nodiscard]] bool is_legal(MoveOrPass move) const noexcept { return history_.is_legal(move); }
    [[nodiscard]] const ResolvedTarget& target() const noexcept { return target_; }
    [[nodiscard]] BitMask361 surviving_original_stones() const noexcept {
        return surviving_original_stones_;
    }

    [[nodiscard]] Expected<MoveTransition, TopologyError> play(MoveOrPass move);
    [[nodiscard]] Expected<MoveTransition, TopologyError> play(Color player, MoveOrPass move);
    [[nodiscard]] Expected<MoveTransition, TopologyError> play(ColoredMove colored_move);
    [[nodiscard]] SurvivalSnapshot snapshot() const;

private:
    SurvivalTracker(
        BoardHistory root_history,
        ResolvedTarget target,
        BitMask361 surviving_original_stones) noexcept
        : history_(std::move(root_history)),
          target_(std::move(target)),
          surviving_original_stones_(surviving_original_stones) {}

    BoardHistory history_;
    ResolvedTarget target_;
    BitMask361 surviving_original_stones_;
    BitMask361 zone_spawned_defender_stones_;
};

struct ResolvedProblemContext {
    BoardTopology topology;
    ResolvedTarget target;
    SurvivalTracker survival_tracker;
    ResolvedProblemHistory history;
};

/// Extracts connected stone chains, empty regions, and tactical groups on a validated 19x19 board.
[[nodiscard]] Expected<BoardTopology, TopologyError> AnalyzeBoardTopology(const BoardState& board);

/// Validates config/target/joint constraints and resolves `defender_color`, `resolved_polarity`,
/// `original_target_chain_masks`, and `target_zone` (returning `kAmbiguousGoal` if `kAuto` is ambiguous).
[[nodiscard]] Expected<ResolvedTarget, TopologyError> ResolveProblemTarget(
    const TsumegoProblem& problem);

/// Runs F1 target resolution, `SurvivalTracker` initialization, and `ResolveProblemHistory` together,
/// adjudicating concurrent failures strictly according to `StopReasonPriority`.
[[nodiscard]] Expected<ResolvedProblemContext, TopologyError> AnalyzeProblemF1(
    const TsumegoProblem& problem);

} // namespace tsumego::v1
