#include "service/solver_service.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

#include "common/sgf_codec.hpp"

namespace tsumego::v1 {

namespace {

namespace net = boost::asio;
using json = nlohmann::json;
using Faults = std::optional<ProblemImportError>;

constexpr std::array<std::string_view, 5> kDefinedStatuses = {
    "kUnconditionalAlive", "kDefenderFavorableKo", "kSeki", "kDefenderUnfavorableKo", "kDead"};

// ---- names, as the schemas spell them ----------------------------------------------------------------------

[[nodiscard]] const char* LifeStatusName(const LifeStatus status) noexcept {
    switch (status) {
        case LifeStatus::kUnconditionalAlive: return "kUnconditionalAlive";
        case LifeStatus::kDefenderFavorableKo: return "kDefenderFavorableKo";
        case LifeStatus::kSeki: return "kSeki";
        case LifeStatus::kDefenderUnfavorableKo: return "kDefenderUnfavorableKo";
        case LifeStatus::kDead: return "kDead";
        case LifeStatus::kUnknown: return "kUnknown";
    }
    return "kUnknown";
}

[[nodiscard]] LifeStatus LifeStatusOf(const std::string_view name) noexcept {
    if (name == "kUnconditionalAlive") return LifeStatus::kUnconditionalAlive;
    if (name == "kDefenderFavorableKo") return LifeStatus::kDefenderFavorableKo;
    if (name == "kSeki") return LifeStatus::kSeki;
    if (name == "kDefenderUnfavorableKo") return LifeStatus::kDefenderUnfavorableKo;
    return LifeStatus::kDead;
}

[[nodiscard]] const char* EvidenceLevelName(const EvidenceLevel evidence) noexcept {
    switch (evidence) {
        case EvidenceLevel::kUnresolved: return "kUnresolved";
        case EvidenceLevel::kEngineEstimated: return "kEngineEstimated";
        case EvidenceLevel::kRuleProven: return "kRuleProven";
    }
    return "kUnresolved";
}

[[nodiscard]] const char* HistoryAssumptionName(const HistoryAssumption assumption) noexcept {
    switch (assumption) {
        case HistoryAssumption::kFreshSetup: return "kFreshSetup";
        case HistoryAssumption::kVerifiedHistory: return "kVerifiedHistory";
        case HistoryAssumption::kIncompleteKoOnly: return "kIncompleteKoOnly";
    }
    return "kFreshSetup";
}

[[nodiscard]] const char* StopReasonName(const StopReason reason) noexcept {
    switch (reason) {
        case StopReason::kRuleTerminated: return "kRuleTerminated";
        case StopReason::kSearchConverged: return "kSearchConverged";
        case StopReason::kBudgetExhausted: return "kBudgetExhausted";
        case StopReason::kTimeout: return "kTimeout";
        case StopReason::kCancelled: return "kCancelled";
        case StopReason::kFramingUnsupported: return "kFramingUnsupported";
        case StopReason::kEngineError: return "kEngineError";
        case StopReason::kIncompleteHistory: return "kIncompleteHistory";
        case StopReason::kInvalidHistory: return "kInvalidHistory";
        case StopReason::kAmbiguousGoal: return "kAmbiguousGoal";
        case StopReason::kInvalidProblemConfig: return "kInvalidProblemConfig";
    }
    return "kInvalidProblemConfig";
}

// "pass", or the two SGF letters of the point: the column first, as everywhere in the exchange format.
[[nodiscard]] std::string MoveName(const MoveOrPass move) {
    if (move.is_pass()) {
        return "pass";
    }
    const Coord coord = move.to_coord();
    std::string text(2U, 'a');
    text[0] = static_cast<char>('a' + coord.col);
    text[1] = static_cast<char>('a' + coord.row);
    return text;
}

// ---- the checks of one record, each the schema states once ---------------------------------------------------

[[nodiscard]] ProblemImportError Fault(std::string field, std::string reason) {
    return ProblemImportError{std::move(field), std::move(reason)};
}

// `^[a-s]{2}$`
[[nodiscard]] bool IsCoordText(const std::string_view text) noexcept {
    return text.size() == 2U && text[0] >= 'a' && text[0] <= 's' && text[1] >= 'a' && text[1] <= 's';
}

// `^([a-s]{2}|pass)$`
[[nodiscard]] bool IsMoveText(const std::string_view text) noexcept {
    return text == "pass" || IsCoordText(text);
}

// `^[A-Za-z0-9][A-Za-z0-9._/#-]*$`
[[nodiscard]] bool IsProblemIdText(const std::string_view text) noexcept {
    const auto letterOrDigit = [](const char ch) noexcept {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
    };
    if (text.empty() || !letterOrDigit(text.front())) {
        return false;
    }
    return std::all_of(text.begin() + 1, text.end(), [&](const char ch) noexcept {
        return letterOrDigit(ch) || ch == '.' || ch == '_' || ch == '/' || ch == '#' || ch == '-';
    });
}

[[nodiscard]] Coord CoordOf(const std::string_view text) noexcept {
    return Coord{static_cast<std::uint8_t>(text[1] - 'a'), static_cast<std::uint8_t>(text[0] - 'a')};
}

[[nodiscard]] MoveOrPass MoveOf(const std::string_view text) noexcept {
    return text == "pass" ? MoveOrPass::pass() : MoveOrPass::from_coord(CoordOf(text));
}

// The length of a string as the schema counts it: maxLength is in characters.
[[nodiscard]] std::size_t CharacterCount(const std::string& text) noexcept {
    return static_cast<std::size_t>(std::count_if(text.begin(), text.end(), [](const char ch) noexcept {
        return (static_cast<unsigned char>(ch) & 0xC0U) != 0x80U;
    }));
}

[[nodiscard]] const json* Find(const json& object, const std::string_view key) {
    const auto entry = object.find(key);
    return entry == object.end() ? nullptr : &*entry;
}

template <std::size_t N>
[[nodiscard]] bool Named(const std::string_view text, const std::array<std::string_view, N>& names) noexcept {
    return std::find(names.begin(), names.end(), text) != names.end();
}

template <std::size_t N>
[[nodiscard]] std::string JoinNames(const std::array<std::string_view, N>& names) {
    std::string text;
    for (std::size_t index = 0; index < N; ++index) {
        if (index > 0U) {
            text += index + 1U == N ? " or " : ", ";
        }
        text += names[index];
    }
    return text;
}

// Every key of `object` must be one of `known`.
template <std::size_t N>
[[nodiscard]] Faults CheckOnlyKeys(const json& object, const std::string_view where,
                                   const std::array<std::string_view, N>& known) {
    for (auto entry = object.begin(); entry != object.end(); ++entry) {
        if (!Named(entry.key(), known)) {
            return Fault(entry.key(), "is not a field of " + std::string(where));
        }
    }
    return std::nullopt;
}

[[nodiscard]] Faults CheckText(const json& value, const std::string_view key, const std::size_t max_length,
                               const bool mayBeEmpty = false) {
    if (!value.is_string()) {
        return Fault(std::string(key), "must be a string");
    }
    const std::string& text = value.get_ref<const std::string&>();
    if (text.empty() && !mayBeEmpty) {
        return Fault(std::string(key), "must not be empty");
    }
    if (CharacterCount(text) > max_length) {
        return Fault(std::string(key), "must hold at most " + std::to_string(max_length) + " characters");
    }
    return std::nullopt;
}

[[nodiscard]] Faults CheckFlag(const json& value, const std::string_view key) {
    if (!value.is_boolean()) {
        return Fault(std::string(key), "must be true or false");
    }
    return std::nullopt;
}

// An integer as the schema has it: written without a fraction or an exponent, and within [low, high].
[[nodiscard]] Faults CheckCount(const json& value, const std::string_view key, const std::int64_t low,
                                const std::int64_t high, std::uint32_t& out) {
    if (!value.is_number_integer()) {
        return Fault(std::string(key), "must be an integer, written without a fraction or an exponent");
    }
    const std::int64_t number = value.is_number_unsigned()
                                    ? static_cast<std::int64_t>(value.get<std::uint64_t>())
                                    : value.get<std::int64_t>();
    if (number < low || number > high) {
        return Fault(std::string(key),
                     "must be an integer in [" + std::to_string(low) + ", " + std::to_string(high) + "]");
    }
    out = static_cast<std::uint32_t>(number);
    return std::nullopt;
}

template <std::size_t N>
[[nodiscard]] Faults CheckChoice(const json& value, const std::string_view key,
                                 const std::array<std::string_view, N>& names, const bool nullAllowed) {
    if (value.is_null() && nullAllowed) {
        return std::nullopt;
    }
    if (!value.is_string() || !Named(value.get_ref<const std::string&>(), names)) {
        return Fault(std::string(key), "must be " + JoinNames(names) + (nullAllowed ? ", or null" : ""));
    }
    return std::nullopt;
}

// A list of coordinates, no two equal: the list is the mask.
[[nodiscard]] Faults CheckCoordList(const json& value, const std::string_view key, BitMask361& out) {
    if (!value.is_array() || value.empty() || value.size() > 361U) {
        return Fault(std::string(key), "must be a list of 1 to 361 coordinates");
    }
    BitMask361 points;
    for (const json& item : value) {
        if (!item.is_string() || !IsCoordText(item.get_ref<const std::string&>())) {
            return Fault(std::string(key), "must hold coordinates of two letters aa..ss");
        }
        points.set(CoordOf(item.get_ref<const std::string&>()));
    }
    if (points.count() != static_cast<std::uint32_t>(value.size())) {
        return Fault(std::string(key), "must not list a coordinate twice");
    }
    out = points;
    return std::nullopt;
}

constexpr std::string_view kFlatSetupRule =
    "must be one node of setup properties: no B or W move in it, no variation after it";

// One node of setup properties with PL on a 19x19 board: the board and the side to move.
[[nodiscard]] Faults ImportFlatSetup(const std::string& text, const std::string_view field, SgfRootSetup& out) {
    const Expected<SgfTree, SgfError> tree = ParseSgf(text);
    if (!tree) {
        return Fault(std::string(field), "is not an SGF game tree: " + tree.error().detail.reason);
    }
    if (tree->root.move.has_value() || !tree->root.children.empty()) {
        return Fault(std::string(field), std::string(kFlatSetupRule));
    }
    const Expected<SgfRootSetup, SgfError> setup = ExtractSgfRootSetup(*tree);
    if (!setup) {
        return Fault(std::string(field), setup.error().detail.reason);
    }
    if (setup->player_to_move != Color::kBlack && setup->player_to_move != Color::kWhite) {
        return Fault(std::string(field), "needs PL[B] or PL[W], the side to move");
    }
    // A board of another size is refused here rather than left to the solver, which answers kInvalidProblemConfig
    // for it: such a problem has no canonical input text, so no trajectory could be written for it.
    if (setup->board.board_size != kDefaultBoardSize) {
        return Fault(std::string(field), "is a board of " + std::to_string(setup->board.board_size) +
                                             " lines; only 19x19 is supported (kInvalidProblemConfig)");
    }
    out = std::move(*setup);
    return std::nullopt;
}

// `expected`, the annotation of the regression set: checked for shape, then left alone by the solve.
[[nodiscard]] Faults CheckRegressionExpected(const json& value) {
    static constexpr std::array<std::string_view, 8> kKeys = {
        "framing_supported", "framing_error", "invariant", "check", "expected_best_status",
        "expected_stop_reason", "accepted_first_moves", "notes"};
    static constexpr std::array<std::string_view, 5> kFramingErrors = {
        "kRoiTooLarge", "kOpenLadderEscapeRisk", "kKoBankInfeasible", "kFrameInvariantFailed", "kHistoryFrameConflict"};
    static constexpr std::array<std::string_view, 3> kInvariants = {
        "walls_benson_alive", "active_chain_topology_unchanged", "history_replay"};
    static constexpr std::array<std::string_view, 5> kChecks = {
        "support_scope", "ko_bank_four_step", "framing_invariants", "komi_calibration", "history_frame_conflict"};
    static constexpr std::array<std::string_view, 10> kStopReasons = {
        "kRuleTerminated", "kSearchConverged", "kBudgetExhausted", "kTimeout", "kFramingUnsupported", "kEngineError",
        "kIncompleteHistory", "kInvalidHistory", "kAmbiguousGoal", "kInvalidProblemConfig"};
    if (!value.is_object()) {
        return Fault("expected", "must be an object");
    }
    if (auto fault = CheckOnlyKeys(value, "expected", kKeys)) {
        return fault;
    }
    const json* supported = Find(value, "framing_supported");
    if (supported == nullptr) {
        return Fault("expected.framing_supported", "is required");
    }
    if (auto fault = CheckFlag(*supported, "expected.framing_supported")) {
        return fault;
    }
    const json* framingError = Find(value, "framing_error");
    if (framingError == nullptr && !supported->get<bool>()) {
        return Fault("expected.framing_error", "is required when expected.framing_supported is false");
    }
    if (framingError != nullptr) {
        if (auto fault = CheckChoice(*framingError, "expected.framing_error", kFramingErrors, true)) {
            return fault;
        }
    }
    if (const json* invariant = Find(value, "invariant")) {
        if (auto fault = CheckChoice(*invariant, "expected.invariant", kInvariants, true)) {
            return fault;
        }
    }
    if (const json* check = Find(value, "check")) {
        if (auto fault = CheckChoice(*check, "expected.check", kChecks, false)) {
            return fault;
        }
    }
    if (const json* status = Find(value, "expected_best_status")) {
        if (auto fault = CheckChoice(*status, "expected.expected_best_status", kDefinedStatuses, false)) {
            return fault;
        }
    }
    if (const json* reason = Find(value, "expected_stop_reason")) {
        if (auto fault = CheckChoice(*reason, "expected.expected_stop_reason", kStopReasons, false)) {
            return fault;
        }
    }
    if (const json* moves = Find(value, "accepted_first_moves")) {
        BitMask361 points;
        if (auto fault = CheckCoordList(*moves, "expected.accepted_first_moves", points)) {
            return fault;
        }
    }
    if (const json* notes = Find(value, "notes")) {
        if (auto fault = CheckText(*notes, "expected.notes", 2048U, true)) {
            return fault;
        }
    }
    return std::nullopt;
}

} // namespace

Expected<ImportedProblem, ProblemImportError> ImportProblemJsonLine(
    const std::string_view line,
    const SolverConfig& frozen_defaults) {
    static constexpr std::array<std::string_view, 17> kRecordKeys = {
        "problem_id", "sgf", "history_origin", "history_base_board", "pre_moves", "initial_ko_point", "target_coord",
        "target_zone", "polarity", "objective_mode", "acceptable_statuses", "survival_semantics", "preference_order",
        "optimize_sente_and_score", "budget", "purpose", "expected"};
    static constexpr std::array<std::string_view, 3> kHistoryOrigins = {"kSetupPosition", "kGameHistory",
                                                                        "kKoOnlyWithoutHistory"};
    static constexpr std::array<std::string_view, 3> kPolarities = {"kAuto", "kLive", "kKill"};
    static constexpr std::array<std::string_view, 2> kObjectiveModes = {"kFindBestStatus", "kFindSatisfyingMove"};
    static constexpr std::array<std::string_view, 2> kSurvivalSemantics = {"kLiveInZone", "kKeepOriginalChain"};
    static constexpr std::array<std::string_view, 2> kPreferenceOrders = {"kFavorableKoOverSeki", "kSekiOverKo"};
    static constexpr std::array<std::string_view, 7> kBudgetKeys = {
        "total_query_budget", "max_focus_queries", "max_tier2_queries", "max_fallback_queries", "min_candidate_visits",
        "tier2_max_plies", "timeout_ms"};
    // The range of each budget field, in the order of kBudgetKeys, and where it is kept.
    struct BudgetField {
        std::int64_t low;
        std::int64_t high;
        std::uint32_t QueryBudgetConfig::*member;
    };
    static constexpr std::array<BudgetField, 7> kBudgetFields = {{
        {1, 64, &QueryBudgetConfig::total_query_budget},
        {0, 64, &QueryBudgetConfig::max_focus_queries},
        {0, 64, &QueryBudgetConfig::max_tier2_queries},
        {0, 64, &QueryBudgetConfig::max_fallback_queries},
        {1, 100000, &QueryBudgetConfig::min_candidate_visits},
        {0, 256, &QueryBudgetConfig::tier2_max_plies},
        {1, 3600000, &QueryBudgetConfig::timeout_ms},
    }};
    constexpr std::string_view kPreMovesRule =
        "must be a list of 1 to 400 moves, each [\"B\" or \"W\", a coordinate of two letters aa..ss or \"pass\"]";

    // Every check gives the fault it met; the first one ends the read.
    const auto refuse = [](Faults fault) {
        return tl::unexpected(std::move(*fault));
    };

    // ---- the text ------------------------------------------------------------------------------------------
    // A byte-order mark at the head of a line: the JSON reader would pass over it, the bench reader does not.
    if (line.size() >= 3U && static_cast<unsigned char>(line[0]) == 0xEFU &&
        static_cast<unsigned char>(line[1]) == 0xBBU && static_cast<unsigned char>(line[2]) == 0xBFU) {
        return refuse(Fault("line", "begins with a UTF-8 byte-order mark, which is not allowed"));
    }
    if (std::all_of(line.begin(), line.end(), [](const char ch) noexcept {
            return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
        })) {
        return refuse(Fault("line", "is blank"));
    }
    // A NUL byte: the JSON reader takes it for the end of its input and passes over whatever follows it, so
    // the line is refused before anything is read.
    if (const std::size_t at = line.find('\0'); at != std::string::npos) {
        return refuse(Fault("line", "holds a NUL byte at offset " + std::to_string(at) + ": a line is text"));
    }
    // The keys of every object being read, outermost first: a key that appears twice in one object is refused.
    std::vector<std::unordered_set<std::string>> keys;
    std::string repeated;
    const json::parser_callback_t track = [&keys, &repeated](const int, const json::parse_event_t event,
                                                            json& parsed) {
        if (event == json::parse_event_t::object_start) {
            keys.emplace_back();
        } else if (event == json::parse_event_t::object_end) {
            keys.pop_back();
        } else if (event == json::parse_event_t::key) {
            if (!keys.back().insert(parsed.get<std::string>()).second && repeated.empty()) {
                repeated = parsed.get<std::string>();
            }
        }
        return true;
    };
    json root;
    try {
        root = json::parse(line.begin(), line.end(), track);
    } catch (const json::exception& error) {
        return refuse(Fault("line", std::string("is not JSON: ") + error.what()));
    }
    if (!root.is_object()) {
        return refuse(Fault("line", "is not a JSON object"));
    }
    if (!repeated.empty()) {
        return refuse(Fault(repeated, "appears twice in one object"));
    }
    if (auto fault = CheckOnlyKeys(root, "a problem record", kRecordKeys)) {
        return refuse(std::move(fault));
    }
    for (const std::string_view needed : {"problem_id", "sgf", "history_origin"}) {
        if (!root.contains(needed)) {
            return refuse(Fault(std::string(needed), "is required"));
        }
    }

    ImportedProblem imported;
    TsumegoProblem& problem = imported.problem;

    // ---- identity and board --------------------------------------------------------------------------------
    const json& id = root.at("problem_id");
    if (auto fault = CheckText(id, "problem_id", 128U)) {
        return refuse(std::move(fault));
    }
    if (!IsProblemIdText(id.get_ref<const std::string&>())) {
        return refuse(Fault("problem_id",
                            "must begin with a letter or a digit and hold only letters, digits and . _ / # -"));
    }
    imported.problem_id = id.get<std::string>();

    const json& sgf = root.at("sgf");
    if (auto fault = CheckText(sgf, "sgf", 20000U)) {
        return refuse(std::move(fault));
    }
    SgfRootSetup setup;
    if (auto fault = ImportFlatSetup(sgf.get_ref<const std::string&>(), "sgf", setup)) {
        return refuse(std::move(fault));
    }
    problem.initial_board = std::move(setup.board);
    problem.to_play = *setup.player_to_move;

    // ---- history -------------------------------------------------------------------------------------------
    const json& origin = root.at("history_origin");
    if (auto fault = CheckChoice(origin, "history_origin", kHistoryOrigins, false)) {
        return refuse(std::move(fault));
    }
    const std::string& originName = origin.get_ref<const std::string&>();
    const bool game = originName == "kGameHistory";
    const bool koOnly = originName == "kKoOnlyWithoutHistory";
    problem.history_origin = game   ? HistoryOrigin::kGameHistory
                             : koOnly ? HistoryOrigin::kKoOnlyWithoutHistory
                                      : HistoryOrigin::kSetupPosition;

    const json* baseText = Find(root, "history_base_board");
    const json* moves = Find(root, "pre_moves");
    if (!game) {
        if (baseText != nullptr) {
            return refuse(Fault("history_base_board", "is given, but history_origin is not kGameHistory"));
        }
        if (moves != nullptr) {
            return refuse(Fault("pre_moves", "is given, but history_origin is not kGameHistory"));
        }
    } else {
        if (moves == nullptr) {
            return refuse(Fault("pre_moves", "is required with history_origin=kGameHistory"));
        }
        if (!moves->is_array() || moves->empty() || moves->size() > 400U) {
            return refuse(Fault("pre_moves", std::string(kPreMovesRule)));
        }
        // An omitted base is the empty board with Black to play.
        SgfRootSetup base{BoardState{}, Color::kBlack};
        if (baseText != nullptr) {
            if (auto fault = CheckText(*baseText, "history_base_board", 20000U)) {
                return refuse(std::move(fault));
            }
            if (auto fault = ImportFlatSetup(baseText->get_ref<const std::string&>(), "history_base_board", base)) {
                return refuse(std::move(fault));
            }
        }
        std::vector<ColoredMove> preMoves;
        preMoves.reserve(moves->size());
        for (const json& item : *moves) {
            if (!item.is_array() || item.size() != 2U || !item[0].is_string() || !item[1].is_string()) {
                return refuse(Fault("pre_moves", std::string(kPreMovesRule)));
            }
            const std::string& colour = item[0].get_ref<const std::string&>();
            const std::string& move = item[1].get_ref<const std::string&>();
            if ((colour != "B" && colour != "W") || !IsMoveText(move)) {
                return refuse(Fault("pre_moves", std::string(kPreMovesRule)));
            }
            preMoves.push_back(ColoredMove{colour == "B" ? Color::kBlack : Color::kWhite, MoveOf(move)});
        }
        // A TsumegoProblem keeps the side to move of the base board only as the colour of the first move.
        if (base.player_to_move != preMoves.front().color) {
            return refuse(Fault("pre_moves", "must start with the side to move of history_base_board"));
        }
        problem.history_base_board = std::move(base.board);
        problem.pre_moves = std::move(preMoves);
    }

    const json* koPoint = Find(root, "initial_ko_point");
    if (!koOnly && koPoint != nullptr) {
        return refuse(Fault("initial_ko_point", "is given, but history_origin is not kKoOnlyWithoutHistory"));
    }
    if (koOnly) {
        if (koPoint == nullptr) {
            return refuse(Fault("initial_ko_point", "is required with history_origin=kKoOnlyWithoutHistory"));
        }
        if (!koPoint->is_string() || !IsCoordText(koPoint->get_ref<const std::string&>())) {
            return refuse(Fault("initial_ko_point", "must be a coordinate of two letters aa..ss"));
        }
        problem.initial_ko_point = CoordOf(koPoint->get_ref<const std::string&>());
    }

    // ---- target and goal -----------------------------------------------------------------------------------
    if (const json* target = Find(root, "target_coord")) {
        if (!target->is_string() || !IsCoordText(target->get_ref<const std::string&>())) {
            return refuse(Fault("target_coord", "must be a coordinate of two letters aa..ss"));
        }
        problem.target_coord = CoordOf(target->get_ref<const std::string&>());
    }
    if (const json* zone = Find(root, "target_zone")) {
        BitMask361 points;
        if (auto fault = CheckCoordList(*zone, "target_zone", points)) {
            return refuse(std::move(fault));
        }
        problem.target_zone = points;
    }

    if (const json* polarity = Find(root, "polarity")) {
        if (auto fault = CheckChoice(*polarity, "polarity", kPolarities, false)) {
            return refuse(std::move(fault));
        }
        const std::string& name = polarity->get_ref<const std::string&>();
        problem.polarity = name == "kLive"   ? ProblemPolarity::kLive
                           : name == "kKill" ? ProblemPolarity::kKill
                                             : ProblemPolarity::kAuto;
    }
    bool satisfying = false;
    if (const json* mode = Find(root, "objective_mode")) {
        if (auto fault = CheckChoice(*mode, "objective_mode", kObjectiveModes, false)) {
            return refuse(std::move(fault));
        }
        satisfying = mode->get_ref<const std::string&>() == "kFindSatisfyingMove";
        problem.objective_mode = satisfying ? QueryObjectiveMode::kFindSatisfyingMove
                                            : QueryObjectiveMode::kFindBestStatus;
    }
    const json* statuses = Find(root, "acceptable_statuses");
    if (statuses != nullptr && !satisfying) {
        return refuse(Fault("acceptable_statuses", "is given, but objective_mode is not kFindSatisfyingMove"));
    }
    if (satisfying) {
        if (statuses == nullptr) {
            return refuse(Fault("acceptable_statuses", "is required with objective_mode=kFindSatisfyingMove"));
        }
        const std::string rule = "must be a list of 1 to 5 of " + JoinNames(kDefinedStatuses);
        if (!statuses->is_array() || statuses->empty() || statuses->size() > 5U) {
            return refuse(Fault("acceptable_statuses", rule));
        }
        std::set<std::string> listed;
        for (const json& item : *statuses) {
            if (!item.is_string() || !Named(item.get_ref<const std::string&>(), kDefinedStatuses)) {
                return refuse(Fault("acceptable_statuses", rule));
            }
            if (!listed.insert(item.get<std::string>()).second) {
                return refuse(Fault("acceptable_statuses", "must not list " + item.get<std::string>() + " twice"));
            }
            problem.acceptable_statuses |= ToStatusBit(LifeStatusOf(item.get_ref<const std::string&>()));
        }
    }

    if (const json* semantics = Find(root, "survival_semantics")) {
        if (auto fault = CheckChoice(*semantics, "survival_semantics", kSurvivalSemantics, false)) {
            return refuse(std::move(fault));
        }
        problem.survival_semantics = semantics->get_ref<const std::string&>() == "kKeepOriginalChain"
                                          ? SurvivalSemantics::kKeepOriginalChain
                                          : SurvivalSemantics::kLiveInZone;
    }
    if (const json* order = Find(root, "preference_order")) {
        if (auto fault = CheckChoice(*order, "preference_order", kPreferenceOrders, false)) {
            return refuse(std::move(fault));
        }
        problem.preference_order = order->get_ref<const std::string&>() == "kSekiOverKo"
                                       ? LifePreferenceOrder::kSekiOverKo
                                       : LifePreferenceOrder::kFavorableKoOverSeki;
    }
    if (const json* optimize = Find(root, "optimize_sente_and_score")) {
        if (auto fault = CheckFlag(*optimize, "optimize_sente_and_score")) {
            return refuse(std::move(fault));
        }
        problem.optimize_sente_and_score = optimize->get<bool>();
    }

    // The frozen defaults, replaced field by field by what the record states.
    problem.budget = frozen_defaults.default_budget;
    if (const json* budget = Find(root, "budget")) {
        if (!budget->is_object() || budget->empty()) {
            return refuse(Fault("budget", "must be an object with one or more budget fields"));
        }
        if (auto fault = CheckOnlyKeys(*budget, "budget", kBudgetKeys)) {
            return refuse(std::move(fault));
        }
        for (std::size_t index = 0; index < kBudgetFields.size(); ++index) {
            const json* value = Find(*budget, kBudgetKeys[index]);
            if (value == nullptr) {
                continue;
            }
            std::uint32_t number = 0;
            if (auto fault = CheckCount(*value, "budget." + std::string(kBudgetKeys[index]), kBudgetFields[index].low,
                                        kBudgetFields[index].high, number)) {
                return refuse(std::move(fault));
            }
            problem.budget.*(kBudgetFields[index].member) = number;
        }
    }

    // ---- the annotations of the regression set -------------------------------------------------------------
    const json* purpose = Find(root, "purpose");
    const json* expected = Find(root, "expected");
    if ((purpose == nullptr) != (expected == nullptr)) {
        const std::string_view given = purpose == nullptr ? "expected" : "purpose";
        const std::string_view missing = purpose == nullptr ? "purpose" : "expected";
        return refuse(Fault(std::string(given), "is given without " + std::string(missing) + ": the two go together"));
    }
    if (purpose != nullptr) {
        if (auto fault = CheckText(*purpose, "purpose", 256U)) {
            return refuse(std::move(fault));
        }
    }
    if (expected != nullptr) {
        if (auto fault = CheckRegressionExpected(*expected)) {
            return refuse(std::move(fault));
        }
    }
    return imported;
}

std::string FormatEvalSummaryJson(const SolveReport& report, const std::string_view problem_id) {
    // The eleven fields, in the order the schema lists them.
    nlohmann::ordered_json moves = nlohmann::ordered_json::array();
    for (const MoveEvalSummary& candidate : report.best_moves) {
        moves.push_back(MoveName(candidate.move));
    }
    nlohmann::ordered_json line;
    line["problem_id"] = problem_id;
    line["best_status"] = LifeStatusName(report.best_status);
    line["evidence_level"] = EvidenceLevelName(report.evidence_level);
    line["best_moves"] = std::move(moves);
    line["goal_proving_move"] = report.goal_proving_move.has_value()
                                    ? nlohmann::ordered_json(MoveName(*report.goal_proving_move))
                                    : nlohmann::ordered_json(nullptr);
    line["status_goal_achieved"] = report.status_goal_achieved;
    line["tiebreak_optimization_completed"] = report.tiebreak_optimization_completed;
    line["all_candidates_evaluated"] = report.all_candidates_evaluated;
    line["root_optimality_confirmed"] = report.root_optimality_confirmed;
    line["history_assumption"] = HistoryAssumptionName(report.history_assumption);
    line["stop_reason"] = StopReasonName(report.stop_reason);
    return line.dump();
}

SolverServiceConfig SolverServiceConfig::FromManifest(const EngineManifest& manifest) {
    SolverServiceConfig config;
    config.solver_config = manifest.solver_config.value_or(SolverConfig{});
    config.framing_config = MakeFramingConfig(config.solver_config, manifest.framing.max_roi_area,
                                              manifest.framing.komi_alpha);
    // The framer keeps its own default when the manifest froze no version.
    if (!manifest.ko_threat_template_set_version.empty()) {
        config.framing_config.ko_threat_template_set_version = manifest.ko_threat_template_set_version;
    }
    config.override_settings = manifest.override_settings;
    config.manifest_sha256 = manifest.manifest_sha256;
    return config;
}

namespace {

[[nodiscard]] SolverServiceError ServiceError(const SolverServiceErrorCode code, std::string message) {
    return SolverServiceError{code, std::move(message)};
}

// The engine's own refusal, under the code the caller acts on: a manifest that cannot be started is a
// configuration, an engine that does not start is an engine fault.
[[nodiscard]] SolverServiceError FromEngineError(const EngineError& error) {
    return ServiceError(error.code == EngineErrorCode::kProtocolError ? SolverServiceErrorCode::kConfiguration
                                                                       : SolverServiceErrorCode::kEngine,
                        error.message);
}

[[nodiscard]] std::optional<SolverServiceError> CheckGuard(const SolverServiceOptions& options) {
    if (options.stop_grace.count() < 0 || options.abandon_grace.count() < 0) {
        return ServiceError(SolverServiceErrorCode::kConfiguration,
                            "the two grace periods of the guard must not be negative");
    }
    return std::nullopt;
}

// Forwards the solver's events to the caller's sink, for as long as `Solve` has not returned.
class ProgressGate final : public ISolveProgressSink {
public:
    void Attach(ISolveProgressSink* sink) noexcept { target_.store(sink, std::memory_order_release); }
    void Detach() noexcept { target_.store(nullptr, std::memory_order_release); }

