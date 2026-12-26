#include "engine/protocol_codec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace tsumego::v1 {
namespace {

using json = nlohmann::json;
namespace ondemand = simdjson::ondemand;

constexpr std::string_view kRules = "chinese-ogs";
constexpr std::string_view kGtpColumns = "ABCDEFGHJKLMNOPQRST";  // the GTP column letters skip "I"
constexpr std::uint32_t kMaxUntilDepth = 1000000000U;
constexpr double kMaxAbsKomi = 400.0;

EngineError ProtocolError(std::string message, std::optional<std::string> query_id = std::nullopt) {
    return EngineError{EngineErrorCode::kProtocolError, std::move(message), std::move(query_id), std::nullopt};
}

EngineError ReadError(std::string message) {
    return EngineError{EngineErrorCode::kReadFailed, std::move(message), std::nullopt, std::nullopt};
}

// A refusal of the query itself; it carries the id so that the caller can settle the right request.
EngineError Refusal(const KataGoQuery& query, std::string message) {
    return ProtocolError(std::move(message),
                         query.query_id.empty() ? std::nullopt : std::optional<std::string>(query.query_id));
}

std::string_view PlayerText(const Color color) noexcept {
    return color == Color::kBlack ? "B" : "W";
}

bool IsPlayer(const Color color) noexcept {
    return color == Color::kBlack || color == Color::kWhite;
}

template <typename Fn>
void ForEachStone(const BitMask361& mask, Fn&& fn) {
    for (std::size_t word = 0; word < mask.words.size(); ++word) {
        std::uint64_t bits = word == 5 ? mask.words[word] & BitMask361::kLastWordMask : mask.words[word];
        while (bits != 0) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(bits));
            fn(static_cast<std::uint16_t>(word * 64U + bit));
            bits &= bits - 1U;
        }
    }
}

// Sorted, deduplicated and never without "pass": under allowMoves the engine does not allow pass implicitly.
json LocationList(std::vector<MoveOrPass> points) {
    std::sort(points.begin(), points.end());
    points.erase(std::unique(points.begin(), points.end()), points.end());
    if (points.empty() || !points.back().is_pass()) {
        points.push_back(MoveOrPass::pass());
    }
    json locations = json::array();
    for (const MoveOrPass point : points) {
        locations.push_back(ToKataGoLocation(point));
    }
    return locations;
}

bool AllPointsValid(const std::vector<MoveOrPass>& points) noexcept {
    return std::all_of(points.begin(), points.end(), [](const MoveOrPass point) { return point.is_valid(); });
}

bool IsHalfInteger(const float komi) noexcept {
    return std::isfinite(komi) && std::abs(komi) <= kMaxAbsKomi && std::floor(komi * 2.0f) == komi * 2.0f;
}

// ---- parsing --------------------------------------------------------------------------------------
struct RawMove {
    MoveOrPass move;
    std::int64_t visits = 0;
    double winrate = 0.0;
    double lead = 0.0;
    double prior = 0.0;
    std::vector<MoveOrPass> pv;
    bool has_ownership = false;
    std::array<float, kBoardIntersections> ownership{};
    bool has_move = false;
    bool has_visits = false;
    bool has_winrate = false;
    bool has_lead = false;
};

struct RawLine {
    std::string problem;       // why parsing stopped, with the key that was being read
    std::string_view key;      // the key being read when parsing stops
    bool has_id = false;
    std::string_view id;
    std::int64_t turn_number = 0;
    bool is_during_search = false;
    bool has_turn = false;
    bool has_phase = false;
    bool no_results = false;
    bool has_action = false;
    bool has_error = false;
    std::string_view error;
    bool has_warning = false;
    std::string_view warning;
    bool has_field = false;
    std::string_view field;
    bool has_root = false;
    std::int64_t root_visits = 0;
    double root_winrate = 0.0;
    double root_lead = 0.0;
    std::vector<RawMove> moves;
    bool has_ownership = false;
    std::array<float, kBoardIntersections> ownership{};
};

// The result wrapper is consumed as an rvalue, as simdjson 5 requires; a failure names the key being read.
#define TSUMEGO_TRY(expression)                                                                                       \
    do {                                                                                                              \
        const simdjson::error_code code = (expression);                                                               \
        if (code != simdjson::SUCCESS) {                                                                              \
            return Stop(line, code);                                                                                  \
        }                                                                                                             \
    } while (false)

