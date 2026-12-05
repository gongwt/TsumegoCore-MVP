#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class SgfErrorCode : uint8_t {
    kSyntaxError             = 1,
    kUnsupportedFormatOrGame = 2,
    kInvalidBoardSize        = 3,
    kInvalidCoord            = 4,
    kCoordOutOfRange         = 5,
    kInvalidGtpCoord         = 6,
    kInvalidMove             = 7,
    kInvalidPlayer           = 8,
    kInvalidLabel            = 9,
    kDuplicateProperty       = 10,
    kMixedMoveAndSetup       = 11,
    kConflictingSetupStones  = 12,
    kVariationDepthExceeded  = 13,
};

struct SgfError {
    SgfErrorCode code = SgfErrorCode::kSyntaxError;
    ErrorDetail detail;
};

struct SgfRootSetup {
    BoardState board;
    std::optional<Color> player_to_move;
};

/// Parses a two-letter SGF coordinate (`aa..ss` for 19x19; up to 52x52 via `a..z`, `A..Z`).
/// First character is column (x), second character is row (y).
[[nodiscard]] Expected<Coord, SgfError> ParseSgfCoord(
    std::string_view text,
    uint8_t board_size = kDefaultBoardSize);

/// Formats `coord` as a two-letter SGF coordinate (`col` char followed by `row` char).
[[nodiscard]] Expected<std::string, SgfError> FormatSgfCoord(
    Coord coord,
    uint8_t board_size = kDefaultBoardSize);

/// Parses a 19x19 SGF move string (`""`, `"tt"`, `"pass"`, or `"aa".."ss"`).
/// Requires `board_size == 19` (`kDefaultBoardSize`) because `MoveOrPass` encodes
/// 19x19 coordinates with stride 19; returns `SgfErrorCode::kInvalidBoardSize` otherwise.
[[nodiscard]] Expected<MoveOrPass, SgfError> ParseSgfMove(
    std::string_view text,
    uint8_t board_size = kDefaultBoardSize);

/// Formats a 19x19 `MoveOrPass` as an SGF move value (`""` for pass, `"aa".."ss"` otherwise).
[[nodiscard]] Expected<std::string, SgfError> FormatSgfMove(MoveOrPass move);

/// Parses a GTP coordinate (`A19..T1`, skipping `'I'`, case-insensitive) into 0-based `Coord`.
[[nodiscard]] Expected<Coord, SgfError> ParseGtpCoord(std::string_view text);

/// Formats a 19x19 `Coord` as an uppercase GTP coordinate (`A19..T1`, skipping `'I'`).
[[nodiscard]] Expected<std::string, SgfError> FormatGtpCoord(Coord coord);

/// Parses a GTP move (`"pass"` case-insensitively or `A19..T1`) into `MoveOrPass`.
[[nodiscard]] Expected<MoveOrPass, SgfError> ParseGtpMove(std::string_view text);

/// Formats a 19x19 `MoveOrPass` as `"pass"` or uppercase GTP coordinate (`A19..T1`).
[[nodiscard]] Expected<std::string, SgfError> FormatGtpMove(MoveOrPass move);

/// Parses a single FF[4] SGF game tree using zero-copy slicing over `sgf_text`.
/// Preserves non-19 `SZ` in `SgfTree::board_size` so F1 can reject with `kInvalidProblemConfig`.
/// Follows FF[4] charset semantics: omitted `CA` defaults to `ISO-8859-1` (Latin-1).
[[nodiscard]] Expected<SgfTree, SgfError> ParseSgf(std::string_view sgf_text);

/// Parses one or more concatenated FF[4] SGF game trees from `sgf_text`.
[[nodiscard]] Expected<std::vector<SgfTree>, SgfError> ParseSgfCollection(std::string_view sgf_text);

/// Extracts root setup `BoardState` (preserving `tree.board_size`) and `PL` from a parsed `SgfTree`.
[[nodiscard]] Expected<SgfRootSetup, SgfError> ExtractSgfRootSetup(const SgfTree& tree);

/// Serializes a 19x19 `SgfTree` (including `CA[UTF-8]`, `SQ/LB/TR/MA` markers, and variations) to FF[4] SGF.
/// Requires `tree.board_size == 19` (`kDefaultBoardSize`), validates UTF-8 text, and rejects
/// conflicting setup stones or duplicate labels.
[[nodiscard]] Expected<std::string, SgfError> SerializeSgf(const SgfTree& tree);

} // namespace tsumego::v1