    void on_progress(const SolveProgressEvent& event) noexcept override {
        if (ISolveProgressSink* sink = target_.load(std::memory_order_acquire); sink != nullptr) {
            sink->on_progress(event);
        }
    }

private:
    std::atomic<ISolveProgressSink*> target_{nullptr};
};

// ---- the thread of the service -------------------------------------------------------------------------------

// The stack of the service's thread. The solver's frames are deep, and far deeper in a Debug build than in
// a Release one: with the megabyte a thread gets by default, the first solve overflows it in Debug (the
// process ends with STATUS_STACK_OVERFLOW). The size is a reserve of address space; its pages are
// committed as they are touched.
constexpr std::size_t kServiceStackBytes = std::size_t{64U} << 20U;

// A thread with a stack of its own, to join or to detach: what the service needs of std::thread, which has
// no stack size to give. Windows: _beginthreadex; POSIX: pthread_create.
class ServiceThread {
public:
    using Function = std::function<void()>;

    ServiceThread() = default;

    ~ServiceThread() {
#ifdef _WIN32
        if (handle_ != nullptr) {
            ::CloseHandle(handle_);
        }
#else
        if (joinable_) {
            (void)pthread_detach(thread_);
        }
#endif
    }

    ServiceThread(const ServiceThread&) = delete;
    ServiceThread& operator=(const ServiceThread&) = delete;

