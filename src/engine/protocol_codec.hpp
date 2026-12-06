#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include <simdjson.h>

#include "tsumego/v1/engine_client.hpp"

namespace tsumego::v1 {

/// KataGo location text of `move`: "pass" or the GTP coordinate, where "A19" is the top-left point and
/// "T1" the bottom-right one (the column letters skip "I"). Empty for an out-of-range move.
[[nodiscard]] std::string ToKataGoLocation(MoveOrPass move);

/// The move a KataGo location names ("pass", "Q16", ...), or nullopt for anything else.
[[nodiscard]] std::optional<MoveOrPass> FromKataGoLocation(std::string_view text);

/// Serializes `query` as one v1.18.2 analysis request line, without a trailing newline. Every key the
/// engine needs is stated: rules "chinese-ogs", the 19x19 board, komi, maxVisits, the ownership switches
/// and, when either side is restricted, one allowMoves entry per player that always contains "pass"
/// (under allowMoves the engine does not allow pass implicitly). `priority` and `focusMoves` are never
/// written: the dispatch order is the client's, and focusMoves does not exist in v1.18.2.
/// Whatever the engine would reject or silently widen is refused here with kProtocolError: another rule
/// set, a komi outside [-400, 400] or off the half-integer grid, maxVisits 0, an allow_until_depth
/// outside [1, 1000000000], and allow lists given for one player only (the other would be unrestricted).
[[nodiscard]] Expected<std::string, EngineError> SerializeKataGoQuery(const KataGoQuery& query);

/// One stdout line of the engine after parsing.
struct KataGoPackage {
    bool is_control_echo = false;   // a control request echoed back: a receipt only, nothing to bind
    std::string id;                 // the query id, or the control request's id on an echo
    std::int64_t turn_number = 0;   // the turn the package describes: the number of moves in the request
    bool is_during_search = false;  // interim report; a final package, with or without results, is false
    KataGoResult result;            // normalized to the defender's view; noResults carries no numbers
};

/// Parses one engine line with the caller's parser (one per reading coroutine, reused for every line) and
/// maps the numbers to the defender's view. The engine reports from BLACK's point of view
/// (reportAnalysisWinratesAs = BLACK, verified at start-up), so `query.defender_color` kWhite turns a
/// winrate into 1 - wr, a lead into -lead and every ownership value into its negative.
/// The line kinds of v1.18.2 map as follows: an analysis package (final, interim, or noResults = true)
/// becomes a KataGoPackage; a warning on field "rules" becomes kRulesOverridden with the rules the engine
/// substituted, whose later packages for that id must be drained; any other per-id warning or error becomes
/// kProtocolError carrying the id; an error without id becomes kProtocolError without one; the echo of a
/// control request is reported as such. A line that is not a well-formed package of this protocol is
/// kReadFailed. The line may end in CRLF. The line is copied into a padded buffer first, because
/// simdjson reads up to SIMDJSON_PADDING bytes past the document; the reading coroutine should use the
/// overload below instead.
[[nodiscard]] Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser,
                                                                   std::string_view line,
                                                                   const KataGoQuery& query);

/// Same, without the copy: `line` sits in storage of `allocated_bytes` with at least SIMDJSON_PADDING
/// more readable bytes after it, because simdjson reads that far. Parsing only reads the storage (strings
/// with escapes go to the parser's own buffer, the others are read in place) and everything the result
/// holds is copied out, so the storage may be reused as soon as the call returns.
[[nodiscard]] Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser,
                                                                   std::string_view line,
                                                                   std::size_t allocated_bytes,
                                                                   const KataGoQuery& query);

/// Names the query an analysis line belongs to, by the id the line carries: the query that was sent with
/// that id, or nullptr when no pending request has it.
using KataGoQueryFinder = const KataGoQuery* (*)(void* context, std::string_view id);

/// Parses without a known query, as a client that keeps a table of pending requests does: `find` is called
/// once the line's id has been read, so that each line is parsed once. Errors and warnings carry their id
/// whether or not a request has it; a package whose id no pending request has is kProtocolError carrying
/// that id. Everything else is as above.
[[nodiscard]] Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser,
                                                                   std::string_view line,
                                                                   std::size_t allocated_bytes,
                                                                   void* context,
                                                                   KataGoQueryFinder find);

} // namespace tsumego::v1
