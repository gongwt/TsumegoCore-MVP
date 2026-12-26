#include "common/board_history.hpp"

#include <string>
#include <utility>
#include <vector>

#include "common/zobrist.hpp"

namespace tsumego::v1 {
namespace {

constexpr uint64_t Mix64(uint64_t x) noexcept {
    x ^= x >> 30U;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27U;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31U;
    return x;
}

HistoryError MakeHistoryError(
    HistoryErrorCode code,
    StopReason stop_reason,
    HistoryAssumption assumption,
    std::string field,
    std::string reason) {
    return HistoryError{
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

HistoryError FromBoardError(
    const BoardError& err,
    StopReason stop_reason,
    HistoryAssumption assumption,
    const char* field_override = nullptr) {
    HistoryErrorCode code = HistoryErrorCode::kInvalidBoardState;
    if (err.code == BoardErrorCode::kInvalidPlayerColor) {
        code = HistoryErrorCode::kInvalidPlayerColor;
    } else if (err.code == BoardErrorCode::kInvalidMove ||
               err.code == BoardErrorCode::kPointOccupied ||
               err.code == BoardErrorCode::kSimpleKoForbidden ||
               err.code == BoardErrorCode::kSuicideForbidden) {
        code = HistoryErrorCode::kIllegalMoveInReplay;
    }
    ErrorDetail detail = err.detail;
    if (field_override != nullptr) {
        detail.field = field_override;
    }
    return HistoryError{
        .code = code,
        .stop_reason = stop_reason,
        .history_assumption = assumption,
        .detail = std::move(detail),
    };
}

StoneLayoutSnapshot MakeSnapshot(const BoardState& state) noexcept {
    return StoneLayoutSnapshot{
        .position_hash = state.position_hash,
        .black_stones = SanitizeMask(state.black_stones),
        .white_stones = SanitizeMask(state.white_stones),
    };
}

} // namespace

BoardHistory::BoardHistory(BoardStateMachine machine) noexcept
    : initial_board_(machine.state()),
      initial_to_play_(machine.to_play()),
      machine_(std::move(machine)),
      ever_occupied_or_played_(
          SanitizeMask(initial_board_.black_stones) |
          SanitizeMask(initial_board_.white_stones)) {
    record_layout_if_new(machine_.state());
}

bool BoardHistory::has_visited_synced_layout(const BoardState& synced_state) const noexcept {
    for (const StoneLayoutSnapshot& existing : unique_layouts_) {
        if (existing.position_hash == synced_state.position_hash &&
            existing.black_stones == synced_state.black_stones &&
            existing.white_stones == synced_state.white_stones) {
            return true;
        }
    }
    return false;
}

void BoardHistory::record_layout_if_new(const BoardState& state) {
    if (has_visited_synced_layout(state)) {
        return;
    }
    const StoneLayoutSnapshot snap = MakeSnapshot(state);
    unique_layouts_.push_back(snap);
    unique_layout_hashes_.push_back(snap.position_hash);
    uint64_t contrib = Mix64(snap.position_hash ^ 0x9E3779B97F4A7C15ULL);
    if (contrib == 0ULL) {
        contrib = 0x9E3779B97F4A7C15ULL;
    }
    psk_set_hash_ ^= contrib;
}

void BoardHistory::ensure_superko_bans() const noexcept {
    if (!superko_bans_dirty_) {
        return;
    }
    recompute_superko_bans();
    superko_bans_dirty_ = false;
}

void BoardHistory::recompute_superko_bans() const noexcept {
    superko_banned_mask_ = BitMask361{};
    const Color mover = machine_.to_play();
    const BitMask361 opp_stones =
        (mover == Color::kBlack)
            ? SanitizeMask(machine_.state().white_stones)
            : SanitizeMask(machine_.state().black_stones);
    const uint64_t cur_hash = machine_.position_hash();
    const BitMask361 candidates = EmptyPoints(machine_.state()) & ever_occupied_or_played_;
    ForEachPoint(candidates, [&](uint16_t idx) {
        const Coord coord = MoveOrPass{idx}.to_coord();
        if (machine_.state().simple_ko_point.has_value() &&
            *machine_.state().simple_ko_point == coord) {
            return;
        }
        // Exact zero-false-negative pruning: if no opponent stone is orthogonally adjacent,
        // a legal move at idx cannot capture anything, so its resulting hash is strictly
        // cur_hash ^ ZobristStoneKey(mover, idx). Suicide is not PSK.
        if ((OrthogonalNeighbors(idx) & opp_stones).empty()) {
            const uint64_t next_hash = cur_hash ^ ZobristStoneKey(mover, idx);
            bool hash_seen = false;
            for (const uint64_t h : unique_layout_hashes_) {
                if (h == next_hash) {
                    hash_seen = true;
                    break;
                }
            }
            if (!hash_seen) {
                return;
            }
        }
        BoardStateMachine probe = machine_;
        auto transition = probe.play(MoveOrPass{idx});
        if (transition.has_value() && has_visited_synced_layout(transition->next_state)) {
            superko_banned_mask_.set(idx);
        }
    });
}

Expected<BoardHistory, HistoryError> BoardHistory::from_setup(
    BoardState initial_board,
    Color to_play) {
    if (initial_board.simple_ko_point.has_value()) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kBaseBoardHasSimpleKo,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "simple_ko_point",
            "Setup position cannot carry a simple_ko_point without pre-move history."));
    }
    auto machine = BoardStateMachine::create(std::move(initial_board), to_play);
    if (!machine) {
        return tl::unexpected(FromBoardError(
            machine.error(),
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup));
    }
    return BoardHistory(std::move(*machine));
}