    // False, with `fault`, when the thread could not be started.
    bool Start(Function function, std::string& fault) {
        // The function travels on the heap; the thread deletes it once it has taken it out.
        auto* const carried = new Function(std::move(function));
#ifdef _WIN32
        const std::uintptr_t handle =
            _beginthreadex(nullptr, static_cast<unsigned int>(kServiceStackBytes), &ServiceThread::Main, carried, 0U, nullptr);
        if (handle == 0U) {
            delete carried;
            fault = std::generic_category().message(errno);
            return false;
        }
        handle_ = reinterpret_cast<HANDLE>(handle);
#else
        pthread_attr_t attributes;
        if (int code = pthread_attr_init(&attributes); code != 0) {
            delete carried;
            fault = std::generic_category().message(code);
            return false;
        }
        (void)pthread_attr_setstacksize(&attributes, kServiceStackBytes);
        const int started = pthread_create(&thread_, &attributes, &ServiceThread::Main, carried);
        (void)pthread_attr_destroy(&attributes);
        if (started != 0) {
            delete carried;
            fault = std::generic_category().message(started);
            return false;
        }
        joinable_ = true;
#endif
        return true;
    }

    // Waits for the thread to end. Once.
    void Join() {
#ifdef _WIN32
        if (handle_ != nullptr) {
            (void)::WaitForSingleObject(handle_, INFINITE);
            ::CloseHandle(handle_);
            handle_ = nullptr;
        }
#else
        if (joinable_) {
            (void)pthread_join(thread_, nullptr);
            joinable_ = false;
        }
#endif
    }

