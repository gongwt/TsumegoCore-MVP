#include "framing/standalone_acceptance.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <unordered_set>

#include <nlohmann/json.hpp>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "picosha2.h"
#include "topology/topology_analyzer.hpp"

namespace tsumego::v1 {
namespace {

constexpr uint32_t kMinTotalBudget = 1U;
constexpr uint32_t kMaxTotalBudget = 64U;
constexpr uint32_t kMaxStageBudget = 64U;
constexpr uint32_t kMinVisits = 1U;
constexpr uint32_t kMaxVisits = 100000U;
constexpr uint32_t kMaxPlies = 256U;
constexpr uint32_t kMinTimeoutMs = 1U;
constexpr uint32_t kMaxTimeoutMs = 3600000U;

[[nodiscard]] StandaloneLoadError MakeLoadError(
    std::size_t line_no,
    std::string problem_id,
    std::string field,
    std::string message) {
    return StandaloneLoadError{
        .line_number = line_no,
        .problem_id = std::move(problem_id),
        .field = std::move(field),
        .message = std::move(message),
    };
}

[[nodiscard]] bool IsValidUtf8(std::string_view text) noexcept {
    const unsigned char* bytes = reinterpret_cast<const unsigned char*>(text.data());
    std::size_t i = 0U;
    while (i < text.size()) {
        const unsigned char c = bytes[i];
        if (c <= 0x7FU) {
            ++i;
            continue;
        }
        std::size_t len = 0U;
        uint32_t cp = 0U;
        if ((c & 0xE0U) == 0xC0U) {
            len = 2U;
            cp = c & 0x1FU;
            if (cp < 0x02U) {
                return false;
            }
        } else if ((c & 0xF0U) == 0xE0U) {
            len = 3U;
            cp = c & 0x0FU;
        } else if ((c & 0xF8U) == 0xF0U) {
            len = 4U;
            cp = c & 0x07U;
        } else {
            return false;
        }
        if (i + len > text.size()) {
            return false;
        }
        for (std::size_t j = 1U; j < len; ++j) {
            const unsigned char cont = bytes[i + j];
            if ((cont & 0xC0U) != 0x80U) {
                return false;
            }
            cp = (cp << 6U) | (cont & 0x3FU);
        }
        if ((len == 3U && cp < 0x800U) || (len == 4U && (cp < 0x10000U || cp > 0x10FFFFU)) ||
            (cp >= 0xD800U && cp <= 0xDFFFU)) {
            return false;
        }
        i += len;
    }
    return true;
}

[[nodiscard]] std::size_t CountUtf8CodePoints(std::string_view text) noexcept {
    std::size_t count = 0U;
    for (const char ch : text) {
        if ((static_cast<unsigned char>(ch) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

[[nodiscard]] bool IsValidProblemId(std::string_view id) noexcept {
    if (id.empty() || id.size() > 128U) {
        return false;
    }
    auto is_alnum = [](unsigned char ch) {
        return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
    };
    if (!is_alnum(static_cast<unsigned char>(id.front()))) {
        return false;
    }
    for (const unsigned char ch : id) {
        if (!is_alnum(ch) && ch != '.' && ch != '_' && ch != '/' && ch != '#' && ch != '-') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool IsValidHex64(std::string_view s) noexcept {
    if (s.size() != 64U) {
        return false;
    }
    for (const char ch : s) {
        const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string ToLowerHex(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'F') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

[[nodiscard]] bool ParseUnsignedIntField(
    const nlohmann::json& j,
    uint64_t min_val,
    uint64_t max_val,
    uint32_t* out) noexcept {
    if (j.is_boolean() || (!j.is_number_integer() && !j.is_number_unsigned())) {
        return false;
    }
    if (j.is_number_integer()) {
        const int64_t v = j.get<int64_t>();
        if (v < 0 || static_cast<uint64_t>(v) < min_val || static_cast<uint64_t>(v) > max_val) {
            return false;
        }
        *out = static_cast<uint32_t>(v);
        return true;
    }
    const uint64_t v = j.get<uint64_t>();
    if (v < min_val || v > max_val) {
        return false;
    }
    *out = static_cast<uint32_t>(v);
    return true;
}

[[nodiscard]] Expected<void, StandaloneLoadError> ValidateBudgetBounds(
    const QueryBudgetConfig& b,
    std::size_t line_no,
    const std::string& pid) {
    if (b.total_query_budget < kMinTotalBudget || b.total_query_budget > kMaxTotalBudget) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.total_query_budget", "total_query_budget must be in [1, 64]."));
    }
    if (b.max_focus_queries > kMaxStageBudget) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.max_focus_queries", "max_focus_queries must be in [0, 64]."));
    }
    if (b.max_tier2_queries > kMaxStageBudget) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.max_tier2_queries", "max_tier2_queries must be in [0, 64]."));
    }
    if (b.max_fallback_queries > kMaxStageBudget) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.max_fallback_queries", "max_fallback_queries must be in [0, 64]."));
    }
    if (b.min_candidate_visits < kMinVisits || b.min_candidate_visits > kMaxVisits) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.min_candidate_visits", "min_candidate_visits must be in [1, 100000]."));
    }
    if (b.tier2_max_plies > kMaxPlies) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.tier2_max_plies", "tier2_max_plies must be in [0, 256]."));
    }
    if (b.timeout_ms < kMinTimeoutMs || b.timeout_ms > kMaxTimeoutMs) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "budget.timeout_ms", "timeout_ms must be in [1, 3600000]."));
    }
    return {};
}

[[nodiscard]] Expected<SgfRootSetup, StandaloneLoadError> ParseFlatRootSgfField(
    std::string_view sgf_text,
    std::size_t line_no,
    const std::string& pid,
    std::string_view field_name) {
    if (sgf_text.empty() || CountUtf8CodePoints(sgf_text) > 20000U) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "SGF text must be between 1 and 20000 Unicode characters."));
    }
    auto parsed = ParseSgf(sgf_text);
    if (!parsed) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "Failed to parse SGF: " + parsed.error().detail.reason));
    }
    if (parsed->board_size != kDefaultBoardSize) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "SGF must have SZ[19] (board_size == 19)."));
    }
    if (!parsed->root.children.empty() || parsed->root.move.has_value()) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "SGF must be a flat single-node position without move children."));
    }
    auto setup = ExtractSgfRootSetup(*parsed);
    if (!setup) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "Failed to extract SGF setup: " + setup.error().detail.reason));
    }
    if (!setup->player_to_move.has_value() ||
        (*setup->player_to_move != Color::kBlack && *setup->player_to_move != Color::kWhite)) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, std::string(field_name), "SGF root must explicitly declare PL[B] or PL[W]."));
    }
    return *setup;
}

[[nodiscard]] std::optional<HistoryOrigin> ParseHistoryOrigin(std::string_view s) noexcept {
    if (s == "kSetupPosition") return HistoryOrigin::kSetupPosition;
    if (s == "kGameHistory") return HistoryOrigin::kGameHistory;
    if (s == "kKoOnlyWithoutHistory") return HistoryOrigin::kKoOnlyWithoutHistory;
    return std::nullopt;
}

[[nodiscard]] std::optional<ProblemPolarity> ParsePolarity(std::string_view s) noexcept {
    if (s == "kAuto") return ProblemPolarity::kAuto;
    if (s == "kLive") return ProblemPolarity::kLive;
    if (s == "kKill") return ProblemPolarity::kKill;
    return std::nullopt;
}

[[nodiscard]] std::optional<QueryObjectiveMode> ParseObjectiveMode(std::string_view s) noexcept {
    if (s == "kFindBestStatus") return QueryObjectiveMode::kFindBestStatus;
    if (s == "kFindSatisfyingMove") return QueryObjectiveMode::kFindSatisfyingMove;
    return std::nullopt;
}

