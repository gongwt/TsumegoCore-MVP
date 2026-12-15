#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/board_history.hpp"
#include "common/board_state.hpp"
#include "framing/ko_threat_bank.hpp"
#include "framing/sente_dame.hpp"
#include "topology/benson.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

inline constexpr uint32_t kDefaultMaxRoiArea = 64U;
inline constexpr double kDefaultKomiAlpha = 0.55;
inline constexpr double kKomiClampAbs = 400.0;
inline constexpr uint32_t kFixedAllowUntilDepth = 1000000000U;
inline constexpr std::string_view kDefaultKoThreatTemplateSetVersion = "v2-compact";

[[nodiscard]] inline constexpr bool IsSupportedKoThreatTemplateSetVersion(
    std::string_view version) noexcept {
    return version == kDefaultKoThreatTemplateSetVersion;
}

/// Framing configuration decoupled from engine transport; extends `SolverConfig`
/// with manifest-frozen `max_roi_area` and `komi_alpha`.
struct FramingConfig {
    uint32_t max_roi_area = kDefaultMaxRoiArea;
    double komi_alpha = kDefaultKomiAlpha;
    double ko_swing_alpha = 2.0;
    uint8_t closed_roi_margin = 2U;
    uint8_t semi_open_roi_margin_min = 3U;
    uint8_t semi_open_roi_margin_max = 4U;
    bool sente_dame_enabled = true;
    uint32_t allow_until_depth = kFixedAllowUntilDepth;
    double komi_clamp_abs = kKomiClampAbs;
    std::string ko_threat_template_set_version = std::string(kDefaultKoThreatTemplateSetVersion);
};

struct FramingConfigError {
    std::string message;
};

[[nodiscard]] FramingConfig MakeFramingConfig(
    const SolverConfig& solver_cfg,
    uint32_t max_roi_area = kDefaultMaxRoiArea,
    double komi_alpha = kDefaultKomiAlpha);

[[nodiscard]] Expected<void, FramingConfigError> ValidateFramingConfig(
    const FramingConfig& config);

[[nodiscard]] Expected<FramingConfig, FramingConfigError> LoadFramingConfigFromManifestJson(
    std::string_view json_text,
    const SolverConfig& fallback = SolverConfig{});

[[nodiscard]] Expected<FramingConfig, FramingConfigError> LoadFramingConfigFromManifestFile(
    const std::filesystem::path& manifest_path,
    const SolverConfig& fallback = SolverConfig{});

enum class DirectionBoundaryKind : uint8_t {
    kBoardEdge = 0,
    kClosed    = 1,
    kSemiOpen  = 2
};

struct DynamicRoiResult {
    BitMask361 roi_mask;
    uint32_t roi_area = 0;
    uint8_t min_row = 0;
    uint8_t max_row = 0;
    uint8_t min_col = 0;
    uint8_t max_col = 0;
    DirectionBoundaryKind up = DirectionBoundaryKind::kClosed;
    DirectionBoundaryKind down = DirectionBoundaryKind::kClosed;
    DirectionBoundaryKind left = DirectionBoundaryKind::kClosed;
    DirectionBoundaryKind right = DirectionBoundaryKind::kClosed;
    uint8_t margin_up = 0;
    uint8_t margin_down = 0;
    uint8_t margin_left = 0;
    uint8_t margin_right = 0;
    BitMask361 core_stones;
    BitMask361 active_target_stones;
};

struct KomiCalibrationInput {
    int32_t non_roi_black_points = 0;
    int32_t non_roi_white_points = 0;
    uint32_t roi_area = 0;
    uint32_t defender_stones_in_roi = 0;
    uint32_t empty_points_in_roi = 0;
    Color defender_color = Color::kBlack;
    double komi_alpha = kDefaultKomiAlpha;
    double sente_dame_delta = 0.0;
    double komi_clamp_abs = kKomiClampAbs;
};