    // Lets the thread outlive this object. Once.
    void Detach() {
#ifdef _WIN32
        if (handle_ != nullptr) {
            ::CloseHandle(handle_);
            handle_ = nullptr;
        }
#else
        if (joinable_) {
            (void)pthread_detach(thread_);
            joinable_ = false;
        }
#endif
    }

private:
#ifdef _WIN32
    static unsigned __stdcall Main(void* const argument) noexcept {
        Run(argument);
        return 0U;
    }

    HANDLE handle_ = nullptr;
#else
    static void* Main(void* const argument) noexcept {
        Run(argument);
        return nullptr;
    }

    pthread_t thread_{};
    bool joinable_ = false;
#endif

    static void Run(void* const argument) noexcept {
        auto* const carried = static_cast<Function*>(argument);
        const Function function = std::move(*carried);
        delete carried;
        function();
    }
};

} // namespace

// Everything the service owns. The thread that runs `io` holds the core too, so that a solve given up on
// cannot keep a destructor waiting: the core lives until the executor runs dry, or until the process ends.
struct TsumegoSolverService::Core {
    // What one solve shares between its caller and its coroutine. Both hold it, so that a solve the caller
    // has given up on still has a problem to read and a place to end.
    struct SolveState {
        explicit SolveState(const net::any_io_executor& executor)
            : future(promise.get_future()), soft(executor), hard(executor) {}