[[nodiscard]] std::optional<LifeStatus> ParseDefinedLifeStatus(std::string_view s) noexcept {
    if (s == "kUnconditionalAlive") return LifeStatus::kUnconditionalAlive;
    if (s == "kDefenderFavorableKo") return LifeStatus::kDefenderFavorableKo;
    if (s == "kSeki") return LifeStatus::kSeki;
    if (s == "kDefenderUnfavorableKo") return LifeStatus::kDefenderUnfavorableKo;
    if (s == "kDead") return LifeStatus::kDead;
    return std::nullopt;
}

[[nodiscard]] std::optional<SurvivalSemantics> ParseSurvivalSemantics(std::string_view s) noexcept {
    if (s == "kLiveInZone") return SurvivalSemantics::kLiveInZone;
    if (s == "kKeepOriginalChain") return SurvivalSemantics::kKeepOriginalChain;
    return std::nullopt;
}

[[nodiscard]] std::optional<LifePreferenceOrder> ParsePreferenceOrder(std::string_view s) noexcept {
    if (s == "kFavorableKoOverSeki") return LifePreferenceOrder::kFavorableKoOverSeki;
    if (s == "kSekiOverKo") return LifePreferenceOrder::kSekiOverKo;
    return std::nullopt;
}

[[nodiscard]] std::optional<FramingError> ParseFramingError(std::string_view s) noexcept {
    if (s == "kRoiTooLarge") return FramingError::kRoiTooLarge;
    if (s == "kOpenLadderEscapeRisk") return FramingError::kOpenLadderEscapeRisk;
    if (s == "kKoBankInfeasible") return FramingError::kKoBankInfeasible;
    if (s == "kFrameInvariantFailed") return FramingError::kFrameInvariantFailed;
    if (s == "kHistoryFrameConflict") return FramingError::kHistoryFrameConflict;
    return std::nullopt;
}

[[nodiscard]] std::optional<StopReason> ParseStopReason(std::string_view s) noexcept {
    if (s == "kRuleTerminated") return StopReason::kRuleTerminated;
    if (s == "kSearchConverged") return StopReason::kSearchConverged;
    if (s == "kBudgetExhausted") return StopReason::kBudgetExhausted;
    if (s == "kTimeout") return StopReason::kTimeout;
    if (s == "kCancelled") return StopReason::kCancelled;
    if (s == "kFramingUnsupported") return StopReason::kFramingUnsupported;
    if (s == "kEngineError") return StopReason::kEngineError;
    if (s == "kIncompleteHistory") return StopReason::kIncompleteHistory;
    if (s == "kInvalidHistory") return StopReason::kInvalidHistory;
    if (s == "kAmbiguousGoal") return StopReason::kAmbiguousGoal;
    if (s == "kInvalidProblemConfig") return StopReason::kInvalidProblemConfig;
    return std::nullopt;
}

[[nodiscard]] std::string FramingErrorName(FramingError err) {
    switch (err) {
        case FramingError::kRoiTooLarge: return "kRoiTooLarge";
        case FramingError::kOpenLadderEscapeRisk: return "kOpenLadderEscapeRisk";
        case FramingError::kKoBankInfeasible: return "kKoBankInfeasible";
        case FramingError::kFrameInvariantFailed: return "kFrameInvariantFailed";
        case FramingError::kHistoryFrameConflict: return "kHistoryFrameConflict";
    }
    return "unknown";
}

[[nodiscard]] std::string ProbeVariantName(ProbeVariant v) {
    switch (v) {
        case ProbeVariant::kStrict: return "strict";
        case ProbeVariant::kLenient: return "lenient";
        case ProbeVariant::kEqual: return "equal";
    }
    return "unknown";
}