Expected<BoardHistory, HistoryError> BoardHistory::from_game_replay(
    BoardState history_base_board,
    std::span<const ColoredMove> pre_moves) {
    if (pre_moves.empty()) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kMissingBaseOrPreMoves,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "pre_moves",
            "kGameHistory requires a non-empty pre_moves sequence."));
    }
    if (history_base_board.simple_ko_point.has_value()) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kBaseBoardHasSimpleKo,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "history_base_board",
            "history_base_board must not carry a pre-existing simple_ko_point."));
    }
    const Color first_player = pre_moves.front().color;
    if (first_player != Color::kBlack && first_player != Color::kWhite) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kInvalidPlayerColor,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "pre_moves",
            "pre_moves[0].color must be kBlack or kWhite."));
    }
    auto machine = BoardStateMachine::create(std::move(history_base_board), first_player);
    if (!machine) {
        return tl::unexpected(FromBoardError(
            machine.error(),
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "history_base_board"));
    }

    BoardHistory history(std::move(*machine));
    for (std::size_t i = 0; i < pre_moves.size(); ++i) {
        const ColoredMove& cm = pre_moves[i];
        if (cm.color != Color::kBlack && cm.color != Color::kWhite) {
            return tl::unexpected(MakeHistoryError(
                HistoryErrorCode::kInvalidPlayerColor,
                StopReason::kInvalidHistory,
                HistoryAssumption::kFreshSetup,
                "pre_moves",
                "Invalid player color at pre_moves[" + std::to_string(i) + "]."));
        }
        if (cm.color != history.to_play()) {
            return tl::unexpected(MakeHistoryError(
                HistoryErrorCode::kNonAlternatingMoves,
                StopReason::kInvalidHistory,
                HistoryAssumption::kFreshSetup,
                "pre_moves",
                "pre_moves[" + std::to_string(i) + "] does not alternate with side to play."));
        }
        auto step = history.play(cm.move);
        if (!step) {
            step.error().stop_reason = StopReason::kInvalidHistory;
            step.error().detail.field = "pre_moves";
            return tl::unexpected(std::move(step.error()));
        }
    }
    return history;
}

uint64_t BoardHistory::tt_hash(uint64_t search_context_hash) const noexcept {
    ensure_superko_bans();
    uint64_t h = machine_.position_hash();
    h ^= ZobristSideToMoveKey(machine_.to_play());
    h ^= ZobristSimpleKoKey(machine_.state().simple_ko_point);
    h ^= Mix64(psk_set_hash_ ^ 0xD1B54A32D192ED03ULL);

    uint64_t superko_extra = 0ULL;
    ForEachPoint(superko_banned_mask_, [&](uint16_t idx) {
        const Coord c = MoveOrPass{idx}.to_coord();
        if (!machine_.state().simple_ko_point.has_value() ||
            *machine_.state().simple_ko_point != c) {
            superko_extra ^= ZobristSimpleKoKey(c);
        }
    });
    h ^= Mix64(superko_extra ^ 0x94D049BB133111EBULL);
    h ^= Mix64(search_context_hash ^ 0xBF58476D1CE4E5B9ULL);
    return h;
}