        // The one answer of the solve, handed over once; the caller waits on `future`.
        std::promise<Expected<SolveWithExportResult, SolverServiceError>> promise;
        std::future<Expected<SolveWithExportResult, SolverServiceError>> future;
        std::atomic<bool> finished{false};
        bool abandoned = false;                             // the caller was let go before the solve returned
        std::stop_source stop;                              // what the solver sees
        // The caller's stop, forwarded to it while `Solve` waits. (A stop_callback is never empty: it is
        // either registered on a token or not there.)
        std::optional<std::stop_callback<std::function<void()>>> link;
        ProgressGate gate;
        std::shared_ptr<const TsumegoProblem> problem;      // the coroutine's own copy
        std::string problem_id;
        net::steady_timer soft;                             // the solve's deadline and the grace after it
        net::steady_timer hard;                             // ... and the grace after that

        // Each ending is told once: after the caller has been answered, a later one has nobody left to tell.
        void Answer(Expected<SolveWithExportResult, SolverServiceError> answer) {
            if (finished.exchange(true, std::memory_order_acq_rel)) {
                return;
            }
            soft.cancel();
            hard.cancel();
            promise.set_value(std::move(answer));
        }

        void Fail(const std::exception_ptr error) {
            std::string message = "an exception that is not a std::exception";
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& reason) {
                message = reason.what();
            } catch (...) {
                // the message above stands
            }
            Answer(tl::unexpected(ServiceError(SolverServiceErrorCode::kSolveFailed,
                                               "the solve ended in an exception: " + message)));
        }
    };