[[nodiscard]] std::string StopReasonName(StopReason r) {
    switch (r) {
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
    return "unknown";
}

[[nodiscard]] Expected<StandaloneRegressionCase, StandaloneLoadError> ParseSingleJsonlRecord(
    const std::string& raw_line,
    std::size_t line_no,
    const QueryBudgetConfig& default_budget) {
    nlohmann::json obj;
    try {
        obj = nlohmann::json::parse(raw_line);
    } catch (const nlohmann::json::exception& e) {
        return tl::unexpected(MakeLoadError(
            line_no, "", "json", std::string("Invalid JSON value or syntax: ") + e.what()));
    } catch (const std::exception& e) {
        return tl::unexpected(MakeLoadError(
            line_no, "", "json", std::string("Invalid JSON record: ") + e.what()));
    }
    if (!obj.is_object()) {
        return tl::unexpected(MakeLoadError(line_no, "", "json", "JSONL line must be an object."));
    }

    static const std::unordered_set<std::string_view> kAllowedTopKeys = {
        "problem_id", "sgf", "history_origin", "history_base_board", "pre_moves",
        "initial_ko_point", "target_coord", "target_zone", "polarity", "objective_mode",
        "acceptable_statuses", "survival_semantics", "preference_order",
        "optimize_sente_and_score", "budget", "purpose", "expected",
    };
    for (const auto& [k, _v] : obj.items()) {
        if (!kAllowedTopKeys.contains(k)) {
            return tl::unexpected(MakeLoadError(
                line_no, "", k, "Unknown top-level field (additionalProperties: false)."));
        }
    }

    if (!obj.contains("problem_id") || !obj.at("problem_id").is_string()) {
        return tl::unexpected(MakeLoadError(line_no, "", "problem_id", "Missing string problem_id."));
    }
    const std::string pid = obj.at("problem_id").get<std::string>();
    if (!IsValidProblemId(pid)) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "problem_id", "problem_id fails required pattern/length constraints."));
    }

    for (const char* req : {"sgf", "history_origin", "purpose", "expected"}) {
        if (!obj.contains(req)) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, req, std::string("Missing required regression field: ") + req));
        }
    }

    if (!obj.at("sgf").is_string()) {
        return tl::unexpected(MakeLoadError(line_no, pid, "sgf", "sgf must be a string."));
    }
    auto root_setup = ParseFlatRootSgfField(
        obj.at("sgf").get<std::string>(), line_no, pid, "sgf");
    if (!root_setup) {
        return tl::unexpected(std::move(root_setup.error()));
    }

    if (!obj.at("history_origin").is_string()) {
        return tl::unexpected(MakeLoadError(line_no, pid, "history_origin", "history_origin must be a string."));
    }
    const auto hist_origin = ParseHistoryOrigin(obj.at("history_origin").get<std::string>());
    if (!hist_origin.has_value()) {
        return tl::unexpected(MakeLoadError(line_no, pid, "history_origin", "Invalid history_origin enum value."));
    }

    if (!obj.at("purpose").is_string()) {
        return tl::unexpected(MakeLoadError(line_no, pid, "purpose", "purpose must be a non-empty string."));
    }
    const std::string purpose = obj.at("purpose").get<std::string>();
    const std::size_t purpose_cp = CountUtf8CodePoints(purpose);
    if (purpose_cp == 0U || purpose_cp > 256U) {
        return tl::unexpected(MakeLoadError(line_no, pid, "purpose", "purpose length must be in [1, 256] Unicode characters."));
    }

    TsumegoProblem prob;
    prob.initial_board = root_setup->board;
    prob.to_play = *root_setup->player_to_move;
    prob.history_origin = *hist_origin;
    prob.budget = default_budget;

    // Conditional history checks aligned 1:1 with problem_jsonl.schema.json
    const bool has_pre = obj.contains("pre_moves");
    const bool has_base = obj.contains("history_base_board");
    const bool has_ko = obj.contains("initial_ko_point");
    if (*hist_origin == HistoryOrigin::kGameHistory) {
        if (!has_pre) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "pre_moves", "kGameHistory requires non-empty pre_moves."));
        }
        if (has_ko) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "initial_ko_point", "initial_ko_point is forbidden under kGameHistory."));
        }
        Color base_to_play = Color::kBlack;
        if (has_base) {
            if (!obj.at("history_base_board").is_string()) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "history_base_board", "history_base_board must be an SGF string."));
            }
            auto base_setup = ParseFlatRootSgfField(
                obj.at("history_base_board").get<std::string>(), line_no, pid, "history_base_board");
            if (!base_setup) {
                return tl::unexpected(std::move(base_setup.error()));
            }
            prob.history_base_board = base_setup->board;
            base_to_play = *base_setup->player_to_move;
        } else {
            BoardState empty_base;
            empty_base.board_size = kDefaultBoardSize;
            SyncPositionHash(empty_base);
            prob.history_base_board = empty_base;
            base_to_play = Color::kBlack;
        }
        const auto& pm_arr = obj.at("pre_moves");
        if (!pm_arr.is_array() || pm_arr.empty() || pm_arr.size() > 400U) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "pre_moves", "pre_moves must be an array of 1..400 [color, move] pairs."));
        }
        for (const auto& item : pm_arr) {
            if (!item.is_array() || item.size() != 2U || !item[0].is_string() || !item[1].is_string()) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "pre_moves", "Each pre_moves entry must be [\"B\"|\"W\", \"aa\"|\"pass\"]."));
            }
            const std::string c_str = item[0].get<std::string>();
            const std::string m_str = item[1].get<std::string>();
            if (c_str != "B" && c_str != "W") {
                return tl::unexpected(MakeLoadError(line_no, pid, "pre_moves", "Move color must be B or W."));
            }
            MoveOrPass mv;
            if (m_str == "pass") {
                mv = MoveOrPass::pass();
            } else {
                const auto coord = ParseSgfCoord(m_str);
                if (!coord) {
                    return tl::unexpected(MakeLoadError(
                        line_no, pid, "pre_moves", "Invalid pre_move SGF coord: " + m_str));
                }
                mv = MoveOrPass::from_coord(*coord);
            }
            prob.pre_moves.push_back(ColoredMove{
                .color = (c_str == "B") ? Color::kBlack : Color::kWhite,
                .move = mv,
            });
        }
        if (prob.pre_moves.front().color != base_to_play) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "pre_moves",
                "pre_moves must start with the side to move of history_base_board."));
        }
        for (std::size_t idx = 1U; idx < prob.pre_moves.size(); ++idx) {
            if (prob.pre_moves[idx].color == prob.pre_moves[idx - 1U].color) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "pre_moves",
                    "pre_moves colors must alternate strictly between B and W."));
            }
        }
        if (prob.pre_moves.back().color != OppositeColor(prob.to_play)) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "pre_moves",
                "The last pre_moves entry must be played by the opponent of the side to move."));
        }
    } else if (*hist_origin == HistoryOrigin::kKoOnlyWithoutHistory) {
        if (!has_ko) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "initial_ko_point", "kKoOnlyWithoutHistory requires initial_ko_point."));
        }
        if (has_pre || has_base) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "pre_moves", "pre_moves / history_base_board forbidden under kKoOnlyWithoutHistory."));
        }
        if (!obj.at("initial_ko_point").is_string()) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "initial_ko_point", "initial_ko_point must be a valid coord string."));
        }
        const auto ko_coord = ParseSgfCoord(obj.at("initial_ko_point").get<std::string>());
        if (!ko_coord) {
            return tl::unexpected(MakeLoadError(line_no, pid, "initial_ko_point", "Invalid SGF coord."));
        }
        prob.initial_ko_point = *ko_coord;
    } else {
        if (has_pre || has_base || has_ko) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "history_origin",
                "kSetupPosition forbids pre_moves, history_base_board, and initial_ko_point."));
        }
    }

    if (obj.contains("target_coord")) {
        if (!obj.at("target_coord").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "target_coord", "target_coord must be a string."));
        }
        const auto tc = ParseSgfCoord(obj.at("target_coord").get<std::string>());
        if (!tc) {
            return tl::unexpected(MakeLoadError(line_no, pid, "target_coord", "Invalid target_coord SGF coord."));
        }
        prob.target_coord = *tc;
    }

    if (obj.contains("target_zone")) {
        const auto& tz_arr = obj.at("target_zone");
        if (!tz_arr.is_array() || tz_arr.empty() || tz_arr.size() > kBoardIntersections) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "target_zone", "target_zone must be an array of 1..361 unique coords."));
        }
        BitMask361 tz;
        for (const auto& pt : tz_arr) {
            if (!pt.is_string()) {
                return tl::unexpected(MakeLoadError(line_no, pid, "target_zone", "target_zone entries must be strings."));
            }
            const auto c = ParseSgfCoord(pt.get<std::string>());
            if (!c) {
                return tl::unexpected(MakeLoadError(line_no, pid, "target_zone", "Invalid coord in target_zone."));
            }
            if (tz.test(*c)) {
                return tl::unexpected(MakeLoadError(line_no, pid, "target_zone", "Duplicate coord in target_zone."));
            }
            tz.set(*c);
        }
        prob.target_zone = tz;
    }

    if (obj.contains("polarity")) {
        if (!obj.at("polarity").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "polarity", "polarity must be a string."));
        }
        const auto pol = ParsePolarity(obj.at("polarity").get<std::string>());
        if (!pol.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "polarity", "Invalid polarity enum value."));
        }
        prob.polarity = *pol;
    }

    if (obj.contains("objective_mode")) {
        if (!obj.at("objective_mode").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "objective_mode", "objective_mode must be a string."));
        }
        const auto om = ParseObjectiveMode(obj.at("objective_mode").get<std::string>());
        if (!om.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "objective_mode", "Invalid objective_mode enum value."));
        }
        prob.objective_mode = *om;
    }

    if (prob.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        if (!obj.contains("acceptable_statuses") || !obj.at("acceptable_statuses").is_array()) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "acceptable_statuses", "kFindSatisfyingMove requires acceptable_statuses array."));
        }
        const auto& acc = obj.at("acceptable_statuses");
        if (acc.empty() || acc.size() > 5U) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "acceptable_statuses", "acceptable_statuses must contain 1..5 unique statuses."));
        }
        LifeStatusMask mask = 0U;
        for (const auto& s : acc) {
            if (!s.is_string()) {
                return tl::unexpected(MakeLoadError(line_no, pid, "acceptable_statuses", "Status entries must be strings."));
            }
            const auto st = ParseDefinedLifeStatus(s.get<std::string>());
            if (!st.has_value()) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "acceptable_statuses", "Invalid defined life status in acceptable_statuses."));
            }
            const LifeStatusMask bit = ToStatusBit(*st);
            if ((mask & bit) != 0U) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "acceptable_statuses", "Duplicate status in acceptable_statuses."));
            }
            mask |= bit;
        }
        prob.acceptable_statuses = mask;
    } else if (obj.contains("acceptable_statuses")) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "acceptable_statuses", "acceptable_statuses is only allowed under kFindSatisfyingMove."));
    }

    if (obj.contains("survival_semantics")) {
        if (!obj.at("survival_semantics").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "survival_semantics", "survival_semantics must be a string."));
        }
        const auto sem = ParseSurvivalSemantics(obj.at("survival_semantics").get<std::string>());
        if (!sem.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "survival_semantics", "Invalid survival_semantics enum."));
        }
        prob.survival_semantics = *sem;
    }

    if (obj.contains("preference_order")) {
        if (!obj.at("preference_order").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "preference_order", "preference_order must be a string."));
        }
        const auto pref = ParsePreferenceOrder(obj.at("preference_order").get<std::string>());
        if (!pref.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "preference_order", "Invalid preference_order enum."));
        }
        prob.preference_order = *pref;
    }

    if (obj.contains("optimize_sente_and_score")) {
        if (!obj.at("optimize_sente_and_score").is_boolean()) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "optimize_sente_and_score", "optimize_sente_and_score must be a boolean."));
        }
        prob.optimize_sente_and_score = obj.at("optimize_sente_and_score").get<bool>();
    }

    if (obj.contains("budget")) {
        const auto& b_obj = obj.at("budget");
        if (!b_obj.is_object() || b_obj.empty()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "budget", "budget must be a non-empty object."));
        }
        static const std::unordered_set<std::string_view> kAllowedBudgetKeys = {
            "total_query_budget", "max_focus_queries", "max_tier2_queries", "max_fallback_queries",
            "min_candidate_visits", "tier2_max_plies", "timeout_ms",
        };
        for (const auto& [bk, bv] : b_obj.items()) {
            if (!kAllowedBudgetKeys.contains(bk)) {
                return tl::unexpected(MakeLoadError(
                    line_no, pid, "budget." + bk, "Unknown budget key."));
            }
            if (bk == "total_query_budget") {
                if (!ParseUnsignedIntField(bv, kMinTotalBudget, kMaxTotalBudget, &prob.budget.total_query_budget)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.total_query_budget", "Out of bounds [1, 64]."));
                }
            } else if (bk == "max_focus_queries") {
                if (!ParseUnsignedIntField(bv, 0U, kMaxStageBudget, &prob.budget.max_focus_queries)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.max_focus_queries", "Out of bounds [0, 64]."));
                }
            } else if (bk == "max_tier2_queries") {
                if (!ParseUnsignedIntField(bv, 0U, kMaxStageBudget, &prob.budget.max_tier2_queries)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.max_tier2_queries", "Out of bounds [0, 64]."));
                }
            } else if (bk == "max_fallback_queries") {
                if (!ParseUnsignedIntField(bv, 0U, kMaxStageBudget, &prob.budget.max_fallback_queries)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.max_fallback_queries", "Out of bounds [0, 64]."));
                }
            } else if (bk == "min_candidate_visits") {
                if (!ParseUnsignedIntField(bv, kMinVisits, kMaxVisits, &prob.budget.min_candidate_visits)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.min_candidate_visits", "Out of bounds [1, 100000]."));
                }
            } else if (bk == "tier2_max_plies") {
                if (!ParseUnsignedIntField(bv, 0U, kMaxPlies, &prob.budget.tier2_max_plies)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.tier2_max_plies", "Out of bounds [0, 256]."));
                }
            } else if (bk == "timeout_ms") {
                if (!ParseUnsignedIntField(bv, kMinTimeoutMs, kMaxTimeoutMs, &prob.budget.timeout_ms)) {
                    return tl::unexpected(MakeLoadError(line_no, pid, "budget.timeout_ms", "Out of bounds [1, 3600000]."));
                }
            }
        }
    }
    if (auto b_ok = ValidateBudgetBounds(prob.budget, line_no, pid); !b_ok) {
        return tl::unexpected(std::move(b_ok.error()));
    }

    // Parse `expected` object strictly against $defs/regression_expected.
    const auto& exp_obj = obj.at("expected");
    if (!exp_obj.is_object()) {
        return tl::unexpected(MakeLoadError(line_no, pid, "expected", "expected must be an object."));
    }
    static const std::unordered_set<std::string_view> kAllowedExpectedKeys = {
        "framing_supported", "framing_error", "invariant", "check",
        "expected_best_status", "expected_stop_reason", "accepted_first_moves", "notes",
    };
    for (const auto& [ek, _ev] : exp_obj.items()) {
        if (!kAllowedExpectedKeys.contains(ek)) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "expected." + ek, "Unknown expected key (additionalProperties: false)."));
        }
    }
    if (!exp_obj.contains("framing_supported") || !exp_obj.at("framing_supported").is_boolean()) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "expected.framing_supported", "expected.framing_supported boolean is required."));
    }

    StandaloneExpectedAnnotation expected;
    expected.framing_supported = exp_obj.at("framing_supported").get<bool>();

    if (exp_obj.contains("framing_error") && !exp_obj.at("framing_error").is_null()) {
        if (!exp_obj.at("framing_error").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.framing_error", "framing_error must be string or null."));
        }
        const auto fe = ParseFramingError(exp_obj.at("framing_error").get<std::string>());
        if (!fe.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.framing_error", "Invalid framing_error enum value."));
        }
        expected.framing_error = *fe;
    }
    if (!expected.framing_supported && !exp_obj.contains("framing_error")) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "expected.framing_error", "framing_supported=false requires framing_error key."));
    }
    if (expected.framing_supported && expected.framing_error.has_value()) {
        return tl::unexpected(MakeLoadError(
            line_no, pid, "expected.framing_error", "framing_supported=true cannot have non-null framing_error."));
    }

    if (exp_obj.contains("invariant") && !exp_obj.at("invariant").is_null()) {
        if (!exp_obj.at("invariant").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.invariant", "invariant must be string or null."));
        }
        const std::string inv = exp_obj.at("invariant").get<std::string>();
        if (inv != "walls_benson_alive" && inv != "active_chain_topology_unchanged" &&
            inv != "history_replay") {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.invariant", "Invalid invariant enum."));
        }
        expected.invariant = inv;
    }
    if (exp_obj.contains("check")) {
        if (!exp_obj.at("check").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.check", "check must be a string."));
        }
        const std::string chk = exp_obj.at("check").get<std::string>();
        if (chk != "support_scope" && chk != "ko_bank_four_step" &&
            chk != "framing_invariants" && chk != "komi_calibration" &&
            chk != "history_frame_conflict") {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.check", "Invalid check enum."));
        }
        expected.check = chk;
    }
    if (exp_obj.contains("expected_best_status")) {
        if (!exp_obj.at("expected_best_status").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.expected_best_status", "Must be a string."));
        }
        const auto st = ParseDefinedLifeStatus(exp_obj.at("expected_best_status").get<std::string>());
        if (!st.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.expected_best_status", "Invalid LifeStatus."));
        }
        expected.expected_best_status = *st;
    }
    if (exp_obj.contains("expected_stop_reason")) {
        if (!exp_obj.at("expected_stop_reason").is_string()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.expected_stop_reason", "Must be a string."));
        }
        const auto sr = ParseStopReason(exp_obj.at("expected_stop_reason").get<std::string>());
        if (!sr.has_value()) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.expected_stop_reason", "Invalid StopReason."));
        }
        expected.expected_stop_reason = *sr;
    }
    if (exp_obj.contains("accepted_first_moves")) {
        const auto& mvs = exp_obj.at("accepted_first_moves");
        if (!mvs.is_array() || mvs.empty() || mvs.size() > kBoardIntersections) {
            return tl::unexpected(MakeLoadError(line_no, pid, "expected.accepted_first_moves", "Must be 1..361 unique coords."));
        }
        BitMask361 seen_mvs;
        for (const auto& m : mvs) {
            if (!m.is_string()) {
                return tl::unexpected(MakeLoadError(line_no, pid, "expected.accepted_first_moves", "Entries must be strings."));
            }
            const auto c = ParseSgfCoord(m.get<std::string>());
            if (!c || seen_mvs.test(*c)) {
                return tl::unexpected(MakeLoadError(line_no, pid, "expected.accepted_first_moves", "Invalid or duplicate coord."));
            }
            seen_mvs.set(*c);
            expected.accepted_first_moves.push_back(*c);
        }
    }
    if (exp_obj.contains("notes")) {
        if (!exp_obj.at("notes").is_string() ||
            CountUtf8CodePoints(exp_obj.at("notes").get<std::string>()) > 2048U) {
            return tl::unexpected(MakeLoadError(
                line_no, pid, "expected.notes", "notes must be string <= 2048 Unicode characters."));
        }
        expected.notes = exp_obj.at("notes").get<std::string>();
    }

    return StandaloneRegressionCase{
        .line_number = line_no,
        .problem_id = pid,
        .purpose = purpose,
        .problem = std::move(prob),
        .expected = std::move(expected),
    };
}