struct KomiCalibrationResult {
    int32_t non_roi_black_points = 0;
    int32_t non_roi_white_points = 0;
    double estimated_alive_points = 0.0;
    double target_delta = 0.0;
    double sente_dame_delta = 0.0;
    double raw_komi = 0.0;
    double rounded_komi = 0.0;
    double clamped_komi = 0.0;
    bool komi_clamped = false;
    bool probe_qualitative_enabled = true;
    std::string disabled_reason;
};

struct ProbeAllowMoves {
    BitMask361 black_coords;
    BitMask361 white_coords;
    bool allow_pass_black = true;
    bool allow_pass_white = true;
    uint32_t allow_until_depth = kFixedAllowUntilDepth;
};

struct FramedProbe {
    ProbeVariant variant = ProbeVariant::kStrict;
    std::string probe_id; // "strict" / "lenient" / "equal"
    BoardState framed_board;
    std::optional<BoardState> framed_history_base_board;
    std::vector<ColoredMove> pre_moves;
    BitMask361 iron_wall_footprint;
    BitMask361 iron_wall_black_stones;
    BitMask361 iron_wall_white_stones;
    BitMask361 background_anchor_footprint;
    BitMask361 background_anchor_black_stones;
    BitMask361 background_anchor_white_stones;
    KoThreatProbeBank ko_bank;
    ProbeAllowMoves allow_moves;
    KomiCalibrationResult komi;
    bool sente_dame_enabled = false;
    bool invariants_verified = false;
};

struct FramedProbeSet {
    DynamicRoiResult roi;
    Color defender_color = Color::kBlack;
    Color attacker_color = Color::kWhite;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    FramingConfig effective_config;
    std::array<FramedProbe, 3> probes; // kStrict, kLenient, kEqual

    [[nodiscard]] const FramedProbe& probe(ProbeVariant variant) const noexcept {
        return probes[static_cast<std::size_t>(variant)];
    }
};

struct FramingFailure {
    FramingError error = FramingError::kFrameInvariantFailed;
    StopReason stop_reason = StopReason::kFramingUnsupported;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    std::optional<ProbeVariant> failing_probe;
    std::optional<Coord> offending_coord;
    std::string detail;
};

/// Calibrates the probe komi under `chinese-ogs` from verified non-ROI area totals and ROI geometry,
/// applying 0.5-point rounding, `[-komi_clamp_abs, +komi_clamp_abs]` clamping, and baseline-shift disablement.
[[nodiscard]] Expected<KomiCalibrationResult, FramingError> CalibrateProbeKomi(
    const KomiCalibrationInput& input);

/// Computes the dynamic ROI box around `target` on the unframed `topology`, checking directional
/// boundary status (`kBoardEdge`, `kClosed`, `kSemiOpen`) and cross-boundary escape / ladder risks.
[[nodiscard]] Expected<DynamicRoiResult, FramingFailure> ComputeDynamicRoi(
    const BoardTopology& topology,
    const ResolvedTarget& target,
    const FramingConfig& config);

/// Independently verifies all three framing invariants on a single framed probe:
/// 1) Artificial iron wall and background anchor groups are 100% Benson pass-alive;
/// 2) Original active stone chains, liberties, adjacencies, ROI stone layout, and ko bank remain intact;
/// 3) Under `kGameHistory`, replaying `framed_history_base_board + pre_moves` matches unframed root legality.
[[nodiscard]] Expected<void, FramingFailure> VerifyFramedProbeInvariants(
    const FramedProbe& probe,
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const BitMask361& roi_mask,
    const FramingConfig& config);

/// Constructs the adaptive Benson-alive iron wall, 3-state verified ko threat probes (`kStrict`,
/// `kLenient`, `kEqual`), optional neutral sente dame, bilateral `allowMoves`, and calibrated komi.
[[nodiscard]] Expected<FramedProbeSet, FramingFailure> FrameTsumegoProblem(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramingConfig& config);

/// Builds a `StopReason::kFramingUnsupported` `SolveReport` preserving `ctx.history.history_assumption`
/// without marking all candidates evaluated or root optimality confirmed.
[[nodiscard]] SolveReport BuildFramingUnsupportedReport(
    const TsumegoProblem& problem,
    const ResolvedProblemContext& ctx,
    const FramingFailure& failure);

} // namespace tsumego::v1