    Core(SolverServiceConfig serviceConfig, const SolverServiceOptions& serviceOptions)
        : work(net::make_work_guard(io)), strand(net::make_strand(io)), config(std::move(serviceConfig)),
          options(serviceOptions) {}

    [[nodiscard]] IKataGoClient& Engine() const noexcept {
        return client != nullptr ? static_cast<IKataGoClient&>(*client) : *injected;
    }

    static void Run(std::shared_ptr<Core> core);
    static net::awaitable<void> RunSolve(std::shared_ptr<Core> core, std::shared_ptr<SolveState> state);

    // Stopped, and still not returned: the caller is let go, and the solve counts as abandoned until its
    // coroutine has ended.
    void Abandon(const std::shared_ptr<SolveState>& state, const std::chrono::milliseconds grace) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++abandoned;
            state->abandoned = true;
        }
        state->stop.request_stop();
        state->gate.Detach();
        state->Answer(tl::unexpected(ServiceError(
            SolverServiceErrorCode::kSolveHung,
            "stopped " + std::to_string(grace.count()) + " ms ago, and the solve has not returned")));
    }

    // The coroutine of the solve has ended.
    void Settled(const SolveState& state) {
        if (state.abandoned) {
            std::lock_guard<std::mutex> lock(mutex);
            --abandoned;
            idle.notify_all();
        }
    }

    // The executor comes first: the work guard and the strand are made from it.
    net::io_context io;
    net::executor_work_guard<net::io_context::executor_type> work;
    const net::strand<net::any_io_executor> strand;
    const SolverServiceConfig config;
    const SolverServiceOptions options;
    std::shared_ptr<IKataGoClient> injected;    // an engine the caller handed in, and goes on holding
    std::unique_ptr<KataGoClient> client;     // the engine the manifest started
    std::mutex mutex;                         // `active`, `closing`, `runDone` and `abandoned`
    std::condition_variable idle;
    std::set<SolveState*> active;
    std::size_t abandoned = 0;                // solves let go whose coroutine is still running
    bool closing = false;
    bool runDone = false;
    ServiceThread thread;                      // started last, with everything else in place
};