[[nodiscard]] bool ExpectedKoCounts(
    ProbeVariant variant,
    Color defender_color,
    uint32_t* out_black,
    uint32_t* out_white) noexcept {
    if (defender_color != Color::kBlack && defender_color != Color::kWhite) {
        return false;
    }
    const bool def_black = (defender_color == Color::kBlack);
    switch (variant) {
        case ProbeVariant::kStrict:
            *out_black = def_black ? 0U : 3U;
            *out_white = def_black ? 3U : 0U;
            return true;
        case ProbeVariant::kLenient:
            *out_black = def_black ? 3U : 0U;
            *out_white = def_black ? 0U : 3U;
            return true;
        case ProbeVariant::kEqual:
            *out_black = 2U;
            *out_white = 2U;
            return true;
    }
    return false;
}

[[nodiscard]] StandaloneCaseFailure MakeFailure(
    const StandaloneRegressionCase& reg_case,
    std::string stage,
    std::string reason,
    std::optional<ProbeVariant> probe = std::nullopt,
    std::optional<FramingError> actual_err = std::nullopt,
    std::optional<Coord> offending_coord = std::nullopt) {
    return StandaloneCaseFailure{
        .problem_id = reg_case.problem_id,
        .purpose = reg_case.purpose,
        .expected_framing_supported = reg_case.expected.framing_supported,
        .failing_probe = probe,
        .failing_stage = std::move(stage),
        .expected_framing_error = reg_case.expected.framing_error,
        .actual_framing_error = actual_err,
        .offending_coord = offending_coord,
        .error_reason = std::move(reason),
    };
}