simdjson::error_code Stop(RawLine& line, const std::string_view problem, const simdjson::error_code code) {
    if (line.problem.empty()) {
        line.problem = line.key.empty() ? std::string(problem) : std::string(line.key) + ": " + std::string(problem);
    }
    return code;
}

simdjson::error_code Stop(RawLine& line, const simdjson::error_code code) {
    return Stop(line, simdjson::simdjson_error(code).what(), code);
}

simdjson::error_code ReadLocation(const std::string_view text, MoveOrPass& out, RawLine& line,
                                  const std::string_view what) {
    const std::optional<MoveOrPass> move = FromKataGoLocation(text);
    if (!move.has_value()) {
        return Stop(line, what, simdjson::INCORRECT_TYPE);
    }
    out = *move;
    return simdjson::SUCCESS;
}

simdjson::error_code ParseOwnership(ondemand::value value, std::array<float, kBoardIntersections>& out, RawLine& line) {
    ondemand::array values;
    TSUMEGO_TRY(value.get_array().get(values));
    std::size_t count = 0;
    for (auto item : values) {
        ondemand::value number;
        TSUMEGO_TRY(std::move(item).get(number));
        double raw = 0.0;
        TSUMEGO_TRY(number.get<double>().get(raw));
        if (count == out.size()) {
            return Stop(line, "an ownership tensor has more than 361 values", simdjson::CAPACITY);
        }
        if (!std::isfinite(raw) || raw < -1.0 || raw > 1.0) {
            return Stop(line, "ownership outside [-1,1]", simdjson::NUMBER_ERROR);
        }
        out[count++] = static_cast<float>(raw);
    }
    if (count != out.size()) {
        return Stop(line, "an ownership tensor has fewer than 361 values", simdjson::CAPACITY);
    }
    return simdjson::SUCCESS;
}

simdjson::error_code ParseRootInfo(ondemand::value value, RawLine& line) {
    ondemand::object info;
    TSUMEGO_TRY(value.get_object().get(info));
    line.has_root = true;
    bool has_visits = false;
    bool has_winrate = false;
    bool has_lead = false;
    for (auto field_result : info) {
        ondemand::field field;
        TSUMEGO_TRY(std::move(field_result).get(field));
        std::string_view key;
        TSUMEGO_TRY(field.unescaped_key().get(key));
        line.key = key;
        ondemand::value member = field.value();
        if (key == "visits") {
            TSUMEGO_TRY(member.get<std::int64_t>().get(line.root_visits));
            has_visits = true;
        } else if (key == "winrate") {
            TSUMEGO_TRY(member.get<double>().get(line.root_winrate));
            has_winrate = true;
        } else if (key == "scoreLead") {
            TSUMEGO_TRY(member.get<double>().get(line.root_lead));
            has_lead = true;
        }
    }
    if (!has_visits || !has_winrate || !has_lead) {
        return Stop(line, "rootInfo without visits, winrate or scoreLead", simdjson::NO_SUCH_FIELD);
    }
    return simdjson::SUCCESS;
}

simdjson::error_code ParseMoveInfo(ondemand::value value, RawLine& line) {
    ondemand::object info;
    TSUMEGO_TRY(value.get_object().get(info));
    RawMove& raw = line.moves.emplace_back();
    for (auto field_result : info) {
        ondemand::field field;
        TSUMEGO_TRY(std::move(field_result).get(field));
        std::string_view key;
        TSUMEGO_TRY(field.unescaped_key().get(key));
        line.key = key;
        ondemand::value member = field.value();
        if (key == "move") {
            std::string_view text;
            TSUMEGO_TRY(member.get<std::string_view>().get(text));
            TSUMEGO_TRY(ReadLocation(text, raw.move, line, "a moveInfos move is not a location"));
            raw.has_move = true;
        } else if (key == "visits") {
            TSUMEGO_TRY(member.get<std::int64_t>().get(raw.visits));
            raw.has_visits = true;
        } else if (key == "winrate") {
            TSUMEGO_TRY(member.get<double>().get(raw.winrate));
            raw.has_winrate = true;
        } else if (key == "scoreLead") {
            TSUMEGO_TRY(member.get<double>().get(raw.lead));
            raw.has_lead = true;
        } else if (key == "prior") {
            TSUMEGO_TRY(member.get<double>().get(raw.prior));
        } else if (key == "pv") {
            ondemand::array variation;
            TSUMEGO_TRY(member.get_array().get(variation));
            for (auto step : variation) {
                ondemand::value text;
                TSUMEGO_TRY(std::move(step).get(text));
                std::string_view location;
                TSUMEGO_TRY(text.get<std::string_view>().get(location));
                MoveOrPass move;
                TSUMEGO_TRY(ReadLocation(location, move, line, "a moveInfos pv entry is not a location"));
                raw.pv.push_back(move);
            }
        } else if (key == "ownership") {
            TSUMEGO_TRY(ParseOwnership(member, raw.ownership, line));
            raw.has_ownership = true;
        }
    }
    if (!raw.has_move || !raw.has_visits || !raw.has_winrate || !raw.has_lead) {
        return Stop(line, "a moveInfos entry without move, visits, winrate or scoreLead", simdjson::NO_SUCH_FIELD);
    }
    return simdjson::SUCCESS;
}

