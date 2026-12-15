#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <CLI/CLI.hpp>

#include "framing/standalone_acceptance.hpp"
#include "framing/tsumego_framer.hpp"
#include "tsumego/v1/solver_config.hpp"

namespace {

std::optional<std::string> CheckReportPathProtected(
    const std::filesystem::path& report_path,
    const std::vector<std::pair<std::string_view, std::filesystem::path>>& protected_inputs) {
    std::error_code ec;
    if (std::filesystem::is_directory(report_path, ec)) {
        return "--report path points to a directory: " + report_path.string();
    }

    std::error_code sym_ec;
    const bool report_is_symlink = std::filesystem::is_symlink(report_path, sym_ec);
    std::filesystem::path resolved_report;
    if (report_is_symlink) {
        std::error_code target_ec;
        resolved_report = std::filesystem::read_symlink(report_path, target_ec);
        if (!target_ec && resolved_report.is_relative() && report_path.has_parent_path()) {
            resolved_report = report_path.parent_path() / resolved_report;
        }
    }
    std::error_code rc_ec;
    const std::filesystem::path canon_report = std::filesystem::weakly_canonical(report_path, rc_ec);

    for (const auto& [flag_name, prot_path] : protected_inputs) {
        if (prot_path.empty()) {
            continue;
        }
        std::error_code eq_ec;
        if (std::filesystem::equivalent(report_path, prot_path, eq_ec) && !eq_ec) {
            return std::string("--report resolves to the same file as ") + std::string(flag_name) +
                   " (" + prot_path.string() + "); refusing to overwrite input.";
        }
        std::error_code pc_ec;
        const std::filesystem::path canon_prot = std::filesystem::weakly_canonical(prot_path, pc_ec);
        if (!rc_ec && !pc_ec && canon_report == canon_prot) {
            return std::string("--report resolves to the same canonical path as ") +
                   std::string(flag_name) + " (" + prot_path.string() + "); refusing to overwrite input.";
        }
        if (report_is_symlink && !resolved_report.empty()) {
            std::error_code req_ec;
            if (std::filesystem::equivalent(resolved_report, prot_path, req_ec) && !req_ec) {
                return std::string("--report symlink targets ") + std::string(flag_name) +
                       " (" + prot_path.string() + "); refusing to overwrite input.";
            }
            std::error_code rwc_ec;
            const std::filesystem::path canon_target =
                std::filesystem::weakly_canonical(resolved_report, rwc_ec);
            if (!rwc_ec && !pc_ec && canon_target == canon_prot) {
                return std::string("--report symlink targets ") + std::string(flag_name) +
                       " (" + prot_path.string() + "); refusing to overwrite input.";
            }
        }
    }
    return std::nullopt;
}

int WriteTextFileLf(const std::filesystem::path& path, const std::string& content) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        std::cerr << "error: cannot open output file for writing: " << path << "\n";
        return 2;
    }
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.put('\n');
    if (!ofs.good()) {
        std::cerr << "error: failed writing output file: " << path << "\n";
        return 2;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    CLI::App app{"Standalone T2.3 / T2.4 framing batch acceptance runner"};

    std::string input_path;
    std::string manifest_path;
    std::string expected_sha256;
    std::string sha256sums_path;
    std::string report_path;
    std::optional<std::size_t> expected_positives;
    bool verify_color_swap = false;
    bool require_frozen_digest = false;

    app.add_option("--input", input_path, "Path to regression JSONL dataset (e.g. wp4_standalone_cases.jsonl)")
        ->required();
    app.add_option("--manifest", manifest_path, "Optional engine manifest JSON providing FramingConfig");
    app.add_option("--expected-positives", expected_positives, "Require exact number of framing_supported=true cases");
    app.add_option("--expected-sha256", expected_sha256, "Expected 64-hex SHA-256 of the input JSONL");
    app.add_option("--sha256sums", sha256sums_path, "Optional SHA256SUMS file to verify input JSONL digest");
    app.add_option("--report", report_path, "Optional path to write structured JSON diagnostic report");
    app.add_flag("--verify-color-swap", verify_color_swap, "Also verify B<->W komi symmetry on every positive case");
    app.add_flag("--require-frozen-digest", require_frozen_digest, "Require --expected-sha256 or --sha256sums");

    try {
        app.parse(argc, argv);
    } catch (const CLI::ParseError& e) {
        const int code = app.exit(e);
        return (code == 0) ? 0 : 2;
    }

    if (!report_path.empty()) {
        std::vector<std::pair<std::string_view, std::filesystem::path>> protected_inputs = {
            {"--input", std::filesystem::path(input_path)},
        };
        if (!manifest_path.empty()) {
            protected_inputs.emplace_back("--manifest", std::filesystem::path(manifest_path));
        }
        if (!sha256sums_path.empty()) {
            protected_inputs.emplace_back("--sha256sums", std::filesystem::path(sha256sums_path));
        }
        if (const auto err = CheckReportPathProtected(std::filesystem::path(report_path), protected_inputs)) {
            std::cerr << "error: " << *err << "\n";
            return 2;
        }
    }

    tsumego::v1::StandaloneAcceptanceOptions options;
    options.framing_config = tsumego::v1::MakeFramingConfig(tsumego::v1::SolverConfig{});
    options.expected_positive_count = expected_positives;
    if (!expected_sha256.empty()) {
        options.expected_file_sha256 = expected_sha256;
    }
    if (!sha256sums_path.empty()) {
        options.sha256sums_path = std::filesystem::path(sha256sums_path);
    }
    options.verify_color_swap_symmetry = verify_color_swap;
    options.require_frozen_digest = require_frozen_digest;

    if (!manifest_path.empty()) {
        const auto cfg_res = tsumego::v1::LoadFramingConfigFromManifestFile(
            manifest_path, tsumego::v1::SolverConfig{});
        if (!cfg_res) {
            std::cerr << "error: failed to load manifest FramingConfig: "
                      << cfg_res.error().message << "\n";
            return 2;
        }
        options.framing_config = *cfg_res;
    }

    if (!std::filesystem::exists(input_path)) {
        std::cerr << "error: input dataset does not exist: " << input_path << "\n";
        return 2;
    }

    const auto report_res = tsumego::v1::RunStandaloneFramingAcceptanceFromFile(input_path, options);
    if (!report_res) {
        std::cerr << "error: dataset validation failed (line " << report_res.error().line_number
                  << ", field " << report_res.error().field << "): "
                  << report_res.error().message << "\n";
        return (report_res.error().field == "file" && report_res.error().line_number == 0U &&
                report_res.error().message.rfind("Could not open", 0) == 0U)
                   ? 2
                   : 1;
    }

    const tsumego::v1::StandaloneAcceptanceReport& report = *report_res;
    if (!report_path.empty()) {
        const int wcode = WriteTextFileLf(
            report_path, tsumego::v1::FormatStandaloneAcceptanceReportJson(report));
        if (wcode != 0) {
            return wcode;
        }
    }

    std::cout << tsumego::v1::FormatStandaloneAcceptanceSummary(report) << "\n";
    return report.overall_passed ? 0 : 1;
}
