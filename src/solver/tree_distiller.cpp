#include "solver/tree_distiller.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <picosha2.h>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "common/sgf_codec.hpp"
#include "framing/tsumego_framer.hpp"

namespace tsumego::v1 {
namespace {

[[nodiscard]] ErrorDetail MakeInputHashError(std::string field, std::string reason) {
    return ErrorDetail{
        .field = std::move(field),
        .reason = std::move(reason),
        .query_id = std::nullopt,
        .actual_rules = std::nullopt,
    };
}

[[nodiscard]] const char* PolarityToString(ProblemPolarity p) noexcept {
    switch (p) {
    case ProblemPolarity::kAuto: return "kAuto";
    case ProblemPolarity::kLive: return "kLive";
    case ProblemPolarity::kKill: return "kKill";
    }
    return "kAuto";
}

[[nodiscard]] const char* SurvivalSemanticsToString(SurvivalSemantics s) noexcept {
    switch (s) {
    case SurvivalSemantics::kLiveInZone:        return "kLiveInZone";
    case SurvivalSemantics::kKeepOriginalChain: return "kKeepOriginalChain";
    }
    return "kLiveInZone";
}

[[nodiscard]] const char* PreferenceOrderToString(LifePreferenceOrder o) noexcept {
    switch (o) {
    case LifePreferenceOrder::kFavorableKoOverSeki: return "kFavorableKoOverSeki";
    case LifePreferenceOrder::kSekiOverKo:          return "kSekiOverKo";
    }
    return "kFavorableKoOverSeki";
}

[[nodiscard]] const char* ObjectiveModeToString(QueryObjectiveMode m) noexcept {
    switch (m) {
    case QueryObjectiveMode::kFindBestStatus:     return "kFindBestStatus";
    case QueryObjectiveMode::kFindSatisfyingMove: return "kFindSatisfyingMove";
    }
    return "kFindBestStatus";
}

[[nodiscard]] const char* HistoryOriginToString(HistoryOrigin h) noexcept {
    switch (h) {
    case HistoryOrigin::kSetupPosition:        return "kSetupPosition";
    case HistoryOrigin::kGameHistory:          return "kGameHistory";
    case HistoryOrigin::kKoOnlyWithoutHistory: return "kKoOnlyWithoutHistory";
    }
    return "kSetupPosition";
}

[[nodiscard]] const char* HistoryAssumptionToString(HistoryAssumption h) noexcept {
    switch (h) {
    case HistoryAssumption::kFreshSetup:       return "kFreshSetup";
    case HistoryAssumption::kVerifiedHistory:  return "kVerifiedHistory";
    case HistoryAssumption::kIncompleteKoOnly: return "kIncompleteKoOnly";
    }
    return "kFreshSetup";
}

[[nodiscard]] const char* LifeStatusToString(LifeStatus s) noexcept {
    switch (s) {
    case LifeStatus::kUnconditionalAlive:    return "kUnconditionalAlive";
    case LifeStatus::kDefenderFavorableKo:   return "kDefenderFavorableKo";
    case LifeStatus::kSeki:                  return "kSeki";
    case LifeStatus::kDefenderUnfavorableKo: return "kDefenderUnfavorableKo";
    case LifeStatus::kDead:                  return "kDead";
    case LifeStatus::kUnknown:               return "kUnknown";
    }
    return "kUnknown";
}

[[nodiscard]] const char* EvidenceLevelToString(EvidenceLevel e) noexcept {
    switch (e) {
    case EvidenceLevel::kUnresolved:      return "kUnresolved";
    case EvidenceLevel::kEngineEstimated: return "kEngineEstimated";
    case EvidenceLevel::kRuleProven:      return "kRuleProven";
    }
    return "kUnresolved";
}

[[nodiscard]] const char* StopReasonToString(StopReason r) noexcept {
    switch (r) {
    case StopReason::kRuleTerminated:       return "kRuleTerminated";
    case StopReason::kSearchConverged:      return "kSearchConverged";
    case StopReason::kBudgetExhausted:      return "kBudgetExhausted";
    case StopReason::kTimeout:              return "kTimeout";
    case StopReason::kCancelled:            return "kCancelled";
    case StopReason::kFramingUnsupported:   return "kFramingUnsupported";
    case StopReason::kEngineError:          return "kEngineError";
    case StopReason::kIncompleteHistory:    return "kIncompleteHistory";
    case StopReason::kInvalidHistory:       return "kInvalidHistory";
    case StopReason::kAmbiguousGoal:        return "kAmbiguousGoal";
    case StopReason::kInvalidProblemConfig: return "kInvalidProblemConfig";
    }
    return "kBudgetExhausted";
}

[[nodiscard]] const char* FramingErrorToString(FramingError f) noexcept {
    switch (f) {
    case FramingError::kRoiTooLarge:          return "kRoiTooLarge";
    case FramingError::kOpenLadderEscapeRisk: return "kOpenLadderEscapeRisk";
    case FramingError::kKoBankInfeasible:     return "kKoBankInfeasible";
    case FramingError::kFrameInvariantFailed: return "kFrameInvariantFailed";
    case FramingError::kHistoryFrameConflict: return "kHistoryFrameConflict";
    }
    return "kFrameInvariantFailed";
}

[[nodiscard]] const char* Tier2StopReasonToString(Tier2BranchStopReason r) noexcept {
    switch (r) {
    case Tier2BranchStopReason::kSettled:         return "kSettled";
    case Tier2BranchStopReason::kRefuted:         return "kRefuted";
    case Tier2BranchStopReason::kInsufficientEvidence: return "kInsufficientEvidence";
    case Tier2BranchStopReason::kDepthLimit:      return "kDepthLimit";
    case Tier2BranchStopReason::kBudgetExhausted: return "kBudgetExhausted";
    case Tier2BranchStopReason::kTimeout:         return "kTimeout";
    case Tier2BranchStopReason::kCancelled:       return "kCancelled";
    case Tier2BranchStopReason::kEngineError:     return "kEngineError";
    }
    return "kSettled";
}

[[nodiscard]] const char* UncheckedReasonToSchemaString(UncheckedReason r) noexcept {
    switch (r) {
    case UncheckedReason::kOutsideRoi:          return "outside_roi";
    case UncheckedReason::kBudgetExhausted:     return "budget_exhausted";
    case UncheckedReason::kStageQuotaExhausted: return "stage_quota_exhausted";
    case UncheckedReason::kTimeout:             return "timeout";
    case UncheckedReason::kLegalShortCircuit:   return "legal_short_circuit";
    case UncheckedReason::kInitialUnchecked:
    case UncheckedReason::kNotSelectedInSearch:
    case UncheckedReason::kCancelled:
    case UncheckedReason::kEngineError:
    case UncheckedReason::kFramingUnsupported:
        return "not_dispatched";
    }
    return "not_dispatched";
}

[[nodiscard]] nlohmann::json UncheckedDetailForSchema(UncheckedReason r) {
    switch (r) {
    case UncheckedReason::kInitialUnchecked:    return "initial_unchecked";
    case UncheckedReason::kNotSelectedInSearch: return "not_selected_in_search";
    case UncheckedReason::kCancelled:           return "cancelled";
    case UncheckedReason::kEngineError:         return "engine_error";
    case UncheckedReason::kFramingUnsupported:  return "framing_unsupported";
    case UncheckedReason::kOutsideRoi:
    case UncheckedReason::kBudgetExhausted:
    case UncheckedReason::kStageQuotaExhausted:
    case UncheckedReason::kTimeout:
    case UncheckedReason::kLegalShortCircuit:
        return nullptr;
    }
    return nullptr;
}

[[nodiscard]] std::string NormalizeStageForSchema(std::string stage) {
    if (stage == "focus_and_refill" || stage == "single_step_refill" || stage == "focus" ||
        stage == "focus_refill") {
        return "focus_refill";
    }
    if (stage == "tier2" || stage == "tier_2") {
        return "tier2";
    }
    if (stage == "fallback" || stage == "fallback_sweep") {
        return "fallback";
    }
    if (stage == "root_probe") {
        return "root_probe";
    }
    return "root_probe";
}

[[nodiscard]] std::string NormalizeProbeIdForSchema(
    const std::string& raw_probe_id,
    const std::string& query_id) {
    if (raw_probe_id == "strict" || raw_probe_id == "lenient" || raw_probe_id == "equal") {
        return raw_probe_id;
    }
    if (query_id.find("_lenient_") != std::string::npos) {
        return "lenient";
    }
    if (query_id.find("_equal_") != std::string::npos) {
        return "equal";
    }
    if (query_id.find("_strict_") != std::string::npos) {
        return "strict";
    }
    return "strict";
}

[[nodiscard]] bool ResolvedContextMatches(
    const ResolvedProblemContext& a,
    const ResolvedProblemContext& b) noexcept {
    if (a.target.defender_color != b.target.defender_color ||
        a.target.attacker_color != b.target.attacker_color ||
        a.target.resolved_polarity != b.target.resolved_polarity ||
        a.target.survival_semantics != b.target.survival_semantics ||
        a.target.target_coord != b.target.target_coord ||
        a.target.explicit_target_zone != b.target.explicit_target_zone ||
        SanitizeMask(a.target.target_zone) != SanitizeMask(b.target.target_zone) ||
        SanitizeMask(a.target.original_target_stones) !=
            SanitizeMask(b.target.original_target_stones) ||
        a.target.original_target_chain_masks.size() !=
            b.target.original_target_chain_masks.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.target.original_target_chain_masks.size(); ++i) {
        if (SanitizeMask(a.target.original_target_chain_masks[i]) !=
            SanitizeMask(b.target.original_target_chain_masks[i])) {
            return false;
        }
    }

    if (a.history.history_assumption != b.history.history_assumption ||
        a.history.history.to_play() != b.history.history.to_play() ||
        a.history.history.initial_to_play() != b.history.history.initial_to_play() ||
        a.history.history.position_hash() != b.history.history.position_hash() ||
        a.history.history.psk_set_hash() != b.history.history.psk_set_hash() ||
        SanitizeMask(a.history.history.board().black_stones) !=
            SanitizeMask(b.history.history.board().black_stones) ||
        SanitizeMask(a.history.history.board().white_stones) !=
            SanitizeMask(b.history.history.board().white_stones) ||
        a.history.history.board().simple_ko_point != b.history.history.board().simple_ko_point ||
        SanitizeMask(a.history.history.initial_board().black_stones) !=
            SanitizeMask(b.history.history.initial_board().black_stones) ||
        SanitizeMask(a.history.history.initial_board().white_stones) !=
            SanitizeMask(b.history.history.initial_board().white_stones)) {
        return false;
    }
    const auto& ha = a.history.history.move_history();
    const auto& hb = b.history.history.move_history();
    if (ha.size() != hb.size()) {
        return false;
    }
    for (std::size_t i = 0; i < ha.size(); ++i) {
        if (ha[i].color != hb[i].color || ha[i].move != hb[i].move) {
            return false;
        }
    }

    if (SanitizeMask(a.topology.board.black_stones) !=
            SanitizeMask(b.topology.board.black_stones) ||
        SanitizeMask(a.topology.board.white_stones) !=
            SanitizeMask(b.topology.board.white_stones) ||
        a.topology.board.simple_ko_point != b.topology.board.simple_ko_point) {
        return false;
    }

    if (a.survival_tracker.to_play() != b.survival_tracker.to_play() ||
        SanitizeMask(a.survival_tracker.board().black_stones) !=
            SanitizeMask(b.survival_tracker.board().black_stones) ||
        SanitizeMask(a.survival_tracker.board().white_stones) !=
            SanitizeMask(b.survival_tracker.board().white_stones) ||
        SanitizeMask(a.survival_tracker.surviving_original_stones()) !=
            SanitizeMask(b.survival_tracker.surviving_original_stones())) {
        return false;
    }
    return true;
}

[[nodiscard]] bool QueryExportMatchesReportDiagnostic(
    const QueryExportMetadata& qm,
    const QueryDiagnosticRecord& diag) noexcept {
    const QueryDiagnosticRecord& a = qm.diagnostic;
    return a.query_id == diag.query_id &&
           a.stage == diag.stage &&
           a.probe_id == diag.probe_id &&
           a.visits == diag.visits &&
           a.elapsed_ms == diag.elapsed_ms &&
           std::abs(a.calibrated_komi - diag.calibrated_komi) <= 1e-6 &&
           a.completion_reason == diag.completion_reason &&
           a.rules_overridden == diag.rules_overridden;
}

[[nodiscard]] bool ParseTwoUnsignedDims(
    std::string_view sv,
    uint8_t* out_a,
    uint8_t* out_b,
    bool* out_transposed = nullptr) noexcept {
    bool transposed = false;
    if (sv.size() >= 2U && sv.substr(sv.size() - 2U) == "_T") {
        transposed = true;
        sv.remove_suffix(2U);
    }
    const std::size_t x_pos = sv.find('x');
    if (x_pos == std::string_view::npos || x_pos == 0U || x_pos + 1U >= sv.size()) {
        return false;
    }
    auto parse_u8 = [](std::string_view part, uint8_t* out) noexcept -> bool {
        uint32_t val = 0U;
        for (const char ch : part) {
            if (ch < '0' || ch > '9') {
                return false;
            }
            val = val * 10U + static_cast<uint32_t>(ch - '0');
            if (val > 255U) {
                return false;
            }
        }
        *out = static_cast<uint8_t>(val);
        return true;
    };
    uint8_t a = 0U;
    uint8_t b = 0U;
    if (!parse_u8(sv.substr(0U, x_pos), &a) || !parse_u8(sv.substr(x_pos + 1U), &b)) {
        return false;
    }
    *out_a = a;
    *out_b = b;
    if (out_transposed != nullptr) {
        *out_transposed = transposed;
    }
    return true;
}

enum class TemplateBoundaryKind : uint8_t {
    kInterior = 0,
    kEdgeTop  = 1,
    kCornerTL = 2,
};

[[nodiscard]] TemplateBoundaryKind ClassifyTemplateBoundaryKind(std::string_view template_id) noexcept {
    if (template_id.starts_with("corner_ko_")) {
        return TemplateBoundaryKind::kCornerTL;
    }
    if (template_id.starts_with("edge_")) {
        return TemplateBoundaryKind::kEdgeTop;
    }
    return TemplateBoundaryKind::kInterior;
}

[[nodiscard]] std::optional<KoThreatSlot> BuildCanonicalTemplateSlot(
    std::string_view template_id) {
    uint8_t d1 = 0U;
    uint8_t d2 = 0U;
    bool transposed = false;
    Expected<KoThreatSlot, KoThreatBankError> res = tl::unexpected(KoThreatBankError{});
    if (template_id.starts_with("edge_shallow_") &&
        ParseTwoUnsignedDims(template_id.substr(13U), &d1, &d2)) {
        res = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, 2U);
    } else if (template_id.starts_with("edge_w9_") &&
               ParseTwoUnsignedDims(template_id.substr(8U), &d1, &d2)) {
        res = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, 3U);
    } else if (template_id.starts_with("edge_w7_") &&
               ParseTwoUnsignedDims(template_id.substr(8U), &d1, &d2)) {
        res = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, 4U);
    } else if (template_id.starts_with("edge_compact_") &&
               ParseTwoUnsignedDims(template_id.substr(13U), &d1, &d2, &transposed) &&
               !transposed) {
        res = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, 5U);
    } else if (template_id.starts_with("corner_ko_") &&
               ParseTwoUnsignedDims(template_id.substr(10U), &d1, &d2, &transposed) &&
               !transposed) {
        res = InstantiateCornerKoThreatTemplate(Color::kBlack, 0U, d1, d2, false);
    } else if (template_id.starts_with("edge_courtyard_e")) {
        const std::size_t m_pos = template_id.find("_m");
        const std::size_t dims_pos =
            (m_pos != std::string_view::npos) ? template_id.find('_', m_pos + 2U)
                                              : std::string_view::npos;
        if (m_pos != std::string_view::npos && dims_pos != std::string_view::npos &&
            dims_pos == m_pos + 3U) {
            uint8_t mode = 0U;
            bool mode_ok = true;
            for (const char ch : template_id.substr(m_pos + 2U, dims_pos - (m_pos + 2U))) {
                if (ch < '0' || ch > '9') {
                    mode_ok = false;
                    break;
                }
                mode = static_cast<uint8_t>(mode * 10U + static_cast<uint8_t>(ch - '0'));
            }
            if (mode_ok && (mode == 0U || mode == 1U) &&
                ParseTwoUnsignedDims(template_id.substr(dims_pos + 1U), &d1, &d2)) {
                res = InstantiateEdgeKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, 0U);
            }
        }
    } else if (template_id.starts_with("interior_courtyard_") &&
               ParseTwoUnsignedDims(template_id.substr(19U), &d1, &d2, &transposed)) {
        res = InstantiateInteriorKoThreatTemplate(Color::kBlack, 0U, 0U, d1, d2, false);
    }
    if (!res.has_value()) {
        return std::nullopt;
    }
    return std::move(*res);
}