bool BoardHistory::has_visited_layout(const BoardState& candidate) const noexcept {
    if (candidate.board_size != kDefaultBoardSize ||
        HasOutOfRangeBits(candidate.black_stones) ||
        HasOutOfRangeBits(candidate.white_stones) ||
        !(candidate.black_stones & candidate.white_stones).empty()) {
        return false;
    }
    const uint64_t layout_hash =
        ComputePositionHash(candidate.black_stones, candidate.white_stones);
    for (const StoneLayoutSnapshot& existing : unique_layouts_) {
        if (existing.position_hash == layout_hash &&
            existing.black_stones == candidate.black_stones &&
            existing.white_stones == candidate.white_stones) {
            return true;
        }
    }
    return false;
}

bool BoardHistory::is_legal(MoveOrPass move) const noexcept {
    if (!move.is_valid()) {
        return false;
    }
    if (move.is_pass()) {
        return true;
    }
    if (!machine_.is_legal(move)) {
        return false;
    }
    if (!ever_occupied_or_played_.test(move.index)) {
        return true;
    }
    if (!superko_bans_dirty_) {
        return !superko_banned_mask_.test(move.index);
    }
    BoardStateMachine probe = machine_;
    auto transition = probe.play(move);
    return transition.has_value() && !has_visited_synced_layout(transition->next_state);
}

std::vector<MoveOrPass> BoardHistory::legal_moves() const {
    ensure_superko_bans();
    std::vector<MoveOrPass> moves = machine_.legal_moves();
    std::erase_if(moves, [&](MoveOrPass m) {
        return !m.is_pass() && superko_banned_mask_.test(m.index);
    });
    return moves;
}

Expected<MoveTransition, HistoryError> BoardHistory::play(MoveOrPass move) {
    if (!move.is_valid()) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kIllegalMoveInReplay,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "move",
            "MoveOrPass index is out of valid range [0, 361]."));
    }
    if (!superko_bans_dirty_ && !move.is_pass() && superko_banned_mask_.test(move.index)) {
        const Coord c = move.to_coord();
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kSuperkoForbidden,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "move",
            "Positional superko forbids move at (" + std::to_string(c.row) + "," +
                std::to_string(c.col) + ")."));
    }

    const Color played_color = machine_.to_play();
    BoardStateMachine next_machine = machine_;
    auto transition = next_machine.play(move);
    if (!transition) {
        return tl::unexpected(FromBoardError(
            transition.error(),
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "move"));
    }
    if (!move.is_pass() && has_visited_synced_layout(transition->next_state)) {
        const Coord c = move.to_coord();
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kSuperkoForbidden,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "move",
            "Positional superko forbids move at (" + std::to_string(c.row) + "," +
                std::to_string(c.col) + ")."));
    }

    machine_ = std::move(next_machine);
    if (!move.is_pass()) {
        ever_occupied_or_played_.set(move.index);
    }
    move_history_.push_back(ColoredMove{.color = played_color, .move = move});
    record_layout_if_new(machine_.state());
    superko_bans_dirty_ = true;
    return std::move(*transition);
}

Expected<MoveTransition, HistoryError> BoardHistory::play(ColoredMove colored_move) {
    if (colored_move.color != machine_.to_play()) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kNonAlternatingMoves,
            StopReason::kInvalidHistory,
            HistoryAssumption::kFreshSetup,
            "move",
            "Move color does not match current side to play."));
    }
    return play(colored_move.move);
}