[[nodiscard]] BoardState SwapBoardColors(const BoardState& board) {
    BoardState out = board;
    out.black_stones = board.white_stones;
    out.white_stones = board.black_stones;
    SyncPositionHash(out);
    return out;
}

[[nodiscard]] TsumegoProblem BuildColorSwappedProblem(const TsumegoProblem& src) {
    TsumegoProblem out = src;
    out.initial_board = SwapBoardColors(src.initial_board);
    out.to_play = OppositeColor(src.to_play);
    if (src.history_base_board.has_value()) {
        out.history_base_board = SwapBoardColors(*src.history_base_board);
    }
    for (ColoredMove& cm : out.pre_moves) {
        if (cm.color == Color::kBlack || cm.color == Color::kWhite) {
            cm.color = OppositeColor(cm.color);
        }
    }
    return out;
}

[[nodiscard]] Expected<void, StandaloneCaseFailure> VerifyColorSwapKomiSymmetryWithOriginal(
    const StandaloneRegressionCase& reg_case,
    const FramedProbeSet& orig_framed,
    const FramingConfig& config) {
    const TsumegoProblem swapped_prob = BuildColorSwappedProblem(reg_case.problem);
    const auto swap_ctx = AnalyzeProblemF1(swapped_prob);
    if (!swap_ctx) {
        return tl::unexpected(MakeFailure(
            reg_case, "color_swap_symmetry",
            "Color-swapped F1 analysis failed: " + swap_ctx.error().detail.reason));
    }
    const auto swap_framed = FrameTsumegoProblem(swapped_prob, *swap_ctx, config);
    if (!swap_framed) {
        return tl::unexpected(MakeFailure(
            reg_case, "color_swap_symmetry",
            "Color-swapped framing failed: " + swap_framed.error().detail,
            swap_framed.error().failing_probe,
            swap_framed.error().error,
            swap_framed.error().offending_coord));
    }

    if (SanitizeMask(swap_framed->roi.roi_mask) != SanitizeMask(orig_framed.roi.roi_mask)) {
        return tl::unexpected(MakeFailure(
            reg_case, "color_swap_symmetry",
            "Color-swapped ROI mask differs from original ROI mask."));
    }

    for (std::size_t i = 0U; i < 3U; ++i) {
        const FramedProbe& pa = orig_framed.probes[i];
        const FramedProbe& pb = swap_framed->probes[i];
        const double raw_sum = std::abs(pa.komi.raw_komi + pb.komi.raw_komi);
        const double rnd_sum = std::abs(pa.komi.rounded_komi + pb.komi.rounded_komi);
        const double clp_sum = std::abs(pa.komi.clamped_komi + pb.komi.clamped_komi);
        if (raw_sum > 1e-9 || rnd_sum > 1e-9 || clp_sum > 1e-9 ||
            pa.komi.non_roi_black_points != pb.komi.non_roi_white_points ||
            pa.komi.non_roi_white_points != pb.komi.non_roi_black_points) {
            return tl::unexpected(MakeFailure(
                reg_case, "color_swap_symmetry",
                "Calibrated komi or non-ROI reference points failed exact B<->W sign symmetry.",
                pa.variant, FramingError::kFrameInvariantFailed));
        }
    }
    return {};
}

} // namespace

Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
ParseStandaloneCasesJsonlText(
    std::string_view jsonl_text,
    std::string_view source_label,
    QueryBudgetConfig default_budget) {
    if (jsonl_text.size() >= 3U &&
        static_cast<unsigned char>(jsonl_text[0]) == 0xEFU &&
        static_cast<unsigned char>(jsonl_text[1]) == 0xBBU &&
        static_cast<unsigned char>(jsonl_text[2]) == 0xBFU) {
        return tl::unexpected(MakeLoadError(0U, "", "encoding", "UTF-8 BOM is not allowed in JSONL."));
    }
    if (!IsValidUtf8(jsonl_text)) {
        return tl::unexpected(MakeLoadError(0U, "", "encoding", "Input JSONL is not valid UTF-8."));
    }
    if (jsonl_text.empty()) {
        return tl::unexpected(MakeLoadError(0U, "", "file", "Dataset JSONL is empty."));
    }

    StandaloneDatasetLoadResult result;
    result.dataset_path_ = std::filesystem::path(std::string(source_label));
    result.raw_jsonl_bytes_ = std::string(jsonl_text);
    result.dataset_sha256_ = picosha2::hash256_hex_string(result.raw_jsonl_bytes_);
    result.default_budget_ = default_budget;
    result.bound_ = true;

    std::unordered_set<std::string> seen_ids;
    std::size_t line_no = 0U;
    std::size_t pos = 0U;
    while (pos < jsonl_text.size()) {
        ++line_no;
        const std::size_t nl = jsonl_text.find('\n', pos);
        std::string_view raw = (nl == std::string_view::npos)
            ? jsonl_text.substr(pos)
            : jsonl_text.substr(pos, nl - pos);
        if (!raw.empty() && raw.back() == '\r') {
            raw.remove_suffix(1U);
        }
        bool all_ws = true;
        for (const char ch : raw) {
            if (!std::isspace(static_cast<unsigned char>(ch))) {
                all_ws = false;
                break;
            }
        }
        if (all_ws) {
            return tl::unexpected(MakeLoadError(
                line_no, "", "line", "Blank line is not allowed in JSONL dataset."));
        }
        auto parsed = ParseSingleJsonlRecord(std::string(raw), line_no, default_budget);
        if (!parsed) {
            return tl::unexpected(std::move(parsed.error()));
        }
        if (!seen_ids.insert(parsed->problem_id).second) {
            return tl::unexpected(MakeLoadError(
                line_no, parsed->problem_id, "problem_id",
                "Duplicate problem_id in dataset: " + parsed->problem_id));
        }
        result.cases_.push_back(std::move(*parsed));

        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1U;
    }

    if (result.cases_.empty()) {
        return tl::unexpected(MakeLoadError(0U, "", "file", "Dataset JSONL contains 0 records."));
    }
    return result;
}

Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
LoadStandaloneCasesJsonl(
    const std::filesystem::path& path,
    QueryBudgetConfig default_budget) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return tl::unexpected(MakeLoadError(
            0U, "", "file", "Could not open JSONL dataset file: " + path.string()));
    }
    std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = ParseStandaloneCasesJsonlText(raw, path.string(), default_budget);
    if (!parsed) {
        return tl::unexpected(std::move(parsed.error()));
    }
    parsed->dataset_path_ = path;
    return parsed;
}

