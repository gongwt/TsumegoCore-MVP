#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "framing/tsumego_framer.hpp"
#include "tsumego/v1/problem_report.hpp"
#include "tsumego/v1/solver_config.hpp"
#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

/// Ground-truth expectation metadata carried by each record in `wp4_standalone_cases.jsonl`.
struct StandaloneExpectedAnnotation {
    bool framing_supported = false;
    std::optional<FramingError> framing_error;
    std::optional<std::string> invariant;
    std::optional<std::string> check;
    std::optional<LifeStatus> expected_best_status;
    std::optional<StopReason> expected_stop_reason;
    std::vector<Coord> accepted_first_moves;
    std::string notes;
};

/// Parsed standalone framing regression case (with explicit `purpose` and `expected`).
struct StandaloneRegressionCase {
    std::size_t line_number = 0;
    std::string problem_id;
    std::string purpose;
    TsumegoProblem problem;
    StandaloneExpectedAnnotation expected;
};

struct StandaloneLoadError {
    std::size_t line_number = 0;
    std::string problem_id;
    std::string field;
    std::string message;
};

struct StandaloneAcceptanceOptions;
struct StandaloneAcceptanceReport;

/// Immutable, digest-bound regression dataset produced exclusively by the strict JSONL loaders.
class StandaloneDatasetLoadResult {
public:
    [[nodiscard]] const std::filesystem::path& dataset_path() const noexcept {
        return dataset_path_;
    }
    [[nodiscard]] const std::string& dataset_sha256() const noexcept {
        return dataset_sha256_;
    }
    [[nodiscard]] const std::vector<StandaloneRegressionCase>& cases() const noexcept {
        return cases_;
    }
    [[nodiscard]] bool is_bound() const noexcept {
        return bound_;
    }

private:
    std::filesystem::path dataset_path_;
    std::string dataset_sha256_;
    std::string raw_jsonl_bytes_;
    QueryBudgetConfig default_budget_{};
    std::vector<StandaloneRegressionCase> cases_;
    bool bound_ = false;

    friend Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
    ParseStandaloneCasesJsonlText(
        std::string_view jsonl_text,
        std::string_view source_label,
        QueryBudgetConfig default_budget);

    friend Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
    LoadStandaloneCasesJsonl(
        const std::filesystem::path& path,
        QueryBudgetConfig default_budget);

    friend StandaloneAcceptanceReport RunStandaloneFramingAcceptance(
        const StandaloneDatasetLoadResult& dataset,
        const StandaloneAcceptanceOptions& options);
};

struct StandaloneAcceptanceOptions {
    FramingConfig framing_config{};
    std::optional<std::size_t> expected_positive_count;
    std::optional<std::string> expected_file_sha256;
    std::optional<std::filesystem::path> sha256sums_path;
    bool verify_color_swap_symmetry = false;
    bool require_frozen_digest = false;
};

struct StandaloneCaseFailure {
    std::string problem_id;
    std::string purpose;
    bool expected_framing_supported = false;
    std::optional<ProbeVariant> failing_probe;
    std::string failing_stage;
    std::optional<FramingError> expected_framing_error;
    std::optional<FramingError> actual_framing_error;
    std::optional<Coord> offending_coord;
    std::string error_reason;
};

struct StandaloneCoverageStats {
    std::size_t corner_positives = 0;
    std::size_t edge_positives = 0;
    std::size_t center_positives = 0;
    std::size_t game_history_positives = 0;
    // Indexed by static_cast<uint8_t>(FramingError) - 1 (0..4 for the 5 FramingError values).
    std::array<std::size_t, 5> passed_negatives_by_error{};
};

struct StandaloneAcceptanceReport {
    std::filesystem::path dataset_path;
    std::string dataset_sha256;
    bool overall_passed = false;
    std::vector<std::string> integrity_errors;
    std::size_t total_cases = 0;
    std::size_t positive_cases = 0;
    std::size_t passed_positives = 0;
    std::size_t failed_positives = 0;
    std::size_t negative_cases = 0;
    std::size_t passed_negatives = 0;
    std::size_t failed_negatives = 0;
    StandaloneCoverageStats coverage;
    std::vector<StandaloneCaseFailure> failures;
};

/// Parses a `wp4_standalone_cases.jsonl`-format UTF-8 string strictly (no BOM, no blank lines,
/// schema-exact allowed keys, `purpose` + `expected` required on every line, flat 19x19 SGF,
/// conditional `history_origin` / `objective_mode` rules, and frozen budget bounds).
[[nodiscard]] Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
ParseStandaloneCasesJsonlText(
    std::string_view jsonl_text,
    std::string_view source_label = "<memory>",
    QueryBudgetConfig default_budget = SolverConfig{}.default_budget);

/// Loads and strictly validates a standalone regression JSONL dataset file, computing its SHA-256.
[[nodiscard]] Expected<StandaloneDatasetLoadResult, StandaloneLoadError>
LoadStandaloneCasesJsonl(
    const std::filesystem::path& path,
    QueryBudgetConfig default_budget = SolverConfig{}.default_budget);

/// Verifies `actual_sha256` against a `shasum -a 256` `SHA256SUMS` file (matching full path or basename).
[[nodiscard]] Expected<void, StandaloneLoadError> VerifyFileAgainstSha256Sums(
    const std::filesystem::path& file_path,
    std::string_view actual_sha256,
    const std::filesystem::path& sha256sums_path);

/// Runs F2 bilateral color-swap komi negation check (`kStrict`, `kLenient`, `kEqual`) on a problem.
[[nodiscard]] Expected<void, StandaloneCaseFailure> VerifyColorSwapKomiSymmetry(
    const StandaloneRegressionCase& reg_case,
    const FramingConfig& config);

/// Runs T2.3 four-step ko-bank verification + T2.4 three framing invariants + negative
/// expectation checks across ALL cases in `dataset` without skipping failed positives.
[[nodiscard]] StandaloneAcceptanceReport RunStandaloneFramingAcceptance(
    const StandaloneDatasetLoadResult& dataset,
    const StandaloneAcceptanceOptions& options = {});

/// Convenience helper: loads `path`, runs `RunStandaloneFramingAcceptance`, or returns a load error.
[[nodiscard]] Expected<StandaloneAcceptanceReport, StandaloneLoadError>
RunStandaloneFramingAcceptanceFromFile(
    const std::filesystem::path& path,
    const StandaloneAcceptanceOptions& options = {},
    QueryBudgetConfig default_budget = SolverConfig{}.default_budget);

/// Formats a structured UTF-8 JSON diagnostic report (without trailing newline).
[[nodiscard]] std::string FormatStandaloneAcceptanceReportJson(
    const StandaloneAcceptanceReport& report);

/// Formats a concise multi-line human-readable summary for CLI / test diagnostics.
[[nodiscard]] std::string FormatStandaloneAcceptanceSummary(
    const StandaloneAcceptanceReport& report);

} // namespace tsumego::v1