Expected<ResolvedProblemHistory, HistoryError> ResolveProblemHistory(
    const TsumegoProblem& problem) {
    if (auto val = ValidateBoardState(problem.initial_board); !val) {
        return tl::unexpected(FromBoardError(
            val.error(),
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup));
    }
    if (problem.to_play != Color::kBlack && problem.to_play != Color::kWhite) {
        return tl::unexpected(MakeHistoryError(
            HistoryErrorCode::kInvalidPlayerColor,
            StopReason::kInvalidProblemConfig,
            HistoryAssumption::kFreshSetup,
            "to_play",
            "Problem to_play must be kBlack or kWhite."));
    }

    switch (problem.history_origin) {
        case HistoryOrigin::kSetupPosition: {
            if (problem.history_base_board.has_value() || !problem.pre_moves.empty()) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kUnexpectedFields,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "history_origin",
                    "kSetupPosition must not specify history_base_board or pre_moves."));
            }
            if (problem.initial_ko_point.has_value()) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kUnexpectedFields,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "initial_ko_point",
                    "kSetupPosition must not specify initial_ko_point."));
            }
            auto hist = BoardHistory::from_setup(problem.initial_board, problem.to_play);
            if (!hist) {
                return tl::unexpected(std::move(hist.error()));
            }
            return ResolvedProblemHistory{
                .history = std::move(*hist),
                .history_assumption = HistoryAssumption::kFreshSetup,
            };
        }

        case HistoryOrigin::kGameHistory: {
            if (!problem.history_base_board.has_value() || problem.pre_moves.empty()) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kMissingBaseOrPreMoves,
                    StopReason::kInvalidHistory,
                    HistoryAssumption::kFreshSetup,
                    "history_base_board",
                    "kGameHistory requires both history_base_board and non-empty pre_moves."));
            }
            auto replayed = BoardHistory::from_game_replay(
                *problem.history_base_board, problem.pre_moves);
            if (!replayed) {
                replayed.error().stop_reason = StopReason::kInvalidHistory;
                return tl::unexpected(std::move(replayed.error()));
            }
            const BoardState& actual = replayed->board();
            if (SanitizeMask(actual.black_stones) != SanitizeMask(problem.initial_board.black_stones) ||
                SanitizeMask(actual.white_stones) != SanitizeMask(problem.initial_board.white_stones)) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kFinalBoardMismatch,
                    StopReason::kInvalidHistory,
                    HistoryAssumption::kFreshSetup,
                    "pre_moves",
                    "Replayed pre_moves stone layout does not match problem.initial_board."));
            }
            if (replayed->to_play() != problem.to_play) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kFinalPlayerMismatch,
                    StopReason::kInvalidHistory,
                    HistoryAssumption::kFreshSetup,
                    "to_play",
                    "Replayed side to play does not match problem.to_play."));
            }
            if (problem.initial_board.simple_ko_point.has_value() &&
                problem.initial_board.simple_ko_point != actual.simple_ko_point) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kFinalKoMismatch,
                    StopReason::kInvalidHistory,
                    HistoryAssumption::kFreshSetup,
                    "simple_ko_point",
                    "Declared initial_board.simple_ko_point does not match replayed ko state."));
            }
            if (problem.initial_ko_point.has_value() &&
                problem.initial_ko_point != actual.simple_ko_point) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kFinalKoMismatch,
                    StopReason::kInvalidHistory,
                    HistoryAssumption::kFreshSetup,
                    "initial_ko_point",
                    "Declared initial_ko_point does not match replayed ko state."));
            }
            return ResolvedProblemHistory{
                .history = std::move(*replayed),
                .history_assumption = HistoryAssumption::kVerifiedHistory,
            };
        }

        case HistoryOrigin::kKoOnlyWithoutHistory: {
            if (problem.history_base_board.has_value() || !problem.pre_moves.empty()) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kUnexpectedFields,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "history_origin",
                    "kKoOnlyWithoutHistory must not specify history_base_board or pre_moves."));
            }
            if (problem.initial_ko_point.has_value() &&
                problem.initial_board.simple_ko_point.has_value() &&
                *problem.initial_ko_point != *problem.initial_board.simple_ko_point) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kFinalKoMismatch,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "initial_ko_point",
                    "initial_ko_point conflicts with initial_board.simple_ko_point."));
            }
            const std::optional<Coord> ko = problem.initial_ko_point.has_value()
                                                ? problem.initial_ko_point
                                                : problem.initial_board.simple_ko_point;
            if (!ko.has_value()) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kMissingInitialKoPoint,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "initial_ko_point",
                    "kKoOnlyWithoutHistory requires initial_ko_point."));
            }
            if (!ko->is_valid(kDefaultBoardSize) ||
                StoneAt(problem.initial_board, *ko) != Color::kEmpty) {
                return tl::unexpected(MakeHistoryError(
                    HistoryErrorCode::kInvalidBoardState,
                    StopReason::kInvalidProblemConfig,
                    HistoryAssumption::kFreshSetup,
                    "initial_ko_point",
                    "initial_ko_point must refer to an empty 19x19 intersection."));
            }
            return tl::unexpected(MakeHistoryError(
                HistoryErrorCode::kIncompleteKoOnly,
                StopReason::kIncompleteHistory,
                HistoryAssumption::kIncompleteKoOnly,
                "history_origin",
                "kKoOnlyWithoutHistory lacks full PSK pre-move history under chinese-ogs."));
        }
    }

    return tl::unexpected(MakeHistoryError(
        HistoryErrorCode::kInvalidBoardState,
        StopReason::kInvalidProblemConfig,
        HistoryAssumption::kFreshSetup,
        "history_origin",
        "Unknown HistoryOrigin enumerator."));
}

} // namespace tsumego::v1