Expected<void, StandaloneLoadError> VerifyFileAgainstSha256Sums(
    const std::filesystem::path& file_path,
    std::string_view actual_sha256,
    const std::filesystem::path& sha256sums_path) {
    const std::string actual_lower = ToLowerHex(actual_sha256);
    if (!IsValidHex64(actual_lower)) {
        return tl::unexpected(MakeLoadError(
            0U, "", "sha256", "Actual SHA-256 is not a valid 64-char hex digest."));
    }

    std::ifstream ifs(sha256sums_path, std::ios::binary);
    if (!ifs.is_open()) {
        return tl::unexpected(MakeLoadError(
            0U, "", "sha256sums", "Could not open SHA256SUMS file: " + sha256sums_path.string()));
    }
    const std::string target_full = file_path.lexically_normal().generic_string();
    const std::string target_base = file_path.filename().generic_string();

    std::optional<std::pair<std::string, std::size_t>> exact_match;
    std::vector<std::pair<std::string, std::size_t>> base_matches;

    std::string line;
    std::size_t line_no = 0U;
    while (std::getline(ifs, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t sp = line.find_first_of(" \t");
        if (sp == std::string::npos) {
            continue;
        }
        const std::string hash_hex = ToLowerHex(line.substr(0U, sp));
        if (!IsValidHex64(hash_hex)) {
            continue;
        }
        std::size_t name_start = line.find_first_not_of(" \t*", sp);
        if (name_start == std::string::npos) {
            continue;
        }
        const std::string entry_name =
            std::filesystem::path(line.substr(name_start)).lexically_normal().generic_string();
        const std::string entry_base =
            std::filesystem::path(entry_name).filename().generic_string();
        if (entry_name == target_full) {
            if (exact_match.has_value()) {
                return tl::unexpected(MakeLoadError(
                    line_no, "", "sha256sums",
                    "Duplicate exact entry in " + sha256sums_path.string() + " for " + target_full));
            }
            exact_match = std::pair<std::string, std::size_t>{hash_hex, line_no};
        } else if (!target_base.empty() && entry_base == target_base) {
            base_matches.emplace_back(hash_hex, line_no);
        }
    }

    if (exact_match.has_value()) {
        if (exact_match->first != actual_lower) {
            return tl::unexpected(MakeLoadError(
                exact_match->second, "", "sha256sums",
                "SHA256SUMS mismatch for " + target_base + ": expected " + exact_match->first +
                ", actual " + actual_lower));
        }
        return {};
    }
    if (base_matches.size() == 1U) {
        if (base_matches[0].first != actual_lower) {
            return tl::unexpected(MakeLoadError(
                base_matches[0].second, "", "sha256sums",
                "SHA256SUMS mismatch for " + target_base + ": expected " + base_matches[0].first +
                ", actual " + actual_lower));
        }
        return {};
    }
    if (base_matches.size() > 1U) {
        return tl::unexpected(MakeLoadError(
            base_matches[1].second, "", "sha256sums",
            "Ambiguous multiple SHA256SUMS entries matching basename " + target_base));
    }

    return tl::unexpected(MakeLoadError(
        0U, "", "sha256sums",
        "No matching entry found in " + sha256sums_path.string() + " for " + target_base));
}

Expected<void, StandaloneCaseFailure> VerifyColorSwapKomiSymmetry(
    const StandaloneRegressionCase& reg_case,
    const FramingConfig& config) {
    const auto orig_ctx = AnalyzeProblemF1(reg_case.problem);
    if (!orig_ctx) {
        return tl::unexpected(MakeFailure(
            reg_case, "color_swap_symmetry",
            "Original F1 failed before color-swap check: " + orig_ctx.error().detail.reason));
    }
    const auto orig_framed = FrameTsumegoProblem(reg_case.problem, *orig_ctx, config);
    if (!orig_framed) {
        return tl::unexpected(MakeFailure(
            reg_case, "color_swap_symmetry",
            "Original framing failed before color-swap check: " + orig_framed.error().detail,
            orig_framed.error().failing_probe,
            orig_framed.error().error,
            orig_framed.error().offending_coord));
    }
    return VerifyColorSwapKomiSymmetryWithOriginal(reg_case, *orig_framed, config);
}

StandaloneAcceptanceReport RunStandaloneFramingAcceptance(
    const StandaloneDatasetLoadResult& dataset,
    const StandaloneAcceptanceOptions& options) {
    StandaloneAcceptanceReport rep;
    rep.dataset_path = dataset.dataset_path_;

    if (!dataset.bound_ || dataset.raw_jsonl_bytes_.empty()) {
        rep.dataset_sha256 = dataset.dataset_sha256_;
        rep.integrity_errors.push_back(
            "Dataset object is unbound; load via LoadStandaloneCasesJsonl / ParseStandaloneCasesJsonlText.");
        return rep;
    }

    const std::string recomputed_sha = picosha2::hash256_hex_string(dataset.raw_jsonl_bytes_);
    rep.dataset_sha256 = recomputed_sha;
    if (recomputed_sha != ToLowerHex(dataset.dataset_sha256_)) {
        rep.integrity_errors.push_back(
            "Loaded dataset digest mismatch against bound raw JSONL bytes.");
        return rep;
    }

    const auto verified_parse = ParseStandaloneCasesJsonlText(
        dataset.raw_jsonl_bytes_, dataset.dataset_path_.string(), dataset.default_budget_);
    if (!verified_parse || verified_parse->dataset_sha256_ != recomputed_sha) {
        rep.integrity_errors.push_back(
            verified_parse
                ? std::string("Re-parsed dataset digest diverges from bound raw JSONL bytes.")
                : ("Failed to re-parse bound JSONL bytes: " + verified_parse.error().message));
        return rep;
    }

    const std::vector<StandaloneRegressionCase>& bound_cases = verified_parse->cases_;
    rep.total_cases = bound_cases.size();

    if (const auto cfg_ok = ValidateFramingConfig(options.framing_config); !cfg_ok) {
        rep.integrity_errors.push_back(
            "Invalid FramingConfig: " + cfg_ok.error().message);
    }
    if (options.require_frozen_digest &&
        !options.expected_file_sha256.has_value() &&
        !options.sha256sums_path.has_value()) {
        rep.integrity_errors.push_back(
            "require_frozen_digest requires expected_file_sha256 or sha256sums_path.");
    }
    if (options.expected_file_sha256.has_value()) {
        const std::string want_sha = ToLowerHex(*options.expected_file_sha256);
        if (!IsValidHex64(want_sha) || want_sha != recomputed_sha) {
            rep.integrity_errors.push_back(
                "Dataset SHA-256 mismatch: expected " + want_sha + ", actual " + recomputed_sha);
        }
    }
    if (options.sha256sums_path.has_value()) {
        const auto sum_ok = VerifyFileAgainstSha256Sums(
            dataset.dataset_path_, recomputed_sha, *options.sha256sums_path);
        if (!sum_ok) {
            rep.integrity_errors.push_back(sum_ok.error().message);
        }
    }

    for (const StandaloneRegressionCase& c : bound_cases) {
        if (c.expected.framing_supported) {
            ++rep.positive_cases;
        } else {
            ++rep.negative_cases;
        }
    }
    if (options.expected_positive_count.has_value() &&
        rep.positive_cases != *options.expected_positive_count) {
        rep.integrity_errors.push_back(
            "Expected positive case count " + std::to_string(*options.expected_positive_count) +
            ", found " + std::to_string(rep.positive_cases));
    }

    // Iterate every record unconditionally; never drop or skip a failing positive or negative.
    for (const StandaloneRegressionCase& c : bound_cases) {
        if (c.expected.framing_supported) {
            const auto ctx = AnalyzeProblemF1(c.problem);
            if (!ctx) {
                ++rep.failed_positives;
                rep.failures.push_back(MakeFailure(
                    c, "f1_analysis",
                    "AnalyzeProblemF1 failed on framing positive: " + ctx.error().detail.reason));
                continue;
            }

            const auto framed = FrameTsumegoProblem(c.problem, *ctx, options.framing_config);
            if (!framed) {
                ++rep.failed_positives;
                rep.failures.push_back(MakeFailure(
                    c, "frame_construction",
                    "FrameTsumegoProblem failed on positive case: " + framed.error().detail,
                    framed.error().failing_probe,
                    framed.error().error,
                    framed.error().offending_coord));
                continue;
            }

            const BitMask361 roi_mask = SanitizeMask(framed->roi.roi_mask);
            const BitMask361 orig_b = SanitizeMask(ctx->history.history.board().black_stones);
            const BitMask361 orig_w = SanitizeMask(ctx->history.history.board().white_stones);

            bool case_failed = false;

            // T2.3 check: 3-state ko-bank + 4-step verification + optional sente dame on all 3 probes
            for (std::size_t pi = 0U; pi < 3U; ++pi) {
                const FramedProbe& probe = framed->probes[pi];
                const ProbeVariant expected_var = static_cast<ProbeVariant>(pi);
                uint32_t expected_b = 0U;
                uint32_t expected_w = 0U;
                if (probe.variant != expected_var ||
                    !ExpectedKoCounts(expected_var, ctx->target.defender_color, &expected_b, &expected_w) ||
                    probe.ko_bank.variant != expected_var ||
                    probe.ko_bank.defender_color != ctx->target.defender_color ||
                    probe.ko_bank.ko_swing_alpha != options.framing_config.ko_swing_alpha ||
                    probe.sente_dame_enabled != options.framing_config.sente_dame_enabled ||
                    probe.ko_bank.sente_dame.enabled != options.framing_config.sente_dame_enabled) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "ko_bank_four_step",
                        "Probe metadata, threat counts, ko_swing_alpha, or sente_dame flag disagrees with config.",
                        expected_var, FramingError::kFrameInvariantFailed));
                    case_failed = true;
                    break;
                }

                BoardState base_with_wall = ctx->history.history.board();
                base_with_wall.simple_ko_point.reset();
                base_with_wall.black_stones = orig_b | SanitizeMask(probe.iron_wall_black_stones);
                base_with_wall.white_stones = orig_w | SanitizeMask(probe.iron_wall_white_stones);
                SyncPositionHash(base_with_wall);

                const auto bank_res = VerifyKoThreatProbeBank(
                    probe.ko_bank, base_with_wall, roi_mask, expected_b, expected_w);
                if (!bank_res) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "ko_bank_four_step",
                        "VerifyKoThreatProbeBank rejected positive case: " + bank_res.error().message,
                        expected_var, bank_res.error().framing_error, bank_res.error().offending_coord));
                    case_failed = true;
                    break;
                }
                if (bank_res->empty()) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "ko_bank_four_step",
                        "VerifyKoThreatProbeBank returned zero slot verification records.",
                        expected_var, FramingError::kKoBankInfeasible));
                    case_failed = true;
                    break;
                }
                bool slot_ok = true;
                for (const KoThreatVerificationRecord& rec : *bank_res) {
                    if (!rec.passed ||
                        !(static_cast<double>(rec.actual_threat_swing) > rec.required_swing_lower_bound)) {
                        ++rep.failed_positives;
                        rep.failures.push_back(MakeFailure(
                            c, "ko_bank_four_step",
                            "Ko threat slot " + rec.template_id + " failed 4-step verification or swing bound.",
                            expected_var, FramingError::kKoBankInfeasible));
                        slot_ok = false;
                        break;
                    }
                }
                if (!slot_ok) {
                    case_failed = true;
                    break;
                }

                const NeutralSenteDamePlacement& sd = probe.ko_bank.sente_dame;
                if (options.framing_config.sente_dame_enabled) {
                    if (!sd.dame_coord.has_value() || !sd.dame_coord->is_valid() ||
                        !probe.allow_moves.black_coords.test(*sd.dame_coord) ||
                        !probe.allow_moves.white_coords.test(*sd.dame_coord) ||
                        sd.black_reference_points != sd.white_reference_points ||
                        sd.komi_delta != 0.0) {
                        ++rep.failed_positives;
                        rep.failures.push_back(MakeFailure(
                            c, "ko_bank_four_step",
                            "Neutral sente dame failed bilateral allowMoves or 0-delta reference invariant.",
                            expected_var, FramingError::kKoBankInfeasible));
                        case_failed = true;
                        break;
                    }
                } else if (sd.dame_coord.has_value()) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "ko_bank_four_step",
                        "Disabled sente dame still occupied a coordinate.",
                        expected_var, FramingError::kFrameInvariantFailed));
                    case_failed = true;
                    break;
                }
            }
            if (case_failed) {
                continue;
            }

            // T2.4 check: 3 framing invariants, allowMoves, and 0.5-step komi calibration on all 3 probes
            for (const FramedProbe& probe : framed->probes) {
                const auto inv_ok = VerifyFramedProbeInvariants(
                    probe, c.problem, *ctx, roi_mask, options.framing_config);
                if (!inv_ok) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "framing_invariants",
                        "VerifyFramedProbeInvariants rejected positive case: " + inv_ok.error().detail,
                        probe.variant, inv_ok.error().error, inv_ok.error().offending_coord));
                    case_failed = true;
                    break;
                }
                const double twice_rnd = probe.komi.rounded_komi * 2.0;
                const bool half_step_ok = std::abs(twice_rnd - std::round(twice_rnd)) <= 1e-9;
                if (!probe.invariants_verified ||
                    !probe.komi.probe_qualitative_enabled ||
                    probe.allow_moves.allow_until_depth != kFixedAllowUntilDepth ||
                    !probe.allow_moves.allow_pass_black ||
                    !probe.allow_moves.allow_pass_white ||
                    (probe.allow_moves.black_coords & roi_mask) != roi_mask ||
                    (probe.allow_moves.white_coords & roi_mask) != roi_mask ||
                    !half_step_ok ||
                    std::abs(probe.komi.clamped_komi) > options.framing_config.komi_clamp_abs + 1e-9) {
                    ++rep.failed_positives;
                    rep.failures.push_back(MakeFailure(
                        c, "framing_invariants",
                        "Probe failed allowMoves coverage, allow_until_depth, or calibrated komi bounds.",
                        probe.variant, FramingError::kFrameInvariantFailed));
                    case_failed = true;
                    break;
                }
            }
            if (case_failed) {
                continue;
            }

            if (options.verify_color_swap_symmetry) {
                const auto sym_ok = VerifyColorSwapKomiSymmetryWithOriginal(
                    c, *framed, options.framing_config);
                if (!sym_ok) {
                    ++rep.failed_positives;
                    rep.failures.push_back(sym_ok.error());
                    continue;
                }
            }

            ++rep.passed_positives;
            const int edge_cnt =
                static_cast<int>(framed->roi.up == DirectionBoundaryKind::kBoardEdge) +
                static_cast<int>(framed->roi.down == DirectionBoundaryKind::kBoardEdge) +
                static_cast<int>(framed->roi.left == DirectionBoundaryKind::kBoardEdge) +
                static_cast<int>(framed->roi.right == DirectionBoundaryKind::kBoardEdge);
            if (edge_cnt >= 2) {
                ++rep.coverage.corner_positives;
            } else if (edge_cnt == 1) {
                ++rep.coverage.edge_positives;
            } else {
                ++rep.coverage.center_positives;
            }
            if (c.problem.history_origin == HistoryOrigin::kGameHistory) {
                ++rep.coverage.game_history_positives;
            }
        } else {
            // Negative regression expectation
            if (c.expected.framing_error.has_value()) {
                const auto ctx = AnalyzeProblemF1(c.problem);
                if (!ctx) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "f1_analysis",
                        "Expected FramingError negative failed prematurely in F1: " +
                        ctx.error().detail.reason));
                    continue;
                }
                const auto framed = FrameTsumegoProblem(c.problem, *ctx, options.framing_config);
                if (framed.has_value()) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "Negative case unexpectedly succeeded framing instead of returning " +
                        FramingErrorName(*c.expected.framing_error) + "."));
                    continue;
                }
                const FramingFailure& ff = framed.error();
                if (ff.error != *c.expected.framing_error) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "FramingError mismatch: expected " + FramingErrorName(*c.expected.framing_error) +
                        ", got " + FramingErrorName(ff.error) + " (" + ff.detail + ").",
                        ff.failing_probe, ff.error, ff.offending_coord));
                    continue;
                }
                if (ff.error == FramingError::kHistoryFrameConflict &&
                    (ff.history_assumption != HistoryAssumption::kVerifiedHistory ||
                     ff.stop_reason != StopReason::kFramingUnsupported)) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "kHistoryFrameConflict must preserve kVerifiedHistory and kFramingUnsupported.",
                        ff.failing_probe, ff.error, ff.offending_coord));
                    continue;
                }
                if (c.expected.expected_stop_reason.has_value() &&
                    ff.stop_reason != *c.expected.expected_stop_reason) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "StopReason mismatch: expected " +
                        StopReasonName(*c.expected.expected_stop_reason) + ", got " +
                        StopReasonName(ff.stop_reason) + ".",
                        ff.failing_probe, ff.error, ff.offending_coord));
                    continue;
                }
                const SolveReport unsup = BuildFramingUnsupportedReport(c.problem, *ctx, ff);
                if (unsup.stop_reason != StopReason::kFramingUnsupported ||
                    unsup.framing_error != ff.error ||
                    unsup.history_assumption != ctx->history.history_assumption ||
                    unsup.all_candidates_evaluated ||
                    unsup.root_optimality_confirmed ||
                    unsup.best_status != LifeStatus::kUnknown ||
                    unsup.evidence_level != EvidenceLevel::kUnresolved) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "BuildFramingUnsupportedReport violated unresolved/history_assumption contract.",
                        ff.failing_probe, ff.error, ff.offending_coord));
                    continue;
                }
                ++rep.passed_negatives;
                const std::size_t idx = static_cast<std::size_t>(ff.error) - 1U;
                if (idx < rep.coverage.passed_negatives_by_error.size()) {
                    ++rep.coverage.passed_negatives_by_error[idx];
                }
            } else if (c.expected.expected_stop_reason.has_value()) {
                const auto ctx = AnalyzeProblemF1(c.problem);
                if (ctx.has_value()) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "Negative case expected F1 StopReason " +
                        StopReasonName(*c.expected.expected_stop_reason) + ", but F1 succeeded."));
                    continue;
                }
                if (ctx.error().stop_reason != *c.expected.expected_stop_reason) {
                    ++rep.failed_negatives;
                    rep.failures.push_back(MakeFailure(
                        c, "negative_expectation",
                        "F1 StopReason mismatch: expected " +
                        StopReasonName(*c.expected.expected_stop_reason) + ", got " +
                        StopReasonName(ctx.error().stop_reason) + "."));
                    continue;
                }
                ++rep.passed_negatives;
            } else {
                ++rep.failed_negatives;
                rep.failures.push_back(MakeFailure(
                    c, "negative_expectation",
                    "Negative case has neither expected.framing_error nor expected.expected_stop_reason."));
            }
        }
    }

    rep.overall_passed =
        rep.integrity_errors.empty() &&
        rep.failures.empty() &&
        rep.failed_positives == 0U &&
        rep.failed_negatives == 0U &&
        (rep.passed_positives + rep.failed_positives == rep.positive_cases) &&
        (rep.passed_negatives + rep.failed_negatives == rep.negative_cases);
    return rep;
}