[[nodiscard]] std::pair<uint8_t, uint8_t> ApplyD4Offset(
    uint8_t dr,
    uint8_t dc,
    uint8_t height,
    uint8_t width,
    uint8_t orientation) noexcept {
    switch (orientation & 7U) {
    case 0U: return {dr, dc};
    case 1U: return {dc, static_cast<uint8_t>(height - 1U - dr)};
    case 2U: return {static_cast<uint8_t>(height - 1U - dr), static_cast<uint8_t>(width - 1U - dc)};
    case 3U: return {static_cast<uint8_t>(width - 1U - dc), dr};
    case 4U: return {dr, static_cast<uint8_t>(width - 1U - dc)};
    case 5U: return {dc, dr};
    case 6U: return {static_cast<uint8_t>(height - 1U - dr), dc};
    case 7U:
    default: return {static_cast<uint8_t>(width - 1U - dc), static_cast<uint8_t>(height - 1U - dr)};
    }
}

[[nodiscard]] std::optional<Coord> MapCanonicalCoordD4(
    Coord src,
    uint8_t height,
    uint8_t width,
    uint8_t orientation,
    Coord anchor) noexcept {
    if (!src.is_valid() || src.row >= height || src.col >= width) {
        return std::nullopt;
    }
    const auto [orow, ocol] = ApplyD4Offset(src.row, src.col, height, width, orientation);
    const uint32_t out_r = static_cast<uint32_t>(anchor.row) + static_cast<uint32_t>(orow);
    const uint32_t out_c = static_cast<uint32_t>(anchor.col) + static_cast<uint32_t>(ocol);
    if (out_r >= kDefaultBoardSize || out_c >= kDefaultBoardSize) {
        return std::nullopt;
    }
    return Coord{static_cast<uint8_t>(out_r), static_cast<uint8_t>(out_c)};
}

[[nodiscard]] bool SameKoSlotGeometry(const KoThreatSlot& a, const KoThreatSlot& b) noexcept {
    return a.owner == b.owner &&
           a.trigger_move == b.trigger_move &&
           a.response_move == b.response_move &&
           a.ignore_cashin_move == b.ignore_cashin_move &&
           SanitizeMask(a.footprint) == SanitizeMask(b.footprint) &&
           SanitizeMask(a.initial_black_stones) == SanitizeMask(b.initial_black_stones) &&
           SanitizeMask(a.initial_white_stones) == SanitizeMask(b.initial_white_stones);
}

[[nodiscard]] bool ParseTrailingQueryBindingTag(
    std::string_view query_id,
    uint32_t* out_max_visits,
    std::string_view* out_suffix) noexcept {
    const std::size_t v_pos = query_id.rfind("_v");
    if (v_pos == std::string_view::npos) {
        return false;
    }
    const std::string_view tail = query_id.substr(v_pos + 2U);
    const std::size_t h_pos = tail.find("_h");
    if (h_pos == std::string_view::npos || h_pos == 0U || h_pos + 2U >= tail.size()) {
        return false;
    }
    const std::string_view v_digits = tail.substr(0U, h_pos);
    const std::string_view h_hex = tail.substr(h_pos + 2U);
    if (h_hex.size() != 8U) {
        return false;
    }
    uint64_t visits_val = 0ULL;
    for (const char ch : v_digits) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        visits_val = visits_val * 10ULL + static_cast<uint64_t>(ch - '0');
        if (visits_val > 1000000000ULL) {
            return false;
        }
    }
    for (const char ch : h_hex) {
        const bool is_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!is_hex) {
            return false;
        }
    }
    *out_max_visits = static_cast<uint32_t>(visits_val);
    *out_suffix = query_id.substr(v_pos);
    return true;
}

[[nodiscard]] std::string NormalizeCompletionReasonForSchema(const std::string& raw) {
    if (raw == "converged" || raw == "max_visits" || raw == "cancelled" ||
        raw == "timeout" || raw == "budget_exhausted" || raw == "rules_overridden" ||
        raw == "engine_error" || raw == "no_results") {
        return raw;
    }
    if (raw == "cancelled_by_short_circuit" || raw == "cancelled_by_and_refutation") {
        return "cancelled";
    }
    if (raw == "timeout_late_response") {
        return "timeout";
    }
    // Transport, protocol, sibling faults and unknown reasons cannot establish convergence.
    return "engine_error";
}

[[nodiscard]] std::string ColorChar(Color c) {
    return (c == Color::kBlack) ? "B" : "W";
}

[[nodiscard]] std::string MoveToSchemaString(MoveOrPass mv) {
    if (mv.is_pass()) {
        return "pass";
    }
    if (!mv.is_valid()) {
        return "pass";
    }
    const auto sgf = FormatSgfCoord(mv.to_coord());
    return sgf ? *sgf : std::string("pass");
}

[[nodiscard]] std::string FormatMaskStonesCsv(const BitMask361& mask) {
    std::string out;
    bool first = true;
    ForEachPoint(SanitizeMask(mask), [&](uint16_t idx) {
        const auto sgf = FormatSgfCoord(MoveOrPass{idx}.to_coord());
        if (!sgf) {
            return;
        }
        if (!first) {
            out.push_back(',');
        }
        out += *sgf;
        first = false;
    });
    return out;
}

[[nodiscard]] std::vector<Coord> MaskToSortedCoords(const BitMask361& mask) {
    std::vector<Coord> coords;
    const BitMask361 clean = SanitizeMask(mask);
    coords.reserve(clean.count());
    ForEachPoint(clean, [&](uint16_t idx) {
        coords.push_back(MoveOrPass{idx}.to_coord());
    });
    return coords;
}