// One forward pass over the line; every value is consumed where it stands.
simdjson::error_code ParseLine(ondemand::object root, RawLine& line) {
    for (auto field_result : root) {  // the result wrapper is consumed as an rvalue, like every simdjson_result here
        ondemand::field field;
        TSUMEGO_TRY(std::move(field_result).get(field));
        std::string_view key;
        TSUMEGO_TRY(field.unescaped_key().get(key));
        line.key = key;
        ondemand::value value = field.value();
        if (key == "id") {
            TSUMEGO_TRY(value.get<std::string_view>().get(line.id));
            line.has_id = true;
        } else if (key == "turnNumber") {
            TSUMEGO_TRY(value.get<std::int64_t>().get(line.turn_number));
            line.has_turn = true;
        } else if (key == "isDuringSearch") {
            TSUMEGO_TRY(value.get<bool>().get(line.is_during_search));
            line.has_phase = true;
        } else if (key == "noResults") {
            TSUMEGO_TRY(value.get<bool>().get(line.no_results));
        } else if (key == "action") {
            line.has_action = true;
        } else if (key == "error") {
            TSUMEGO_TRY(value.get<std::string_view>().get(line.error));
            line.has_error = true;
        } else if (key == "warning") {
            TSUMEGO_TRY(value.get<std::string_view>().get(line.warning));
            line.has_warning = true;
        } else if (key == "field") {
            TSUMEGO_TRY(value.get<std::string_view>().get(line.field));
            line.has_field = true;
        } else if (key == "rootInfo") {
            TSUMEGO_TRY(ParseRootInfo(value, line));
        } else if (key == "moveInfos") {
            ondemand::array infos;
            TSUMEGO_TRY(value.get_array().get(infos));
            for (auto entry : infos) {
                ondemand::value info;
                TSUMEGO_TRY(std::move(entry).get(info));
                TSUMEGO_TRY(ParseMoveInfo(info, line));
            }
        } else if (key == "ownership") {
            TSUMEGO_TRY(ParseOwnership(value, line.ownership, line));
            line.has_ownership = true;
        }
    }
    return simdjson::SUCCESS;
}

#undef TSUMEGO_TRY

std::string Describe(const std::string_view what, const RawLine& line) {
    std::string message(what);
    if (!line.problem.empty()) {
        message += ": ";
        message += line.problem;
    }
    return message;
}