Expected<StandaloneAcceptanceReport, StandaloneLoadError>
RunStandaloneFramingAcceptanceFromFile(
    const std::filesystem::path& path,
    const StandaloneAcceptanceOptions& options,
    QueryBudgetConfig default_budget) {
    auto loaded = LoadStandaloneCasesJsonl(path, default_budget);
    if (!loaded) {
        return tl::unexpected(std::move(loaded.error()));
    }
    return RunStandaloneFramingAcceptance(*loaded, options);
}

std::string FormatStandaloneAcceptanceReportJson(const StandaloneAcceptanceReport& report) {
    nlohmann::json obj = nlohmann::json::object();
    obj["dataset_path"] = report.dataset_path.generic_string();
    obj["dataset_sha256"] = report.dataset_sha256;
    obj["overall_passed"] = report.overall_passed;
    obj["integrity_errors"] = report.integrity_errors;
    obj["total_cases"] = report.total_cases;
    obj["positive_cases"] = report.positive_cases;
    obj["passed_positives"] = report.passed_positives;
    obj["failed_positives"] = report.failed_positives;
    obj["negative_cases"] = report.negative_cases;
    obj["passed_negatives"] = report.passed_negatives;
    obj["failed_negatives"] = report.failed_negatives;
    obj["coverage"] = {
        {"corner_positives", report.coverage.corner_positives},
        {"edge_positives", report.coverage.edge_positives},
        {"center_positives", report.coverage.center_positives},
        {"game_history_positives", report.coverage.game_history_positives},
        {"negatives_by_framing_error", {
            {"kRoiTooLarge", report.coverage.passed_negatives_by_error[0]},
            {"kOpenLadderEscapeRisk", report.coverage.passed_negatives_by_error[1]},
            {"kKoBankInfeasible", report.coverage.passed_negatives_by_error[2]},
            {"kFrameInvariantFailed", report.coverage.passed_negatives_by_error[3]},
            {"kHistoryFrameConflict", report.coverage.passed_negatives_by_error[4]},
        }},
    };
    nlohmann::json fails = nlohmann::json::array();
    for (const StandaloneCaseFailure& f : report.failures) {
        nlohmann::json oc = nullptr;
        if (f.offending_coord.has_value() && f.offending_coord->is_valid()) {
            if (const auto sgf = FormatSgfCoord(*f.offending_coord)) {
                oc = *sgf;
            }
        }
        fails.push_back({
            {"problem_id", f.problem_id},
            {"purpose", f.purpose},
            {"expected_framing_supported", f.expected_framing_supported},
            {"failing_probe",
             f.failing_probe.has_value() ? nlohmann::json(ProbeVariantName(*f.failing_probe))
                                         : nlohmann::json(nullptr)},
            {"failing_stage", f.failing_stage},
            {"expected_framing_error",
             f.expected_framing_error.has_value()
                 ? nlohmann::json(FramingErrorName(*f.expected_framing_error))
                 : nlohmann::json(nullptr)},
            {"actual_framing_error",
             f.actual_framing_error.has_value()
                 ? nlohmann::json(FramingErrorName(*f.actual_framing_error))
                 : nlohmann::json(nullptr)},
            {"offending_coord", std::move(oc)},
            {"error_reason", f.error_reason},
        });
    }
    obj["failures"] = std::move(fails);
    return obj.dump();
}

std::string FormatStandaloneAcceptanceSummary(const StandaloneAcceptanceReport& report) {
    std::ostringstream oss;
    oss << "standalone_acceptance: " << (report.overall_passed ? "PASSED" : "FAILED")
        << " | dataset=" << report.dataset_path.filename().string()
        << " sha256=" << report.dataset_sha256.substr(0U, 12U)
        << " | positives=" << report.passed_positives << "/" << report.positive_cases
        << " | negatives=" << report.passed_negatives << "/" << report.negative_cases
        << " | coverage(corner=" << report.coverage.corner_positives
        << ", edge=" << report.coverage.edge_positives
        << ", center=" << report.coverage.center_positives
        << ", game_history=" << report.coverage.game_history_positives << ")";
    for (const std::string& err : report.integrity_errors) {
        oss << "\n  integrity_error: " << err;
    }
    for (const StandaloneCaseFailure& f : report.failures) {
        oss << "\n  failure[" << f.problem_id << "] stage=" << f.failing_stage
            << " probe=" << (f.failing_probe ? ProbeVariantName(*f.failing_probe) : std::string("none"))
            << " reason=" << f.error_reason;
    }
    return oss.str();
}

} // namespace tsumego::v1
