#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "common/board_state.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class HistoryErrorCode : uint8_t {
    kInvalidBoardState     = 1,
    kInvalidPlayerColor    = 2,
    kUnexpectedFields      = 3,
    kMissingBaseOrPreMoves = 4,
    kBaseBoardHasSimpleKo  = 5,
    kNonAlternatingMoves   = 6,
    kIllegalMoveInReplay   = 7,
    kSuperkoForbidden      = 8,
    kFinalBoardMismatch    = 9,
    kFinalPlayerMismatch   = 10,
    kFinalKoMismatch       = 11,
    kMissingInitialKoPoint = 12,
    kIncompleteKoOnly      = 13,
};

struct HistoryError {
    HistoryErrorCode code = HistoryErrorCode::kInvalidBoardState;
    StopReason stop_reason = StopReason::kInvalidHistory;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    ErrorDetail detail;
};

struct StoneLayoutSnapshot {
    uint64_t position_hash = 0ULL;
    BitMask361 black_stones;
    BitMask361 white_stones;

    [[nodiscard]] bool same_layout(const StoneLayoutSnapshot& rhs) const noexcept {
        return SanitizeMask(black_stones) == SanitizeMask(rhs.black_stones) &&
               SanitizeMask(white_stones) == SanitizeMask(rhs.white_stones);
    }
};

/// Tracks `chinese-ogs` (`KO_POSITIONAL`) positional superko history, legal moves, and Zobrist TT keys.
class BoardHistory {
public:
    /// Initializes a fresh PSK history from a setup board (`simple_ko_point` must be empty).
    [[nodiscard]] static Expected<BoardHistory, HistoryError> from_setup(
        BoardState initial_board = BoardState{},
        Color to_play = Color::kBlack);

    /// Replays alternating `pre_moves` from `history_base_board` (`simple_ko_point` must be empty)
    /// under `chinese-ogs` (`KO_POSITIONAL`), rejecting any illegal or superko-repeating move.
    [[nodiscard]] static Expected<BoardHistory, HistoryError> from_game_replay(
        BoardState history_base_board,
        std::span<const ColoredMove> pre_moves);

    [[nodiscard]] const BoardState& board() const noexcept { return machine_.state(); }
    [[nodiscard]] const BoardState& initial_board() const noexcept { return initial_board_; }
    [[nodiscard]] Color initial_to_play() const noexcept { return initial_to_play_; }
    [[nodiscard]] Color to_play() const noexcept { return machine_.to_play(); }

    [[nodiscard]] uint64_t position_hash() const noexcept { return machine_.position_hash(); }
    [[nodiscard]] uint64_t psk_set_hash() const noexcept { return psk_set_hash_; }

    /// Computes a transposition-table key combining layout, side to play, simple ko, PSK set hash,
    /// current superko-banned points, and search context hash (bijective across all 64-bit values).
    [[nodiscard]] uint64_t tt_hash(uint64_t search_context_hash = 0ULL) const noexcept;

    [[nodiscard]] BitMask361 superko_banned_mask() const noexcept {
        ensure_superko_bans();
        return superko_banned_mask_;
    }
    [[nodiscard]] bool is_superko_banned(uint16_t idx) const noexcept {
        ensure_superko_bans();
        return superko_banned_mask_.test(idx);
    }
    [[nodiscard]] bool is_superko_banned(Coord coord) const noexcept {
        ensure_superko_bans();
        return superko_banned_mask_.test(coord);
    }
    /// Checks whether `candidate` matches any visited stone layout by its 19x19 `black_stones`
    /// and `white_stones` masks (ignoring any zero, stale, or forged `candidate.position_hash`).
    [[nodiscard]] bool has_visited_layout(const BoardState& candidate) const noexcept;

    [[nodiscard]] const std::vector<ColoredMove>& move_history() const noexcept {
        return move_history_;
    }
    [[nodiscard]] std::size_t unique_layout_count() const noexcept {
        return unique_layouts_.size();
    }

    [[nodiscard]] bool is_legal(MoveOrPass move) const noexcept;
    [[nodiscard]] std::vector<MoveOrPass> legal_moves() const;

    [[nodiscard]] Expected<MoveTransition, HistoryError> play(MoveOrPass move);
    [[nodiscard]] Expected<MoveTransition, HistoryError> play(ColoredMove colored_move);

private:
    explicit BoardHistory(BoardStateMachine machine) noexcept;
    [[nodiscard]] bool has_visited_synced_layout(const BoardState& synced_state) const noexcept;
    void record_layout_if_new(const BoardState& state);
    void ensure_superko_bans() const noexcept;
    void recompute_superko_bans() const noexcept;

    BoardState initial_board_;
    Color initial_to_play_ = Color::kBlack;
    BoardStateMachine machine_;
    std::vector<ColoredMove> move_history_;
    std::vector<StoneLayoutSnapshot> unique_layouts_;
    std::vector<uint64_t> unique_layout_hashes_;
    BitMask361 ever_occupied_or_played_;
    mutable BitMask361 superko_banned_mask_;
    mutable bool superko_bans_dirty_ = false;
    uint64_t psk_set_hash_ = 0ULL;
};

struct ResolvedProblemHistory {
    BoardHistory history;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
};

/// Validates and resolves `problem.history_origin` (`kSetupPosition`, `kGameHistory`, `kKoOnlyWithoutHistory`).
[[nodiscard]] Expected<ResolvedProblemHistory, HistoryError> ResolveProblemHistory(
    const TsumegoProblem& problem);

} // namespace tsumego::v1