[[nodiscard]] std::vector<std::string> MaskToSortedCoordStrings(const BitMask361& mask) {
    std::vector<std::string> out;
    const BitMask361 clean = SanitizeMask(mask);
    out.reserve(clean.count());
    ForEachPoint(clean, [&](uint16_t idx) {
        if (const auto s = FormatSgfCoord(MoveOrPass{idx}.to_coord())) {
            out.push_back(*s);
        }
    });
    return out;
}

void AppendValidatedUnframedBranch(
    SgfNode& root,
    const SurvivalTracker& root_tracker,
    const BitMask361& artificial_mask,
    std::span<const MoveOrPass> line,
    const std::string& label_prefix,
    const std::string& line_comment) {
    if (line.empty()) {
        return;
    }

    SurvivalTracker sim = root_tracker;
    SgfNode* cursor = &root;
    std::string truncation_note;

    for (std::size_t ply = 0; ply < line.size(); ++ply) {
        const MoveOrPass mv = line[ply];
        if (!mv.is_pass()) {
            if (!mv.is_valid()) {
                truncation_note =
                    label_prefix + " truncated before invalid move at ply " + std::to_string(ply + 1U);
                break;
            }
            if (artificial_mask.test(mv.index)) {
                truncation_note =
                    label_prefix + " truncated before artificial probe stone at ply " +
                    std::to_string(ply + 1U);
                break;
            }
        }
        const Color mover = sim.to_play();
        if (!sim.play(mv).has_value()) {
            truncation_note =
                label_prefix + " truncated before unframed illegal/PSK move at ply " +
                std::to_string(ply + 1U);
            break;
        }

        // Reuse existing identical child move node to form clean SGF variation tree without duplicates.
        SgfNode* existing = nullptr;
        for (SgfNode& ch : cursor->children) {
            if (ch.move.has_value() && ch.move->color == mover && ch.move->move == mv) {
                existing = &ch;
                break;
            }
        }
        if (existing == nullptr) {
            SgfNode next;
            next.move = ColoredMove{.color = mover, .move = mv};
            if (ply == 0U && !line_comment.empty()) {
                next.comment = line_comment;
            }
            cursor->children.push_back(std::move(next));
            cursor = &cursor->children.back();
        } else {
            cursor = existing;
        }
    }

    if (!truncation_note.empty()) {
        if (!cursor->comment.empty()) {
            cursor->comment += "; ";
        }
        cursor->comment += truncation_note;
    }
}

void AppendValidatedColoredBranch(
    SgfNode& root,
    const SurvivalTracker& root_tracker,
    const BitMask361& artificial_mask,
    std::span<const ColoredMove> colored_line,
    const std::string& label_prefix,
    const std::string& line_comment) {
    if (colored_line.empty()) {
        return;
    }
    SurvivalTracker sim = root_tracker;
    std::vector<MoveOrPass> raw_moves;
    raw_moves.reserve(colored_line.size());
    std::optional<std::string> color_mismatch_note;
    for (std::size_t ply = 0; ply < colored_line.size(); ++ply) {
        const ColoredMove cm = colored_line[ply];
        if (!cm.move.is_pass() && (!cm.move.is_valid() || artificial_mask.test(cm.move.index))) {
            raw_moves.push_back(cm.move);
            break;
        }
        if (cm.color != sim.to_play()) {
            color_mismatch_note =
                label_prefix + " truncated before turn mismatch at ply " + std::to_string(ply + 1U);
            break;
        }
        if (!sim.play(cm.move).has_value()) {
            raw_moves.push_back(cm.move);
            break;
        }
        raw_moves.push_back(cm.move);
    }
    AppendValidatedUnframedBranch(
        root, root_tracker, artificial_mask, raw_moves, label_prefix, line_comment);
    if (color_mismatch_note.has_value()) {
        SgfNode* cursor = &root;
        for (const MoveOrPass mv : raw_moves) {
            bool found = false;
            for (SgfNode& ch : cursor->children) {
                if (ch.move.has_value() && ch.move->move == mv) {
                    cursor = &ch;
                    found = true;
                    break;
                }
            }
            if (!found) {
                break;
            }
        }
        if (!cursor->comment.empty()) {
            cursor->comment += "; ";
        }
        cursor->comment += *color_mismatch_note;
    }
}

} // namespace

Expected<std::string, ErrorDetail> ComputeCanonicalInputText(const TsumegoProblem& problem) {
    if (problem.initial_board.board_size != kDefaultBoardSize) {
        return tl::unexpected(MakeInputHashError("board_size", "Only 19x19 boards are supported."));
    }
    if (problem.to_play != Color::kBlack && problem.to_play != Color::kWhite) {
        return tl::unexpected(MakeInputHashError("to_play", "Player to move must be Black or White."));
    }
    const BitMask361 init_b = SanitizeMask(problem.initial_board.black_stones);
    const BitMask361 init_w = SanitizeMask(problem.initial_board.white_stones);
    if (!(init_b & init_w).empty()) {
        return tl::unexpected(MakeInputHashError("initial_board", "Overlapping black and white stones."));
    }

    std::string out;
    out += "board_size=19\n";
    out += "to_play=" + ColorChar(problem.to_play) + "\n";
    out += "black=" + FormatMaskStonesCsv(init_b) + "\n";
    out += "white=" + FormatMaskStonesCsv(init_w) + "\n";
    out += "history_origin=" + std::string(HistoryOriginToString(problem.history_origin)) + "\n";

    if (problem.history_origin == HistoryOrigin::kGameHistory) {
        if (problem.pre_moves.empty()) {
            return tl::unexpected(MakeInputHashError("pre_moves", "kGameHistory requires pre_moves."));
        }
        const BoardState base = problem.history_base_board.value_or(BoardState{});
        const Color base_to_play = problem.pre_moves.front().color;
        if (base_to_play != Color::kBlack && base_to_play != Color::kWhite) {
            return tl::unexpected(MakeInputHashError("pre_moves", "Invalid first pre_move color."));
        }
        out += "base_to_play=" + ColorChar(base_to_play) + "\n";
        out += "base_black=" + FormatMaskStonesCsv(base.black_stones) + "\n";
        out += "base_white=" + FormatMaskStonesCsv(base.white_stones) + "\n";
        out += "pre_moves=";
        for (std::size_t i = 0; i < problem.pre_moves.size(); ++i) {
            if (i > 0U) {
                out.push_back(',');
            }
            const ColoredMove& cm = problem.pre_moves[i];
            if (cm.color != Color::kBlack && cm.color != Color::kWhite) {
                return tl::unexpected(MakeInputHashError("pre_moves", "Invalid pre_move color."));
            }
            if (!cm.move.is_pass() && !cm.move.is_valid()) {
                return tl::unexpected(MakeInputHashError("pre_moves", "Invalid pre_move coord."));
            }
            out += ColorChar(cm.color) + ":" + MoveToSchemaString(cm.move);
        }
        out.push_back('\n');
    } else if (problem.history_origin == HistoryOrigin::kKoOnlyWithoutHistory) {
        if (!problem.initial_ko_point.has_value() || !problem.initial_ko_point->is_valid()) {
            return tl::unexpected(
                MakeInputHashError("initial_ko_point", "kKoOnlyWithoutHistory requires valid ko point."));
        }
        const auto ko_str = FormatSgfCoord(*problem.initial_ko_point);
        if (!ko_str) {
            return tl::unexpected(MakeInputHashError("initial_ko_point", "Invalid ko coord."));
        }
        out += "initial_ko_point=" + *ko_str + "\n";
    }

    if (problem.target_coord.has_value()) {
        const auto t_str = FormatSgfCoord(*problem.target_coord);
        if (!t_str) {
            return tl::unexpected(MakeInputHashError("target_coord", "Invalid target_coord."));
        }
        out += "target_coord=" + *t_str + "\n";
    }
    if (problem.target_zone.has_value() && !SanitizeMask(*problem.target_zone).empty()) {
        out += "target_zone=" + FormatMaskStonesCsv(*problem.target_zone) + "\n";
    }

    out += "polarity=" + std::string(PolarityToString(problem.polarity)) + "\n";
    out += "survival_semantics=" +
           std::string(SurvivalSemanticsToString(problem.survival_semantics)) + "\n";
    out += "objective_mode=" + std::string(ObjectiveModeToString(problem.objective_mode)) + "\n";

    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        std::vector<std::string> acc;
        for (const LifeStatus st : {LifeStatus::kDead,
                                    LifeStatus::kDefenderFavorableKo,
                                    LifeStatus::kDefenderUnfavorableKo,
                                    LifeStatus::kSeki,
                                    LifeStatus::kUnconditionalAlive}) {
            if ((problem.acceptable_statuses & ToStatusBit(st)) != 0U) {
                acc.emplace_back(LifeStatusToString(st));
            }
        }
        std::sort(acc.begin(), acc.end());
        out += "acceptable_statuses=";
        for (std::size_t i = 0; i < acc.size(); ++i) {
            if (i > 0U) {
                out.push_back('|');
            }
            out += acc[i];
        }
        out.push_back('\n');
    }

    out += "preference_order=" + std::string(PreferenceOrderToString(problem.preference_order)) + "\n";
    out += "optimize_sente_and_score=" +
           std::string(problem.optimize_sente_and_score ? "true" : "false") + "\n";

    out += "budget.total_query_budget=" + std::to_string(problem.budget.total_query_budget) + "\n";
    out += "budget.max_focus_queries=" + std::to_string(problem.budget.max_focus_queries) + "\n";
    out += "budget.max_tier2_queries=" + std::to_string(problem.budget.max_tier2_queries) + "\n";
    out += "budget.max_fallback_queries=" + std::to_string(problem.budget.max_fallback_queries) + "\n";
    out += "budget.min_candidate_visits=" + std::to_string(problem.budget.min_candidate_visits) + "\n";
    out += "budget.tier2_max_plies=" + std::to_string(problem.budget.tier2_max_plies) + "\n";
    out += "budget.timeout_ms=" + std::to_string(problem.budget.timeout_ms) + "\n";
    return out;
}