void TsumegoSolverService::Core::Run(std::shared_ptr<Core> core) {
    core->io.run();
    std::lock_guard<std::mutex> lock(core->mutex);
    core->runDone = true;
    core->idle.notify_all();
}

net::awaitable<void> TsumegoSolverService::Core::RunSolve(std::shared_ptr<Core> core,
                                                          std::shared_ptr<SolveState> state) {
    // The solver keeps the problem's deadline itself and returns within moments after it. The guard stands
    // beyond that, for a solve that does not.
    const std::chrono::milliseconds limit =
        std::chrono::milliseconds(state->problem->budget.timeout_ms) + core->options.stop_grace;
    state->soft.expires_after(limit);
    state->hard.expires_after(limit + core->options.abandon_grace);
    state->soft.async_wait([state](const boost::system::error_code& error) {
        if (!error) {
            state->stop.request_stop();
        }
    });
    state->hard.async_wait([core, state](const boost::system::error_code& error) {
        if (!error) {
            core->Abandon(state, core->options.abandon_grace);
        }
    });
    try {
        KataGoFramedSolverOptions options;
        options.solver_config = core->config.solver_config;
        options.framing_config = core->config.framing_config;
        options.override_settings = core->config.override_settings;
        options.problem_id = state->problem_id;
        options.manifest_sha256 = core->config.manifest_sha256;
        KataGoFramedSolver solver(core->Engine(), std::move(options));
        SolveWithExportResult result = co_await solver.async_solve_with_export(
            *state->problem, state->stop.get_token(), &state->gate);
        state->Answer(std::move(result));
    } catch (...) {
        state->Fail(std::current_exception());
    }
    core->Settled(*state);
}

Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> TsumegoSolverService::Launch(
    std::shared_ptr<Core> core) {
    // The thread holds the core too, so that it outlives the object when it has to.
    std::string fault;
    if (!core->thread.Start([core] { Core::Run(core); }, fault)) {
        return tl::unexpected(ServiceError(SolverServiceErrorCode::kEngine,
                                           "the service's thread could not be started: " + fault));
    }
    return std::unique_ptr<TsumegoSolverService>(new TsumegoSolverService(std::move(core)));
}

Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> TsumegoSolverService::Open(
    const EngineManifest& manifest,
    SolverServiceOptions options) {
    if (auto fault = CheckGuard(options)) {
        return tl::unexpected(std::move(*fault));
    }
    Expected<KataGoClientOptions, EngineError> engineOptions = KataGoClientOptionsFromManifest(manifest);
    if (!engineOptions) {
        return tl::unexpected(FromEngineError(engineOptions.error()));
    }
    Expected<std::unique_ptr<KataGoClient>, EngineError> engine = KataGoClient::Create(std::move(*engineOptions));
    if (!engine) {
        return tl::unexpected(FromEngineError(engine.error()));
    }
    const auto core = std::make_shared<Core>(SolverServiceConfig::FromManifest(manifest), options);
    core->client = std::move(*engine);
    return Launch(std::move(core));
}