// "Rules <requested> not supported by neural net, using <actual> instead"
std::optional<std::string> SubstitutedRules(const std::string_view warning) {
    constexpr std::string_view kUsing = " using ";
    constexpr std::string_view kInstead = " instead";
    const std::size_t start = warning.rfind(kUsing);
    if (start == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view rules = warning.substr(start + kUsing.size());
    if (!rules.ends_with(kInstead)) {
        return std::nullopt;
    }
    return std::string(rules.substr(0, rules.size() - kInstead.size()));
}

std::string Quoted(const std::string_view text) {
    return "\"" + std::string(text) + "\"";
}

struct SingleQuery {
    const KataGoQuery* query;
};

const KataGoQuery* FindSingleQuery(void* context, const std::string_view id) {
    const SingleQuery& single = *static_cast<SingleQuery*>(context);
    return id == single.query->query_id ? single.query : nullptr;
}

// `find` names the query an analysis line belongs to once its id has been read; `expected_id` is the id the
// caller asked about, empty when the caller keeps a table of requests instead.
Expected<KataGoPackage, EngineError> Parse(simdjson::ondemand::parser& parser, const std::string_view line,
                                           const std::size_t allocated_bytes, void* context, const KataGoQueryFinder find,
                                           const std::string_view expected_id) {
    // simdjson reads up to SIMDJSON_PADDING bytes past the document without looking back; a caller that
    // promised more storage than it has would be read out of bounds.
    if (allocated_bytes < line.size() + simdjson::SIMDJSON_PADDING) {
        return tl::unexpected(ReadError("the engine line's storage has fewer than SIMDJSON_PADDING spare bytes"));
    }
    ondemand::document document;
    const simdjson::error_code iterate_error = parser.iterate(line.data(), line.size(), allocated_bytes).get(document);
    if (iterate_error != simdjson::SUCCESS) {
        return tl::unexpected(ReadError(std::string("cannot parse the engine line: ") + simdjson::simdjson_error(iterate_error).what()));
    }
    ondemand::object root;
    const simdjson::error_code object_error = document.get_object().get(root);
    if (object_error != simdjson::SUCCESS) {
        return tl::unexpected(ReadError(std::string("the engine line is not a JSON object: ")
                                        + simdjson::simdjson_error(object_error).what()));
    }
    RawLine raw;
    if (ParseLine(root, raw) != simdjson::SUCCESS) {
        return tl::unexpected(ReadError(Describe("cannot parse the engine line", raw)));
    }

    KataGoPackage package;
    const std::optional<std::string> id = raw.has_id ? std::optional<std::string>(raw.id) : std::nullopt;
    const std::string_view where = raw.has_field ? raw.field : std::string_view();
    if (raw.has_error) {
        return tl::unexpected(ProtocolError("engine error" + (raw.has_field ? " on field " + Quoted(where) : std::string())
                                            + ": " + std::string(raw.error), id));
    }
    if (raw.has_warning) {
        if (raw.has_field && raw.field == "rules") {
            return tl::unexpected(EngineError{EngineErrorCode::kRulesOverridden,
                                              "engine replaced the rules: " + std::string(raw.warning), id,
                                              SubstitutedRules(raw.warning)});
        }
        return tl::unexpected(ProtocolError("engine warning" + (raw.has_field ? " on field " + Quoted(where) : std::string())
                                            + ": " + std::string(raw.warning), id));
    }
    if (raw.has_action) {
        package.is_control_echo = true;
        package.id = id.value_or("");
        return package;
    }
    if (!raw.has_id) {
        return tl::unexpected(ReadError("an analysis line without id"));
    }
    const KataGoQuery* query = find(context, raw.id);
    if (query == nullptr) {
        return tl::unexpected(ProtocolError(expected_id.empty()
                                                ? "no pending request has id " + Quoted(raw.id)
                                                : "the package belongs to query " + Quoted(raw.id) + ", not to "
                                                      + Quoted(expected_id),
                                            id));
    }
    if (!raw.has_turn || raw.turn_number < 0 || !raw.has_phase) {
        return tl::unexpected(ProtocolError("missing or invalid turnNumber/isDuringSearch", id));
    }
    const auto valid_eval = [](double rate, double score) {
        return rate >= 0.0 && rate <= 1.0 && std::isfinite(score);
    };
    if (!valid_eval(raw.root_winrate, raw.root_lead) ||
        std::any_of(raw.moves.begin(), raw.moves.end(), [&](const RawMove& m) {
            return !valid_eval(m.winrate, m.lead);
        })) {
        return tl::unexpected(ProtocolError("invalid winrate or scoreLead", id));
    }
    package.id = std::string(raw.id);
    package.turn_number = raw.turn_number;
    package.is_during_search = raw.is_during_search;
    if (raw.no_results) {
        package.result.no_results = true;
        return package;
    }
    if (!raw.has_root) {
        return tl::unexpected(ReadError("an analysis line without rootInfo"));
    }
    if (raw.root_visits < 0 || raw.root_visits > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return tl::unexpected(ReadError("rootInfo.visits is out of range"));
    }

    // The engine reports from BLACK's point of view; the defender's is the mirror image when it is White.
    const bool flip = query->defender_color == Color::kWhite;
    const auto winrate = [flip](const double black) { return flip ? 1.0 - black : black; };
    const auto lead = [flip](const double black) { return flip ? -black : black; };
    const auto ownership = [flip](const std::array<float, kBoardIntersections>& tensor) {
        if (!flip) {
            return tensor;
        }
        std::array<float, kBoardIntersections> mirrored{};
        for (std::size_t i = 0; i < tensor.size(); ++i) {
            mirrored[i] = -tensor[i];
        }
        return mirrored;
    };

    KataGoResult& result = package.result;
    result.root_visits = static_cast<std::uint32_t>(raw.root_visits);
    result.root_winrate_defender = winrate(raw.root_winrate);
    result.root_score_lead_defender = lead(raw.root_lead);
    if (raw.has_ownership) {
        result.root_ownership_defender = ownership(raw.ownership);
    }
    result.move_infos.reserve(raw.moves.size());
    for (const RawMove& move : raw.moves) {
        if (move.visits < 0 || move.visits > static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return tl::unexpected(ReadError("a moveInfos visits value is out of range"));
        }
        MoveEvalInfo info;
        info.move = move.move;
        info.visits = static_cast<std::uint32_t>(move.visits);
        info.winrate_defender = winrate(move.winrate);
        info.score_lead_defender = lead(move.lead);
        info.policy_prior = move.prior;
        info.pv = move.pv;
        if (move.has_ownership) {
            info.ownership_defender = ownership(move.ownership);
        }
        result.move_infos.push_back(std::move(info));
    }
    return package;
}

} // namespace
std::string ToKataGoLocation(const MoveOrPass move) {
    if (!move.is_valid()) {
        return {};
    }
    if (move.is_pass()) {
        return "pass";
    }
    const Coord coord = move.to_coord();
    std::string text;
    text.push_back(kGtpColumns[coord.col]);
    text += std::to_string(kDefaultBoardSize - coord.row);
    return text;
}