std::optional<KoThreatSlot> ReconstructKoThreatSlot(const KoThreatTemplatePlacement& placement) {
    if (placement.orientation > 7U || !placement.anchor.is_valid()) {
        return std::nullopt;
    }
    auto base_opt = BuildCanonicalTemplateSlot(placement.template_id);
    if (!base_opt.has_value()) {
        return std::nullopt;
    }
    KoThreatSlot base = placement.color_swapped ? base_opt->color_swapped() : std::move(*base_opt);

    uint8_t max_r = 0U;
    uint8_t max_c = 0U;
    ForEachPoint(SanitizeMask(base.footprint), [&](uint16_t idx) {
        const Coord c = MoveOrPass{idx}.to_coord();
        max_r = std::max(max_r, c.row);
        max_c = std::max(max_c, c.col);
    });
    const uint8_t height = static_cast<uint8_t>(max_r + 1U);
    const uint8_t width = static_cast<uint8_t>(max_c + 1U);

    // Compact corner and edge templates omit walls along natural board edges; reject placements
    // whose mapped open sides leave the natural board perimeter.
    const TemplateBoundaryKind boundary_kind = ClassifyTemplateBoundaryKind(placement.template_id);
    if (boundary_kind == TemplateBoundaryKind::kCornerTL) {
        const auto c00 = MapCanonicalCoordD4(
            Coord{0U, 0U}, height, width, placement.orientation, placement.anchor);
        if (!c00.has_value() ||
            (c00->row != 0U && c00->row != kDefaultBoardSize - 1U) ||
            (c00->col != 0U && c00->col != kDefaultBoardSize - 1U)) {
            return std::nullopt;
        }
    } else if (boundary_kind == TemplateBoundaryKind::kEdgeTop) {
        const auto e0 = MapCanonicalCoordD4(
            Coord{0U, 0U}, height, width, placement.orientation, placement.anchor);
        const auto e1 = MapCanonicalCoordD4(
            Coord{0U, static_cast<uint8_t>(width - 1U)},
            height, width, placement.orientation, placement.anchor);
        if (!e0.has_value() || !e1.has_value()) {
            return std::nullopt;
        }
        if (e0->row == e1->row) {
            if (e0->row != 0U && e0->row != kDefaultBoardSize - 1U) {
                return std::nullopt;
            }
        } else if (e0->col == e1->col) {
            if (e0->col != 0U && e0->col != kDefaultBoardSize - 1U) {
                return std::nullopt;
            }
        } else {
            return std::nullopt;
        }
    }

    KoThreatSlot out;
    out.template_id = placement.template_id;
    out.owner = base.owner;
    out.reference_settled_owner_points = base.reference_settled_owner_points;
    out.reference_settled_responder_points = base.reference_settled_responder_points;
    out.declared_swing = base.declared_swing;

    const auto trig = MapCanonicalCoordD4(
        base.trigger_move, height, width, placement.orientation, placement.anchor);
    const auto resp = MapCanonicalCoordD4(
        base.response_move, height, width, placement.orientation, placement.anchor);
    const auto cash = MapCanonicalCoordD4(
        base.ignore_cashin_move, height, width, placement.orientation, placement.anchor);
    if (!trig.has_value() || !resp.has_value() || !cash.has_value()) {
        return std::nullopt;
    }
    out.trigger_move = *trig;
    out.response_move = *resp;
    out.ignore_cashin_move = *cash;

    auto transform_mask = [&](const BitMask361& src_mask, BitMask361* dst_mask) -> bool {
        bool ok = true;
        ForEachPoint(SanitizeMask(src_mask), [&](uint16_t idx) {
            if (!ok) {
                return;
            }
            const auto mapped = MapCanonicalCoordD4(
                MoveOrPass{idx}.to_coord(), height, width, placement.orientation, placement.anchor);
            if (!mapped.has_value()) {
                ok = false;
                return;
            }
            dst_mask->set(*mapped);
        });
        return ok;
    };
    if (!transform_mask(base.footprint, &out.footprint) ||
        !transform_mask(base.initial_black_stones, &out.initial_black_stones) ||
        !transform_mask(base.initial_white_stones, &out.initial_white_stones)) {
        return std::nullopt;
    }
    out.guard_zone = OrthogonalNeighbors(out.footprint) & ~out.footprint;
    return out;
}

std::optional<KoThreatTemplatePlacement> InferKoThreatSlotPlacement(const KoThreatSlot& slot) {
    const BitMask361 fp = SanitizeMask(slot.footprint);
    if (fp.empty() || slot.template_id.empty()) {
        return std::nullopt;
    }
    uint8_t min_r = kDefaultBoardSize;
    uint8_t min_c = kDefaultBoardSize;
    ForEachPoint(fp, [&](uint16_t idx) {
        const Coord c = MoveOrPass{idx}.to_coord();
        min_r = std::min(min_r, c.row);
        min_c = std::min(min_c, c.col);
    });
    if (min_r >= kDefaultBoardSize || min_c >= kDefaultBoardSize) {
        return std::nullopt;
    }
    const Coord anchor{min_r, min_c};
    const bool swapped = (slot.owner == Color::kWhite);

    for (uint8_t orient = 0U; orient < 8U; ++orient) {
        KoThreatTemplatePlacement cand{
            .template_id = slot.template_id,
            .anchor = anchor,
            .orientation = orient,
            .color_swapped = swapped,
        };
        const auto recon = ReconstructKoThreatSlot(cand);
        if (recon.has_value() && SameKoSlotGeometry(*recon, slot)) {
            return cand;
        }
    }
    return std::nullopt;
}