Expected<std::unique_ptr<TsumegoSolverService>, SolverServiceError> TsumegoSolverService::Create(
    std::shared_ptr<IKataGoClient> engine,
    SolverServiceConfig config,
    SolverServiceOptions options) {
    if (auto fault = CheckGuard(options)) {
        return tl::unexpected(*fault);
    }
    if (engine == nullptr) {
        return tl::unexpected(ServiceError(SolverServiceErrorCode::kEngine, "no engine was given"));
    }
    const auto core = std::make_shared<Core>(std::move(config), options);
    core->injected = std::move(engine);
    return Launch(std::move(core));
}

TsumegoSolverService::TsumegoSolverService(std::shared_ptr<Core> core) noexcept : core_(std::move(core)) {}

TsumegoSolverService::~TsumegoSolverService() {
    Core& core = *core_;
    {
        std::lock_guard<std::mutex> lock(core.mutex);
        core.closing = true;
        for (Core::SolveState* state : core.active) {
            state->stop.request_stop();
        }
    }
    core.work.reset();
    // A solve that was given up on may hold the executor for good. The thread then keeps the core alive
    // and outlives this object; it ends with the process.
    std::unique_lock<std::mutex> lock(core.mutex);
    if (core.abandoned != 0U || !core.idle.wait_for(lock, std::chrono::seconds(15), [&] { return core.runDone; })) {
        core.thread.Detach();
        return;
    }
    lock.unlock();
    core.thread.Join();
}

Expected<SolveWithExportResult, SolverServiceError> TsumegoSolverService::Solve(
    const TsumegoProblem& problem,
    const std::string_view problem_id,
    const std::stop_token stop,
    ISolveProgressSink* sink) const {
    Core& core = *core_;
    const auto state = std::make_shared<Core::SolveState>(core.strand);
    state->problem = std::make_shared<const TsumegoProblem>(problem);
    state->problem_id = problem_id;
    state->gate.Attach(sink);
    {
        std::lock_guard<std::mutex> lock(core.mutex);
        if (core.closing) {
            state->gate.Detach();
            return tl::unexpected(ServiceError(SolverServiceErrorCode::kClosed, "the service is shutting down"));
        }
        core.active.insert(state.get());
    }
    // A token that is stopped already runs its callback at once.
    if (stop.stop_possible()) {
        state->link.emplace(stop, [held = state.get()]() noexcept { held->stop.request_stop(); });
    }
    net::co_spawn(core.strand, Core::RunSolve(core_, state), net::detached);
    const auto hung = [] {
        return tl::unexpected(ServiceError(SolverServiceErrorCode::kSolveHung, "the solve ended without an answer"));
    };
    Expected<SolveWithExportResult, SolverServiceError> outcome = hung();
    try {
        outcome = state->future.get();
    } catch (const std::future_error& error) {
        outcome = tl::unexpected(ServiceError(SolverServiceErrorCode::kSolveHung,
                                              std::string("the solve ended without an answer: ") + error.what()));
    }
    // The solver has returned: nothing more reaches the sink, and the caller's token is let go.
    state->gate.Detach();
    state->link.reset();
    {
        std::lock_guard<std::mutex> lock(core.mutex);
        core.active.erase(state.get());
    }
    return outcome;
}

const SolverServiceConfig& TsumegoSolverService::config() const noexcept { return core_->config; }

const KataGoClient* TsumegoSolverService::engine() const noexcept { return core_->client.get(); }

} // namespace tsumego::v1