std::optional<MoveOrPass> FromKataGoLocation(const std::string_view text) {
    if (text == "pass") {
        return MoveOrPass::pass();
    }
    if (text.size() < 2 || text.size() > 3 || (text.size() == 3 && text[1] == '0')) {
        return std::nullopt;  // the engine never writes a leading zero
    }
    const std::size_t column = kGtpColumns.find(text.front());
    if (column == std::string_view::npos) {
        return std::nullopt;
    }
    int number = 0;
    for (std::size_t i = 1; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return std::nullopt;
        }
        number = number * 10 + (text[i] - '0');
    }
    if (number < 1 || number > kDefaultBoardSize) {
        return std::nullopt;
    }
    return MoveOrPass::from_coord(Coord{static_cast<std::uint8_t>(kDefaultBoardSize - number),
                                        static_cast<std::uint8_t>(column)});
}

Expected<std::string, EngineError> SerializeKataGoQuery(const KataGoQuery& query) {
    if (query.query_id.empty()) {
        return tl::unexpected(Refusal(query, "query_id must not be empty"));
    }
    if (query.rules != kRules) {
        return tl::unexpected(Refusal(query, "rules must be " + std::string(kRules) + ", got " + Quoted(query.rules)));
    }
    const BoardState& board = query.initial_framed_board;
    if (board.board_size != kDefaultBoardSize) {
        return tl::unexpected(Refusal(query, "initial_framed_board.board_size must be 19, got "
                                                 + std::to_string(board.board_size)));
    }
    if (!(board.black_stones & board.white_stones).empty()) {
        return tl::unexpected(Refusal(query, "initial_framed_board has points occupied by both colors"));
    }
    if (!IsPlayer(query.initial_player)) {
        return tl::unexpected(Refusal(query, "initial_player must be black or white"));
    }
    if (!IsPlayer(query.defender_color)) {
        return tl::unexpected(Refusal(query, "defender_color must be black or white"));
    }
    Color expected_player = query.initial_player;
    for (const ColoredMove& colored : query.moves) {
        if (!IsPlayer(colored.color) || !colored.move.is_valid()) {
            return tl::unexpected(Refusal(query, "moves must hold black or white moves with a location"));
        }
        if (colored.color != expected_player) {
            return tl::unexpected(Refusal(query, "moves must alternate colors starting with initial_player"));
        }
        expected_player = OppositeColor(expected_player);
    }
    if (!IsHalfInteger(query.calibrated_komi)) {
        return tl::unexpected(Refusal(query, "calibrated_komi must be an integer or half-integer in [-400, 400], got "
                                                 + std::to_string(query.calibrated_komi)));
    }
    if (query.max_visits == 0) {
        return tl::unexpected(Refusal(query, "max_visits must be at least 1"));
    }
    const bool restrict_black = !query.allow_moves_black.empty();
    const bool restrict_white = !query.allow_moves_white.empty();
    if (restrict_black != restrict_white) {
        return tl::unexpected(Refusal(query, "allow_moves_black and allow_moves_white must be restricted together: an "
                                             "unlisted player would be allowed every move"));
    }
    if (!AllPointsValid(query.allow_moves_black) || !AllPointsValid(query.allow_moves_white)) {
        return tl::unexpected(Refusal(query, "allow_moves_* must hold locations"));
    }
    if (query.allow_until_depth < 1 || query.allow_until_depth > kMaxUntilDepth) {
        return tl::unexpected(Refusal(query, "allow_until_depth must be in [1, 1000000000], got "
                                                 + std::to_string(query.allow_until_depth)));
    }
    const KataGoOverrideSettings& overrides = query.override_settings;
    if (!std::isfinite(overrides.wide_root_noise) || overrides.wide_root_noise < 0.0) {
        return tl::unexpected(Refusal(query, "wide_root_noise must be a finite non-negative number"));
    }
    for (const std::optional<double> value : {overrides.root_policy_temperature, overrides.root_fpu_reduction_max}) {
        if (value.has_value() && !std::isfinite(*value)) {
            return tl::unexpected(Refusal(query, "override settings must be finite numbers"));
        }
    }

    json request = json::object();
    request["id"] = query.query_id;
    request["rules"] = kRules;
    request["boardXSize"] = kDefaultBoardSize;
    request["boardYSize"] = kDefaultBoardSize;
    json stones = json::array();
    ForEachStone(board.black_stones, [&](const std::uint16_t index) {
        stones.push_back(json::array({"B", ToKataGoLocation(MoveOrPass{index})}));
    });
    ForEachStone(board.white_stones, [&](const std::uint16_t index) {
        stones.push_back(json::array({"W", ToKataGoLocation(MoveOrPass{index})}));
    });
    request["initialStones"] = std::move(stones);
    json moves = json::array();
    for (const ColoredMove& colored : query.moves) {
        moves.push_back(json::array({PlayerText(colored.color), ToKataGoLocation(colored.move)}));
    }
    request["moves"] = std::move(moves);
    request["initialPlayer"] = PlayerText(query.initial_player);
    request["komi"] = static_cast<double>(query.calibrated_komi);
    request["maxVisits"] = query.max_visits;
    request["includeOwnership"] = query.include_ownership;
    request["includeMovesOwnership"] = query.include_moves_ownership;
    if (restrict_black) {
        json allowed = json::array();
        allowed.push_back(json{{"moves", LocationList(query.allow_moves_black)}, {"player", "B"},
                               {"untilDepth", query.allow_until_depth}});
        allowed.push_back(json{{"moves", LocationList(query.allow_moves_white)}, {"player", "W"},
                               {"untilDepth", query.allow_until_depth}});
        request["allowMoves"] = std::move(allowed);
    }
    json settings = json::object();
    settings["wideRootNoise"] = overrides.wide_root_noise;
    if (overrides.root_policy_temperature.has_value()) {
        settings["rootPolicyTemperature"] = *overrides.root_policy_temperature;
    }
    if (overrides.root_fpu_reduction_max.has_value()) {
        settings["rootFpuReductionMax"] = *overrides.root_fpu_reduction_max;
    }
    if (overrides.root_num_symmetries_to_sample.has_value()) {
        settings["rootNumSymmetriesToSample"] = *overrides.root_num_symmetries_to_sample;
    }
    request["overrideSettings"] = std::move(settings);
    return request.dump();
}

Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser, const std::string_view line,
                                                     const std::size_t allocated_bytes, const KataGoQuery& query) {
    SingleQuery single{&query};
    return Parse(parser, line, allocated_bytes, &single, FindSingleQuery, query.query_id);
}

Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser, const std::string_view line,
                                                     const KataGoQuery& query) {
    std::string padded(line);
    padded.resize(line.size() + simdjson::SIMDJSON_PADDING, '\0');  // simdjson refuses an unpadded buffer outright
    return ParseKataGoLine(parser, std::string_view(padded.data(), line.size()), padded.size(), query);
}

Expected<KataGoPackage, EngineError> ParseKataGoLine(simdjson::ondemand::parser& parser, const std::string_view line,
                                                     const std::size_t allocated_bytes, void* context,
                                                     const KataGoQueryFinder find) {
    return Parse(parser, line, allocated_bytes, context, find, std::string_view());
}

} // namespace tsumego::v1