std::string FormatQueryBindingSuffix(
    uint32_t max_visits,
    std::span<const ColoredMove> history_path) {
    const uint32_t eff_visits = std::max(1U, max_visits);
    uint32_t h = 2166136261U;
    auto mix_u32 = [&](uint32_t v) noexcept {
        for (int s = 0; s < 4; ++s) {
            h ^= static_cast<uint8_t>((v >> (s * 8)) & 0xFFU);
            h *= 16777619U;
        }
    };
    mix_u32(eff_visits);
    mix_u32(static_cast<uint32_t>(history_path.size()));
    for (const ColoredMove& cm : history_path) {
        mix_u32(static_cast<uint32_t>(cm.color));
        mix_u32(static_cast<uint32_t>(cm.move.index));
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex(8U, '0');
    for (int i = 7; i >= 0; --i) {
        hex[static_cast<std::size_t>(i)] = kHex[h & 0xFU];
        h >>= 4U;
    }
    return "_v" + std::to_string(eff_visits) + "_h" + hex;
}

Expected<std::string, ErrorDetail> ComputeSolveReportDigest(const SolveReport& report) {
    auto sgf_res = SerializeSgf(report.solution_sgf);
    if (!sgf_res) {
        return tl::unexpected(std::move(sgf_res.error().detail));
    }
    auto opt_move = [](const std::optional<MoveOrPass>& mv) -> nlohmann::json {
        return mv.has_value() ? nlohmann::json(MoveToSchemaString(*mv)) : nlohmann::json(nullptr);
    };
    auto encode_summary = [](const MoveEvalSummary& s) -> nlohmann::json {
        nlohmann::json pv = nlohmann::json::array();
        for (const MoveOrPass m : s.pv) {
            pv.push_back(MoveToSchemaString(m));
        }
        return nlohmann::json{
            {"move", MoveToSchemaString(s.move)},
            {"status", LifeStatusToString(s.status)},
            {"evidence", EvidenceLevelToString(s.evidence_level)},
            {"satisfies", s.satisfies_target},
            {"sente", s.is_sente_solver.has_value() ? nlohmann::json(*s.is_sente_solver)
                                                    : nlohmann::json(nullptr)},
            {"roi", s.roi_score_lead_solver.has_value() ? nlohmann::json(*s.roi_score_lead_solver)
                                                        : nlohmann::json(nullptr)},
            {"label", s.solver_facing_label},
            {"sub", s.is_suboptimal},
            {"pv", std::move(pv)},
        };
    };

    nlohmann::json d = nlohmann::json::object();
    d["pol"] = report.resolved_polarity.has_value()
                   ? nlohmann::json(PolarityToString(*report.resolved_polarity))
                   : nlohmann::json(nullptr);
    d["st"] = LifeStatusToString(report.best_status);
    d["ev"] = EvidenceLevelToString(report.evidence_level);
    d["gpm"] = opt_move(report.goal_proving_move);
    d["all"] = report.all_candidates_evaluated;
    d["opt"] = report.root_optimality_confirmed;
    d["stop"] = StopReasonToString(report.stop_reason);
    d["ha"] = HistoryAssumptionToString(report.history_assumption);
    d["goal"] = report.status_goal_achieved;
    d["tb"] = report.tiebreak_optimization_completed;
    d["fe"] = report.framing_error.has_value()
                  ? nlohmann::json(FramingErrorToString(*report.framing_error))
                  : nlohmann::json(nullptr);
    d["sente"] = report.is_sente_solver.has_value()
                     ? nlohmann::json(*report.is_sente_solver)
                     : nlohmann::json(nullptr);
    d["roi"] = report.roi_score_lead_solver.has_value()
                   ? nlohmann::json(*report.roi_score_lead_solver)
                   : nlohmann::json(nullptr);
    if (report.error_detail.has_value()) {
        d["err"] = {
            report.error_detail->field,
            report.error_detail->reason,
            report.error_detail->query_id.value_or(""),
            report.error_detail->actual_rules.value_or(""),
        };
    } else {
        d["err"] = nullptr;
    }

    nlohmann::json bm = nlohmann::json::array();
    for (const MoveEvalSummary& s : report.best_moves) {
        bm.push_back(encode_summary(s));
    }
    nlohmann::json um = nlohmann::json::array();
    for (const MoveEvalSummary& s : report.unresolved_moves) {
        um.push_back(encode_summary(s));
    }
    nlohmann::json uc = nlohmann::json::array();
    for (const MoveOrPass m : report.budget_stats.unchecked_candidates) {
        uc.push_back(MoveToSchemaString(m));
    }
    d["bm"] = std::move(bm);
    d["um"] = std::move(um);
    d["uc"] = std::move(uc);
    d["bs"] = {
        report.budget_stats.root_probe_queries,
        report.budget_stats.focus_and_refill_queries,
        report.budget_stats.tier2_queries,
        report.budget_stats.fallback_queries,
        report.budget_stats.total_wall_ms,
    };
    d["sgf"] = *sgf_res;

    const TrajectoryRecord& fw = report.flywheel_record;
    nlohmann::json fwc = nlohmann::json::array();
    for (const CandidateTraceRecord& c : fw.candidates) {
        nlohmann::json pv = nlohmann::json::array();
        for (const MoveOrPass m : c.pv) {
            pv.push_back(MoveToSchemaString(m));
        }
        fwc.push_back({
            MoveToSchemaString(c.move),
            LifeStatusToString(c.status),
            EvidenceLevelToString(c.evidence_level),
            c.satisfies_target,
            c.proof_or_probe_source,
            c.visits_strict,
            c.visits_lenient,
            c.visits_equal.has_value() ? nlohmann::json(*c.visits_equal) : nlohmann::json(nullptr),
            c.is_sente_solver.has_value() ? nlohmann::json(*c.is_sente_solver) : nlohmann::json(nullptr),
            c.roi_score_strict_solver.has_value() ? nlohmann::json(*c.roi_score_strict_solver) : nlohmann::json(nullptr),
            c.roi_score_lenient_solver.has_value() ? nlohmann::json(*c.roi_score_lenient_solver) : nlohmann::json(nullptr),
            c.roi_score_lead_solver.has_value() ? nlohmann::json(*c.roi_score_lead_solver) : nlohmann::json(nullptr),
            c.missing_metric_reason.has_value() ? nlohmann::json(*c.missing_metric_reason) : nlohmann::json(nullptr),
            std::move(pv),
        });
    }
    nlohmann::json fwt = nlohmann::json::array();
    for (const Tier2BranchRecord& b : fw.tier2_branches) {
        nlohmann::json line = nlohmann::json::array();
        for (const ColoredMove& cm : b.line) {
            line.push_back(nlohmann::json::array({ColorChar(cm.color), MoveToSchemaString(cm.move)}));
        }
        fwt.push_back({
            MoveToSchemaString(b.root_candidate),
            b.reached_plies,
            Tier2StopReasonToString(b.branch_stop_reason),
            std::move(line),
        });
    }
    nlohmann::json fwq = nlohmann::json::array();
    for (const QueryDiagnosticRecord& q : fw.query_diagnostics) {
        fwq.push_back({
            q.query_id,
            q.stage,
            q.probe_id,
            q.calibrated_komi,
            q.visits,
            q.elapsed_ms,
            q.completion_reason,
            q.rules_overridden,
        });
    }
    d["fw"] = {
        {"pid", fw.problem_id},
        {"in", fw.input_sha256},
        {"man", fw.manifest_sha256},
        {"enum", fw.root_candidates_enumerated},
        {"cnt", fw.legal_root_candidate_count},
        {"cands", std::move(fwc)},
        {"br", std::move(fwt)},
        {"qd", std::move(fwq)},
        {"ko",
         {
             fw.ko_diagnostic.involved,
             fw.ko_diagnostic.first_capture_side.has_value()
                 ? nlohmann::json(ColorChar(*fw.ko_diagnostic.first_capture_side))
                 : nlohmann::json(nullptr),
             fw.ko_diagnostic.first_threat_side.has_value()
                 ? nlohmann::json(ColorChar(*fw.ko_diagnostic.first_threat_side))
                 : nlohmann::json(nullptr),
             fw.ko_diagnostic.approach_extra_plies.has_value()
                 ? nlohmann::json(*fw.ko_diagnostic.approach_extra_plies)
                 : nlohmann::json(nullptr),
             fw.ko_diagnostic.exchange_delta_solver.has_value()
                 ? nlohmann::json(*fw.ko_diagnostic.exchange_delta_solver)
                 : nlohmann::json(nullptr),
         }},
    };

    const std::string canonical = d.dump();
    return picosha2::hash256_hex_string(canonical);
}

Expected<std::string, ErrorDetail> ComputeProblemInputSha256(const TsumegoProblem& problem) {
    auto canonical = ComputeCanonicalInputText(problem);
    if (!canonical) {
        return tl::unexpected(std::move(canonical.error()));
    }
    return picosha2::hash256_hex_string(*canonical);
}

SgfTree DistillSolutionSgf(const TreeDistillerInput& input) {
    SgfTree tree;
    tree.board_size = kDefaultBoardSize;

    const BoardState unframed_root =
        (input.ctx != nullptr)
            ? input.ctx->history.history.board()
            : (input.problem != nullptr ? input.problem->initial_board : BoardState{});
    const Color root_player =
        (input.ctx != nullptr)
            ? input.ctx->history.history.to_play()
            : (input.problem != nullptr ? input.problem->to_play : Color::kBlack);

    tree.root.player_to_move = root_player;
    tree.root.add_black = MaskToSortedCoords(unframed_root.black_stones);
    tree.root.add_white = MaskToSortedCoords(unframed_root.white_stones);

    if (input.ctx != nullptr) {
        const BitMask361& sq_mask =
            input.ctx->target.original_target_stones.empty()
                ? input.ctx->target.target_zone
                : input.ctx->target.original_target_stones;
        tree.root.squares = MaskToSortedCoords(sq_mask);
    } else if (input.problem != nullptr) {
        BitMask361 sq_mask;
        if (input.problem->target_coord.has_value() && input.problem->target_coord->is_valid()) {
            sq_mask.set(*input.problem->target_coord);
        }
        if (input.problem->target_zone.has_value()) {
            sq_mask = sq_mask | SanitizeMask(*input.problem->target_zone);
        }
        tree.root.squares = MaskToSortedCoords(sq_mask);
    }

    const std::string polarity_label =
        (input.resolved_polarity.has_value() &&
         (*input.resolved_polarity == ProblemPolarity::kLive ||
          *input.resolved_polarity == ProblemPolarity::kKill))
            ? std::string(PolarityToString(*input.resolved_polarity))
            : std::string("unresolved");
    const std::string summary_comment =
        "polarity=" + polarity_label +
        ", status=" + std::string(LifeStatusToString(input.best_status)) +
        ", evidence=" + std::string(EvidenceLevelToString(input.evidence_level)) +
        ", goal_achieved=" + std::string(input.status_goal_achieved ? "true" : "false") +
        ", root_opt=" + std::string(input.root_optimality_confirmed ? "true" : "false") +
        ", stop=" + std::string(StopReasonToString(input.stop_reason));
    tree.game_comment = summary_comment;
    tree.root.comment = summary_comment;

    const bool is_root_terminal =
        (input.stop_reason == StopReason::kRuleTerminated && input.best_moves.empty());
    if (is_root_terminal || input.ctx == nullptr) {
        return tree;
    }

    const BitMask361 artificial_mask = SanitizeMask(input.artificial_probe_moves);
    if (input.goal_proving_move.has_value() &&
        !input.goal_proving_move->is_pass() &&
        input.goal_proving_move->is_valid() &&
        !artificial_mask.test(input.goal_proving_move->index)) {
        tree.root.triangles.push_back(input.goal_proving_move->to_coord());
    }

    // Labels LB[xx:rank] for unique non-pass ranked candidates (no duplicates allowed by SerializeSgf).
    std::array<bool, kBoardIntersections> labeled_coords{};
    uint32_t rank_num = 1U;
    for (const MoveEvalSummary& cand : input.best_moves) {
        if (cand.move.is_pass() || !cand.move.is_valid() || artificial_mask.test(cand.move.index)) {
            continue;
        }
        if (!labeled_coords[cand.move.index]) {
            labeled_coords[cand.move.index] = true;
            tree.root.labels.push_back(SgfLabel{
                .coord = cand.move.to_coord(),
                .text = std::to_string(rank_num),
            });
            if (rank_num >= 9U) {
                break;
            }
        }
        ++rank_num;
    }

    // MA marks for up to Top-3 inferior / losing candidates (never marking best_moves[0]).
    std::array<bool, kBoardIntersections> ma_coords{};
    if (!input.best_moves.empty()) {
        for (std::size_t i = 1U; i < input.best_moves.size() && tree.root.marks.size() < 3U; ++i) {
            const MoveEvalSummary& m = input.best_moves[i];
            if (m.move == input.best_moves[0].move || m.move.is_pass() ||
                !m.move.is_valid() || artificial_mask.test(m.move.index) ||
                ma_coords[m.move.index]) {
                continue;
            }
            const bool satisfying = input.problem &&
                input.problem->objective_mode == QueryObjectiveMode::kFindSatisfyingMove;
            if ((satisfying && !m.satisfies_target) ||
                (!satisfying && m.status != input.best_moves[0].status && m.is_suboptimal)) {
                ma_coords[m.move.index] = true;
                tree.root.marks.push_back(m.move.to_coord());
            }
        }
    }

    const SurvivalTracker& root_tracker = input.ctx->survival_tracker;

    // Mainline variation from best_moves[0].
    if (!input.best_moves.empty()) {
        const MoveEvalSummary& primary = input.best_moves[0];
        std::vector<MoveOrPass> main_line = primary.pv;
        if (main_line.empty() || main_line[0] != primary.move) {
            main_line = {primary.move};
        }
        AppendValidatedUnframedBranch(
            tree.root,
            root_tracker,
            artificial_mask,
            main_line,
            "MainLine",
            "main: " + primary.solver_facing_label + " [" +
                std::string(EvidenceLevelToString(primary.evidence_level)) + "]");
    }

    // Up to 3 distinct alternative/refutation variations (prefer refuted Tier-2 branches, then other candidates).
    std::size_t alt_count = 0U;
    std::array<bool, kBoardIntersections + 1U> emitted_alt_roots{};
    if (!input.best_moves.empty()) {
        emitted_alt_roots[input.best_moves[0].move.index] = true;
    }

    for (const Tier2BranchRecord& branch : input.tier2_branches) {
        if (alt_count >= 3U) {
            break;
        }
        const MoveOrPass root_mv = branch.root_candidate;
        if (!root_mv.is_pass() && (!root_mv.is_valid() || artificial_mask.test(root_mv.index))) {
            continue;
        }
        if (branch.branch_stop_reason != Tier2BranchStopReason::kRefuted) {
            continue;
        }
        if (emitted_alt_roots[root_mv.index]) {
            continue;
        }
        emitted_alt_roots[root_mv.index] = true;
        if (!branch.line.empty()) {
            AppendValidatedColoredBranch(
                tree.root,
                root_tracker,
                artificial_mask,
                branch.line,
                "Refutation",
                "refuted (" + std::string(Tier2StopReasonToString(branch.branch_stop_reason)) + ")");
        } else {
            const std::array<MoveOrPass, 1> single{root_mv};
            AppendValidatedUnframedBranch(
                tree.root,
                root_tracker,
                artificial_mask,
                single,
                "Refutation",
                "refuted");
        }
        ++alt_count;
    }

    for (std::size_t i = 1U; i < input.best_moves.size() && alt_count < 3U; ++i) {
        const MoveEvalSummary& cand = input.best_moves[i];
        if (emitted_alt_roots[cand.move.index]) {
            continue;
        }
        if (!cand.move.is_pass() && artificial_mask.test(cand.move.index)) {
            continue;
        }
        emitted_alt_roots[cand.move.index] = true;
        std::vector<MoveOrPass> line = cand.pv;
        if (line.empty() || line[0] != cand.move) {
            line = {cand.move};
        }
        AppendValidatedUnframedBranch(
            tree.root,
            root_tracker,
            artificial_mask,
            line,
            "Variation",
            cand.solver_facing_label + " [" +
                std::string(EvidenceLevelToString(cand.evidence_level)) + "]");
        ++alt_count;
    }

    return tree;
}

TrajectoryRecord BuildFlywheelTrajectoryRecord(const FlywheelRecordInput& input) {
    TrajectoryRecord rec;
    rec.schema_version = 1U;
    rec.problem_id = input.problem_id.empty() ? std::string("unknown") : input.problem_id;
    rec.input_sha256 = input.input_sha256;
    rec.manifest_sha256 = input.manifest_sha256;
    rec.resolved_polarity = input.resolved_polarity;
    if (input.problem != nullptr) {
        rec.survival_semantics = input.problem->survival_semantics;
        rec.objective_mode = input.problem->objective_mode;
        rec.acceptable_statuses = input.problem->acceptable_statuses;
    }
    rec.goal_proving_move = input.goal_proving_move;
    rec.status_goal_achieved = input.status_goal_achieved;
    rec.tiebreak_optimization_completed = input.tiebreak_optimization_completed;
    rec.all_candidates_evaluated = input.all_candidates_evaluated;
    rec.root_optimality_confirmed = input.root_optimality_confirmed;
    rec.stop_reason = input.stop_reason;
    rec.history_assumption = input.history_assumption;
    rec.framing_error = input.framing_error;
    rec.root_candidates_enumerated =
        input.entered_move_selection ? input.root_candidates_enumerated : false;
    rec.legal_root_candidate_count =
        input.entered_move_selection ? input.legal_root_candidate_count : 0U;
    rec.ko_diagnostic = input.ko_diagnostic;
    rec.tier2_branches = input.tier2_branches;
    rec.query_diagnostics = input.query_diagnostics;

    if (input.entered_move_selection) {
        rec.candidates.reserve(input.candidate_sources.size());
        for (const CandidateTraceSource& src : input.candidate_sources) {
            CandidateTraceRecord ctr;
            ctr.move = src.metadata.summary.move;
            ctr.status = src.metadata.summary.status;
            ctr.evidence_level = src.metadata.summary.evidence_level;
            ctr.satisfies_target = src.metadata.summary.satisfies_target;
            ctr.proof_or_probe_source =
                src.proof_or_probe_source.empty()
                    ? ((ctr.evidence_level == EvidenceLevel::kRuleProven)
                           ? std::string("original_board_rule_proof")
                           : ((ctr.evidence_level == EvidenceLevel::kEngineEstimated)
                                  ? std::string("strict+lenient")
                                  : std::string("unresolved")))
                    : src.proof_or_probe_source;
            ctr.visits_strict = src.visits_strict;
            ctr.visits_lenient = src.visits_lenient;
            ctr.visits_equal = src.visits_equal;
            ctr.is_sente_solver = src.metadata.summary.is_sente_solver;
            ctr.roi_score_strict_solver = src.metadata.roi_score_strict_solver;
            ctr.roi_score_lenient_solver = src.metadata.roi_score_lenient_solver;
            ctr.roi_score_lead_solver = src.metadata.summary.roi_score_lead_solver;
            if (!ctr.is_sente_solver.has_value() || !ctr.roi_score_strict_solver.has_value() ||
                !ctr.roi_score_lenient_solver.has_value() || !ctr.roi_score_lead_solver.has_value()) {
                ctr.missing_metric_reason =
                    (src.metadata.missing_metric_reason.has_value() &&
                     !src.metadata.missing_metric_reason->empty())
                        ? src.metadata.missing_metric_reason
                        : std::optional<std::string>{"metric_not_available"};
            } else {
                ctr.missing_metric_reason = std::nullopt;
            }
            ctr.pv = src.metadata.summary.pv;
            rec.candidates.push_back(std::move(ctr));
        }
    }

    return rec;
}

Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(const TrajectoryExportInput& input) {
    if (input.problem == nullptr || input.report == nullptr) {
        return tl::unexpected(MakeInputHashError(
            "trajectory", "SerializeTrajectoryRecordJson requires non-null problem and report."));
    }
    const TsumegoProblem& problem = *input.problem;
    const SolveReport& report = *input.report;

    if (const auto budget_ok = ValidateQueryBudgetConfig(problem.budget); !budget_ok) {
        return tl::unexpected(MakeInputHashError("effective_budget", budget_ok.error().message));
    }

    auto sha_res = ComputeProblemInputSha256(problem);
    if (!sha_res) {
        return tl::unexpected(std::move(sha_res.error()));
    }
    const std::string& input_sha = *sha_res;
    if (!input.input_sha256.empty() && input.input_sha256 != input_sha) {
        return tl::unexpected(MakeInputHashError(
            "input_sha256",
            "Explicit input_sha256 does not match canonical hash of problem."));
    }
    if (!report.flywheel_record.input_sha256.empty() &&
        report.flywheel_record.input_sha256 != input_sha) {
        return tl::unexpected(MakeInputHashError(
            "report.flywheel_record.input_sha256",
            "SolveReport flywheel_record.input_sha256 does not match problem."));
    }
    if (!input.manifest_sha256.empty() && !report.flywheel_record.manifest_sha256.empty() &&
        input.manifest_sha256 != report.flywheel_record.manifest_sha256) {
        return tl::unexpected(MakeInputHashError(
            "manifest_sha256",
            "Explicit manifest_sha256 does not match report.flywheel_record.manifest_sha256."));
    }

    const auto fresh_f1 = AnalyzeProblemF1(problem);
    if (fresh_f1.has_value()) {
        if (input.ctx != nullptr && !ResolvedContextMatches(*input.ctx, *fresh_f1)) {
            return tl::unexpected(MakeInputHashError(
                "ctx",
                "Provided ResolvedProblemContext does not match AnalyzeProblemF1(problem)."));
        }
        if (report.resolved_polarity.has_value()) {
            if (*report.resolved_polarity != fresh_f1->target.resolved_polarity) {
                return tl::unexpected(MakeInputHashError(
                    "report.resolved_polarity",
                    "SolveReport resolved_polarity does not match AnalyzeProblemF1(problem)."));
            }
            if (report.history_assumption != fresh_f1->history.history_assumption) {
                return tl::unexpected(MakeInputHashError(
                    "report.history_assumption",
                    "SolveReport history_assumption does not match AnalyzeProblemF1(problem)."));
            }
        }
    } else {
        if (input.ctx != nullptr) {
            return tl::unexpected(MakeInputHashError(
                "ctx",
                "Non-null ResolvedProblemContext provided for problem whose AnalyzeProblemF1 failed."));
        }
        if (report.resolved_polarity.has_value()) {
            return tl::unexpected(MakeInputHashError(
                "report.resolved_polarity",
                "SolveReport has resolved_polarity for a problem whose AnalyzeProblemF1 failed."));
        }
    }
    const ResolvedProblemContext* eff_ctx =
        (fresh_f1.has_value() && (input.ctx != nullptr || report.resolved_polarity.has_value()))
            ? &(*fresh_f1)
            : nullptr;

    const std::string manifest_sha =
        !input.manifest_sha256.empty()
            ? input.manifest_sha256
            : (!report.flywheel_record.manifest_sha256.empty()
                   ? report.flywheel_record.manifest_sha256
                   : (input.export_context != nullptr &&
                              !input.export_context->manifest_sha256.empty()
                          ? input.export_context->manifest_sha256
                          : std::string(64U, '0')));

    const SolverTrajectoryExportContext* export_ctx = input.export_context.get();
    if (export_ctx != nullptr) {
        if (export_ctx->input_sha256.empty() || export_ctx->input_sha256 != input_sha) {
            return tl::unexpected(MakeInputHashError(
                "export_context.input_sha256",
                "SolverTrajectoryExportContext input_sha256 is missing or does not match problem."));
        }
        if (export_ctx->manifest_sha256.empty() || export_ctx->manifest_sha256 != manifest_sha) {
            return tl::unexpected(MakeInputHashError(
                "export_context.manifest_sha256",
                "SolverTrajectoryExportContext manifest_sha256 is missing or does not match manifest."));
        }
        if (export_ctx->report_total_wall_ms.has_value() &&
            *export_ctx->report_total_wall_ms != report.budget_stats.total_wall_ms) {
            return tl::unexpected(MakeInputHashError(
                "export_context.report_total_wall_ms",
                "SolverTrajectoryExportContext report_total_wall_ms does not match report."));
        }
        if (export_ctx->report_stop_reason.has_value() &&
            *export_ctx->report_stop_reason != report.stop_reason) {
            return tl::unexpected(MakeInputHashError(
                "export_context.report_stop_reason",
                "SolverTrajectoryExportContext report_stop_reason does not match report."));
        }
        if (export_ctx->report_best_status.has_value() &&
            *export_ctx->report_best_status != report.best_status) {
            return tl::unexpected(MakeInputHashError(
                "export_context.report_best_status",
                "SolverTrajectoryExportContext report_best_status does not match report."));
        }
        if (export_ctx->bound_report_sha256.empty()) {
            return tl::unexpected(MakeInputHashError(
                "export_context.bound_report_sha256",
                "SolverTrajectoryExportContext bound_report_sha256 is required."));
        }
        const auto rep_digest = ComputeSolveReportDigest(report);
        if (!rep_digest) {
            return tl::unexpected(std::move(rep_digest.error()));
        }
        if (*rep_digest != export_ctx->bound_report_sha256) {
            return tl::unexpected(MakeInputHashError(
                "export_context.bound_report_sha256",
                "SolverTrajectoryExportContext bound_report_sha256 does not match report."));
        }
        if (!input.query_exports.empty() || !input.unchecked_entries.empty() ||
            !input.candidate_sources.empty() || input.entered_move_selection.has_value() ||
            !input.target_zone_reason.empty() || !input.target_chains_reason.empty() ||
            input.seki_check_result.has_value() || !input.seki_check_reason.empty() ||
            input.ko_reason.has_value() || input.ko_answered_branch_id.has_value() ||
            input.ko_answered_settled_points.has_value() || input.ko_ignored_branch_id.has_value() ||
            input.ko_ignored_settled_points.has_value()) {
            return tl::unexpected(MakeInputHashError(
                "export_context.override",
                "External TrajectoryExportInput metadata overrides cannot replace bound export_context evidence."));
        }
    }

    const bool eff_entered_move_selection =
        input.entered_move_selection.has_value()
            ? *input.entered_move_selection
            : (export_ctx != nullptr ? export_ctx->entered_move_selection : false);
    const std::string& eff_target_zone_reason =
        !input.target_zone_reason.empty()
            ? input.target_zone_reason
            : (export_ctx != nullptr ? export_ctx->target_zone_reason : std::string{});
    const std::string& eff_target_chains_reason =
        !input.target_chains_reason.empty()
            ? input.target_chains_reason
            : (export_ctx != nullptr ? export_ctx->target_chains_reason : std::string{});

    const std::vector<QueryExportMetadata>& eff_query_exports =
        !input.query_exports.empty()
            ? input.query_exports
            : (export_ctx != nullptr ? export_ctx->query_exports : input.query_exports);
    const std::vector<UncheckedCandidateEntry>& eff_unchecked_entries =
        !input.unchecked_entries.empty()
            ? input.unchecked_entries
            : (export_ctx != nullptr ? export_ctx->unchecked_entries : input.unchecked_entries);

    if (eff_query_exports.empty() && !report.flywheel_record.query_diagnostics.empty()) {
        return tl::unexpected(MakeInputHashError(
            "query_exports",
            "Missing SolverTrajectoryExportContext / query_exports for report query_diagnostics."));
    }
    if (!report.flywheel_record.query_diagnostics.empty() || export_ctx != nullptr) {
        if (eff_query_exports.size() != report.flywheel_record.query_diagnostics.size()) {
            return tl::unexpected(MakeInputHashError(
                "query_exports",
                "query_exports count does not match report.flywheel_record.query_diagnostics."));
        }
        for (std::size_t i = 0; i < report.flywheel_record.query_diagnostics.size(); ++i) {
            if (!QueryExportMatchesReportDiagnostic(
                    eff_query_exports[i], report.flywheel_record.query_diagnostics[i])) {
                return tl::unexpected(MakeInputHashError(
                    "query_exports",
                    "query_exports entry does not match report.flywheel_record.query_diagnostics."));
            }
        }
    }
    for (const QueryExportMetadata& qm : eff_query_exports) {
        if (qm.max_visits_requested == 0U) {
            return tl::unexpected(MakeInputHashError(
                "query_exports.max_visits_requested",
                "Missing max_visits_requested (>= 1) in query export metadata."));
        }
        if (problem.history_origin == HistoryOrigin::kGameHistory) {
            if (qm.history_path.size() < problem.pre_moves.size()) {
                return tl::unexpected(MakeInputHashError(
                    "query_exports.history_path",
                    "kGameHistory query_exports history_path is shorter than problem.pre_moves."));
            }
            for (std::size_t pi = 0; pi < problem.pre_moves.size(); ++pi) {
                if (qm.history_path[pi].color != problem.pre_moves[pi].color ||
                    qm.history_path[pi].move != problem.pre_moves[pi].move) {
                    return tl::unexpected(MakeInputHashError(
                        "query_exports.history_path",
                        "kGameHistory query_exports history_path does not start with problem.pre_moves."));
                }
            }
        }
        uint32_t tagged_visits = 0U;
        std::string_view tagged_suffix;
        if (ParseTrailingQueryBindingTag(qm.diagnostic.query_id, &tagged_visits, &tagged_suffix)) {
            const std::string expected_suffix =
                FormatQueryBindingSuffix(qm.max_visits_requested, qm.history_path);
            if (qm.max_visits_requested != tagged_visits || tagged_suffix != expected_suffix) {
                return tl::unexpected(MakeInputHashError(
                    "query_exports.binding",
                    "QueryExportMetadata max_visits_requested or history_path mismatches query_id binding."));
            }
        }
    }
    if (eff_entered_move_selection) {
        if (eff_unchecked_entries.size() != report.budget_stats.unchecked_candidates.size()) {
            return tl::unexpected(MakeInputHashError(
                "unchecked_candidates",
                "Missing or mismatched UncheckedCandidateEntry metadata for unchecked_candidates."));
        }
        for (std::size_t i = 0; i < eff_unchecked_entries.size(); ++i) {
            if (eff_unchecked_entries[i].move != report.budget_stats.unchecked_candidates[i]) {
                return tl::unexpected(MakeInputHashError(
                    "unchecked_candidates",
                    "UncheckedCandidateEntry move does not match report.budget_stats.unchecked_candidates."));
            }
        }
    }

    auto sgf_res = SerializeSgf(report.solution_sgf);
    if (!sgf_res) {
        return tl::unexpected(std::move(sgf_res.error().detail));
    }

    nlohmann::json obj = nlohmann::json::object();
    obj["schema_version"] = 1;
    obj["problem_id"] = input.problem_id.empty()
                            ? (report.flywheel_record.problem_id.empty()
                                   ? std::string("problem")
                                   : report.flywheel_record.problem_id)
                            : input.problem_id;
    obj["input_sha256"] = input_sha;
    obj["manifest_sha256"] = manifest_sha;
    obj["effective_budget"] = {
        {"total_query_budget", problem.budget.total_query_budget},
        {"max_focus_queries", problem.budget.max_focus_queries},
        {"max_tier2_queries", problem.budget.max_tier2_queries},
        {"max_fallback_queries", problem.budget.max_fallback_queries},
        {"min_candidate_visits", problem.budget.min_candidate_visits},
        {"tier2_max_plies", problem.budget.tier2_max_plies},
        {"timeout_ms", problem.budget.timeout_ms},
    };

    if (problem.target_coord.has_value() && problem.target_coord->is_valid()) {
        if (const auto s = FormatSgfCoord(*problem.target_coord)) {
            obj["target_coord"] = *s;
        } else {
            obj["target_coord"] = nullptr;
        }
    } else {
        obj["target_coord"] = nullptr;
    }

    if (eff_ctx != nullptr && !SanitizeMask(eff_ctx->target.target_zone).empty()) {
        obj["target_zone"] = MaskToSortedCoordStrings(eff_ctx->target.target_zone);
        obj["target_zone_reason"] = nullptr;
    } else {
        obj["target_zone"] = nullptr;
        obj["target_zone_reason"] =
            eff_target_zone_reason.empty() ? std::string("target_not_resolved") : eff_target_zone_reason;
    }

    if (eff_ctx != nullptr && !SanitizeMask(eff_ctx->target.original_target_stones).empty()) {
        obj["target_chains"] = MaskToSortedCoordStrings(eff_ctx->target.original_target_stones);
        obj["target_chains_reason"] = nullptr;
    } else {
        obj["target_chains"] = nullptr;
        obj["target_chains_reason"] =
            eff_target_chains_reason.empty()
                ? std::string("no_original_target_chains")
                : eff_target_chains_reason;
    }

    obj["entered_move_selection"] = eff_entered_move_selection;
    obj["resolved_polarity"] =
        report.resolved_polarity.has_value()
            ? nlohmann::json(PolarityToString(*report.resolved_polarity))
            : nlohmann::json(nullptr);
    obj["survival_semantics"] = SurvivalSemanticsToString(problem.survival_semantics);
    obj["preference_order"] = PreferenceOrderToString(problem.preference_order);
    obj["objective_mode"] = ObjectiveModeToString(problem.objective_mode);

    nlohmann::json acc_arr = nlohmann::json::array();
    if (problem.objective_mode == QueryObjectiveMode::kFindSatisfyingMove) {
        for (const LifeStatus st : {LifeStatus::kDead,
                                    LifeStatus::kDefenderFavorableKo,
                                    LifeStatus::kDefenderUnfavorableKo,
                                    LifeStatus::kSeki,
                                    LifeStatus::kUnconditionalAlive}) {
            if ((problem.acceptable_statuses & ToStatusBit(st)) != 0U) {
                acc_arr.push_back(LifeStatusToString(st));
            }
        }
    }
    obj["acceptable_statuses"] = std::move(acc_arr);

    obj["best_status"] = LifeStatusToString(report.best_status);
    obj["evidence_level"] = EvidenceLevelToString(report.evidence_level);
    obj["goal_proving_move"] =
        report.goal_proving_move.has_value()
            ? nlohmann::json(MoveToSchemaString(*report.goal_proving_move))
            : nlohmann::json(nullptr);
    obj["status_goal_achieved"] = report.status_goal_achieved;
    obj["tiebreak_optimization_completed"] = report.tiebreak_optimization_completed;
    obj["all_candidates_evaluated"] = report.all_candidates_evaluated;
    obj["root_optimality_confirmed"] = report.root_optimality_confirmed;
    obj["stop_reason"] = StopReasonToString(report.stop_reason);
    obj["history_assumption"] = HistoryAssumptionToString(report.history_assumption);
    obj["framing_error"] =
        report.framing_error.has_value()
            ? nlohmann::json(FramingErrorToString(*report.framing_error))
            : nlohmann::json(nullptr);
    obj["is_sente_solver"] =
        report.is_sente_solver.has_value()
            ? nlohmann::json(*report.is_sente_solver)
            : nlohmann::json(nullptr);
    obj["roi_score_lead_solver"] =
        report.roi_score_lead_solver.has_value()
            ? nlohmann::json(*report.roi_score_lead_solver)
            : nlohmann::json(nullptr);
    obj["root_candidates_enumerated"] =
        eff_entered_move_selection ? report.flywheel_record.root_candidates_enumerated : false;
    obj["legal_root_candidate_count"] =
        eff_entered_move_selection ? report.flywheel_record.legal_root_candidate_count : 0U;

    obj["budget_stats"] = {
        {"root_probe_queries", report.budget_stats.root_probe_queries},
        {"focus_and_refill_queries", report.budget_stats.focus_and_refill_queries},
        {"tier2_queries", report.budget_stats.tier2_queries},
        {"fallback_queries", report.budget_stats.fallback_queries},
        {"total_wall_ms", report.budget_stats.total_wall_ms},
    };

    auto lookup_trace = [&](MoveOrPass mv) -> const CandidateTraceSource* {
        for (const CandidateTraceSource& src : input.candidate_sources) {
            if (src.metadata.summary.move == mv) {
                return &src;
            }
        }
        return nullptr;
    };

    auto lookup_flywheel_candidate = [&](MoveOrPass mv) -> const CandidateTraceRecord* {
        for (const CandidateTraceRecord& ctr : report.flywheel_record.candidates) {
            if (ctr.move == mv) {
                return &ctr;
            }
        }
        return nullptr;
    };

    auto serialize_candidate = [&](const MoveEvalSummary& s) {
        const CandidateTraceSource* src = lookup_trace(s.move);
        const CandidateTraceRecord* fw_c =
            (src == nullptr) ? lookup_flywheel_candidate(s.move) : nullptr;
        const std::optional<double> strict_sc =
            src ? src->metadata.roi_score_strict_solver
                : (fw_c ? fw_c->roi_score_strict_solver : std::optional<double>{});
        const std::optional<double> lenient_sc =
            src ? src->metadata.roi_score_lenient_solver
                : (fw_c ? fw_c->roi_score_lenient_solver : std::optional<double>{});
        const uint32_t visits_strict =
            src ? src->visits_strict : (fw_c ? fw_c->visits_strict : 0U);
        const uint32_t visits_lenient =
            src ? src->visits_lenient : (fw_c ? fw_c->visits_lenient : 0U);
        const std::optional<uint32_t> visits_equal =
            src ? src->visits_equal : (fw_c ? fw_c->visits_equal : std::optional<uint32_t>{});
        const std::string proof_src =
            (src && !src->proof_or_probe_source.empty())
                ? src->proof_or_probe_source
                : ((fw_c && !fw_c->proof_or_probe_source.empty())
                       ? fw_c->proof_or_probe_source
                       : ((s.evidence_level == EvidenceLevel::kRuleProven)
                              ? std::string("original_board_rule_proof")
                              : ((s.evidence_level == EvidenceLevel::kEngineEstimated)
                                     ? std::string("strict+lenient")
                                     : std::string("unresolved"))));
        const bool any_missing = !s.is_sente_solver.has_value() || !strict_sc.has_value() ||
                                 !lenient_sc.has_value() || !s.roi_score_lead_solver.has_value();
        nlohmann::json missing_reason = nullptr;
        if (any_missing) {
            if (src && src->metadata.missing_metric_reason.has_value() &&
                !src->metadata.missing_metric_reason->empty()) {
                missing_reason = *src->metadata.missing_metric_reason;
            } else if (fw_c && fw_c->missing_metric_reason.has_value() &&
                       !fw_c->missing_metric_reason->empty()) {
                missing_reason = *fw_c->missing_metric_reason;
            } else {
                missing_reason = "metric_not_available";
            }
        }
        nlohmann::json pv_arr = nlohmann::json::array();
        for (const MoveOrPass mv : s.pv) {
            pv_arr.push_back(MoveToSchemaString(mv));
        }
        return nlohmann::json{
            {"move", MoveToSchemaString(s.move)},
            {"status", LifeStatusToString(s.status)},
            {"evidence_level", EvidenceLevelToString(s.evidence_level)},
            {"satisfies_target", s.satisfies_target},
            {"solver_facing_label",
             s.solver_facing_label.empty() ? std::string("未知") : s.solver_facing_label},
            {"is_suboptimal", s.is_suboptimal},
            {"proof_or_probe_source", proof_src},
            {"visits_strict", visits_strict},
            {"visits_lenient", visits_lenient},
            {"visits_equal",
             visits_equal.has_value()
                 ? nlohmann::json(*visits_equal)
                 : nlohmann::json(nullptr)},
            {"is_sente_solver",
             s.is_sente_solver.has_value()
                 ? nlohmann::json(*s.is_sente_solver)
                 : nlohmann::json(nullptr)},
            {"roi_score_strict_solver",
             strict_sc.has_value() ? nlohmann::json(*strict_sc) : nlohmann::json(nullptr)},
            {"roi_score_lenient_solver",
             lenient_sc.has_value() ? nlohmann::json(*lenient_sc) : nlohmann::json(nullptr)},
            {"roi_score_lead_solver",
             s.roi_score_lead_solver.has_value()
                 ? nlohmann::json(*s.roi_score_lead_solver)
                 : nlohmann::json(nullptr)},
            {"missing_metric_reason", missing_reason},
            {"pv", std::move(pv_arr)},
        };
    };

    nlohmann::json best_arr = nlohmann::json::array();
    nlohmann::json unres_arr = nlohmann::json::array();
    nlohmann::json unchk_arr = nlohmann::json::array();
    if (eff_entered_move_selection) {
        for (const MoveEvalSummary& m : report.best_moves) {
            best_arr.push_back(serialize_candidate(m));
        }
        for (const MoveEvalSummary& m : report.unresolved_moves) {
            unres_arr.push_back(serialize_candidate(m));
        }
        for (const UncheckedCandidateEntry& u : eff_unchecked_entries) {
            unchk_arr.push_back({
                {"move", MoveToSchemaString(u.move)},
                {"reason", UncheckedReasonToSchemaString(u.reason)},
                {"detail", UncheckedDetailForSchema(u.reason)},
            });
        }
    }
    obj["best_moves"] = std::move(best_arr);
    obj["unresolved_moves"] = std::move(unres_arr);
    obj["unchecked_candidates"] = std::move(unchk_arr);

    const std::optional<SekiCheckResult> eff_seki_res =
        input.seki_check_result.has_value()
            ? input.seki_check_result
            : (export_ctx != nullptr ? export_ctx->seki_check_result : std::nullopt);
    const std::string eff_seki_reason =
        !input.seki_check_reason.empty()
            ? input.seki_check_reason
            : (export_ctx != nullptr ? export_ctx->seki_check_reason : std::string{});
    if (eff_seki_res.has_value()) {
        obj["seki_check_result"] = ToString(*eff_seki_res);
        obj["seki_check_reason"] =
            eff_seki_reason.empty()
                ? nlohmann::json("evaluated")
                : nlohmann::json(eff_seki_reason);
    } else {
        obj["seki_check_result"] = nullptr;
        obj["seki_check_reason"] =
            eff_seki_reason.empty()
                ? std::string("seki_check_not_triggered")
                : eff_seki_reason;
    }

    const KoDiagnosticRecord& ko = report.flywheel_record.ko_diagnostic;
    const std::optional<std::string> eff_ko_ans_id =
        input.ko_answered_branch_id.has_value()
            ? input.ko_answered_branch_id
            : (export_ctx != nullptr ? export_ctx->ko_answered_branch_id : std::nullopt);
    const std::optional<uint32_t> eff_ko_ans_pts =
        input.ko_answered_settled_points.has_value()
            ? input.ko_answered_settled_points
            : (export_ctx != nullptr ? export_ctx->ko_answered_settled_points : std::nullopt);
    const std::optional<std::string> eff_ko_ign_id =
        input.ko_ignored_branch_id.has_value()
            ? input.ko_ignored_branch_id
            : (export_ctx != nullptr ? export_ctx->ko_ignored_branch_id : std::nullopt);
    const std::optional<uint32_t> eff_ko_ign_pts =
        input.ko_ignored_settled_points.has_value()
            ? input.ko_ignored_settled_points
            : (export_ctx != nullptr ? export_ctx->ko_ignored_settled_points : std::nullopt);
    const std::optional<std::string> eff_ko_reason =
        input.ko_reason.has_value()
            ? input.ko_reason
            : (export_ctx != nullptr ? export_ctx->ko_reason : std::nullopt);

    nlohmann::json ko_obj;
    ko_obj["involved"] = ko.involved;
    ko_obj["first_capture_side"] =
        ko.first_capture_side.has_value()
            ? nlohmann::json(ColorChar(*ko.first_capture_side))
            : nlohmann::json(nullptr);
    ko_obj["first_threat_side"] =
        ko.first_threat_side.has_value()
            ? nlohmann::json(ColorChar(*ko.first_threat_side))
            : nlohmann::json(nullptr);
    ko_obj["approach_extra_plies"] =
        ko.approach_extra_plies.has_value()
            ? nlohmann::json(*ko.approach_extra_plies)
            : nlohmann::json(nullptr);
    ko_obj["exchange_delta_solver"] =
        ko.exchange_delta_solver.has_value()
            ? nlohmann::json(*ko.exchange_delta_solver)
            : nlohmann::json(nullptr);
    ko_obj["answered_branch"] =
        (eff_ko_ans_id.has_value() && eff_ko_ans_pts.has_value())
            ? nlohmann::json{{"template_id", *eff_ko_ans_id},
                             {"settled_points", *eff_ko_ans_pts}}
            : nlohmann::json(nullptr);
    ko_obj["ignored_branch"] =
        (eff_ko_ign_id.has_value() && eff_ko_ign_pts.has_value())
            ? nlohmann::json{{"template_id", *eff_ko_ign_id},
                             {"settled_points", *eff_ko_ign_pts}}
            : nlohmann::json(nullptr);
    if (ko.involved) {
        if (!ko.exchange_delta_solver.has_value()) {
            ko_obj["reason"] =
                (eff_ko_reason.has_value() && !eff_ko_reason->empty())
                    ? *eff_ko_reason
                    : std::string("ko_exchange_delta_not_evaluated");
        } else {
            ko_obj["reason"] =
                (eff_ko_reason.has_value() && !eff_ko_reason->empty())
                    ? nlohmann::json(*eff_ko_reason)
                    : nlohmann::json(nullptr);
        }
    } else {
        ko_obj["reason"] =
            (eff_ko_reason.has_value() && !eff_ko_reason->empty())
                ? *eff_ko_reason
                : std::string("no_ko_flip_observed");
    }
    obj["ko_diagnostic"] = std::move(ko_obj);

    nlohmann::json branches_arr = nlohmann::json::array();
    for (const Tier2BranchRecord& b : report.flywheel_record.tier2_branches) {
        nlohmann::json line_arr = nlohmann::json::array();
        for (const ColoredMove& cm : b.line) {
            line_arr.push_back(nlohmann::json::array({ColorChar(cm.color), MoveToSchemaString(cm.move)}));
        }
        branches_arr.push_back({
            {"root_candidate", MoveToSchemaString(b.root_candidate)},
            {"reached_plies", b.reached_plies},
            {"branch_stop_reason", Tier2StopReasonToString(b.branch_stop_reason)},
            {"line", std::move(line_arr)},
        });
    }
    obj["tier2_branches"] = std::move(branches_arr);

    nlohmann::json q_arr = nlohmann::json::array();
    auto emit_query = [&](const QueryDiagnosticRecord& q,
                          std::span<const ColoredMove> history_path,
                          const QueryExportMetadata* meta) {
        nlohmann::json hpath = nlohmann::json::array();
        for (const ColoredMove& cm : history_path) {
            hpath.push_back(nlohmann::json::array({ColorChar(cm.color), MoveToSchemaString(cm.move)}));
        }
        const std::string norm_reason = q.rules_overridden ? "rules_overridden" :
            NormalizeCompletionReasonForSchema(q.completion_reason);
        nlohmann::json ref_state = nullptr;
        nlohmann::json ref_reason = nullptr;
        if (meta != nullptr && meta->has_reference_state) {
            nlohmann::json inst_arr = nlohmann::json::array();
            const std::size_t n_inst =
                std::min(meta->instance_template_ids.size(), meta->instance_anchors.size());
            for (std::size_t idx = 0; idx < n_inst; ++idx) {
                const uint8_t orient =
                    (idx < meta->instance_orientations.size()) ? meta->instance_orientations[idx] : 0U;
                const bool cswap =
                    (idx < meta->instance_color_swapped.size())
                        ? static_cast<bool>(meta->instance_color_swapped[idx])
                        : meta->color_swapped;
                const auto anchor_s = FormatSgfCoord(meta->instance_anchors[idx]);
                inst_arr.push_back({
                    {"template_id", meta->instance_template_ids[idx]},
                    {"anchor", anchor_s ? *anchor_s : std::string("aa")},
                    {"orientation", orient},
                    {"color_swapped", cswap},
                });
            }
            nlohmann::json dame_s = nullptr;
            if (meta->sente_dame_coord.has_value() && meta->sente_dame_coord->is_valid()) {
                if (const auto ds = FormatSgfCoord(*meta->sente_dame_coord)) {
                    dame_s = *ds;
                }
            }
            ref_state = {
                {"template_set_version",
                 meta->template_set_version.empty()
                     ? std::string(kDefaultKoThreatTemplateSetVersion)
                     : meta->template_set_version},
                {"sente_dame_point", dame_s},
                {"instances", std::move(inst_arr)},
            };
        } else {
            ref_reason =
                (meta != nullptr && !meta->reference_state_reason.empty())
                    ? meta->reference_state_reason
                    : std::string("no_external_ko_bank_template");
        }
        nlohmann::json cancel_ms = nullptr;
        nlohmann::json stop_ms = nullptr;
        if (norm_reason == "cancelled" && meta != nullptr &&
            meta->cancel_dispatch_ms.has_value() && meta->stop_confirm_ms.has_value() &&
            std::isfinite(*meta->cancel_dispatch_ms) && std::isfinite(*meta->stop_confirm_ms) &&
            *meta->cancel_dispatch_ms >= 0.0 && *meta->stop_confirm_ms >= 0.0) {
            cancel_ms = *meta->cancel_dispatch_ms;
            stop_ms = *meta->stop_confirm_ms;
        }
        const std::string qid_str = q.query_id.empty() ? std::string("q_0") : q.query_id;
        q_arr.push_back({
            {"query_id", qid_str},
            {"stage", NormalizeStageForSchema(q.stage)},
            {"probe_id", NormalizeProbeIdForSchema(q.probe_id, qid_str)},
            {"history_path", std::move(hpath)},
            {"reference_state", std::move(ref_state)},
            {"reference_state_reason", std::move(ref_reason)},
            {"calibrated_komi", q.calibrated_komi},
            {"max_visits_requested",
             (meta != nullptr) ? meta->max_visits_requested : 0U},
            {"visits", q.visits},
            {"elapsed_ms", q.elapsed_ms},
            {"queue_ms",
             (meta && meta->queue_ms.has_value()) ? nlohmann::json(*meta->queue_ms)
                                                  : nlohmann::json(nullptr)},
            {"completion_reason", norm_reason},
            {"rules_overridden", norm_reason == "rules_overridden"},
            {"cancel_dispatch_ms", std::move(cancel_ms)},
            {"stop_confirm_ms", std::move(stop_ms)},
        });
    };

    for (const QueryExportMetadata& qm : eff_query_exports) {
        emit_query(qm.diagnostic, qm.history_path, &qm);
    }
    obj["query_diagnostics"] = std::move(q_arr);

    if (report.error_detail.has_value()) {
        obj["error_detail"] = {
            {"field",
             report.error_detail->field.empty() ? std::string("error") : report.error_detail->field},
            {"reason",
             report.error_detail->reason.empty() ? std::string("error") : report.error_detail->reason},
            {"query_id",
             report.error_detail->query_id.has_value()
                 ? nlohmann::json(*report.error_detail->query_id)
                 : nlohmann::json(nullptr)},
            {"actual_rules",
             report.error_detail->actual_rules.has_value()
                 ? nlohmann::json(*report.error_detail->actual_rules)
                 : nlohmann::json(nullptr)},
        };
    } else {
        obj["error_detail"] = nullptr;
    }

    obj["solution_sgf"] = *sgf_res;
    return obj.dump();
}

Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const SolveWithExportResult& solve_result,
    std::string problem_id,
    std::string manifest_sha256) {
    if (!solve_result.has_export_context()) {
        return tl::unexpected(MakeInputHashError(
            "solve_result",
            "SolveWithExportResult does not carry a bound export context."));
    }
    return SerializeTrajectoryRecordJson(TrajectoryExportInput{
        .problem = &problem,
        .ctx = nullptr,
        .report = &solve_result.report_,
        .export_context = solve_result.export_context_,
        .problem_id = std::move(problem_id),
        .manifest_sha256 = std::move(manifest_sha256),
    });
}

Expected<std::string, ErrorDetail> SerializeTrajectoryRecordJson(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const SolveWithExportResult& solve_result,
    std::string problem_id,
    std::string manifest_sha256) {
    if (!solve_result.has_export_context()) {
        return tl::unexpected(MakeInputHashError(
            "solve_result",
            "SolveWithExportResult does not carry a bound export context."));
    }
    return SerializeTrajectoryRecordJson(TrajectoryExportInput{
        .problem = &problem,
        .ctx = &ctx,
        .report = &solve_result.report_,
        .export_context = solve_result.export_context_,
        .problem_id = std::move(problem_id),
        .manifest_sha256 = std::move(manifest_sha256),
    });
}

} // namespace tsumego::v1
