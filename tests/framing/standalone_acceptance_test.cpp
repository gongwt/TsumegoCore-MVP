#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#else
#include <boost/asio/io_context.hpp>
#include <boost/process/v2/process.hpp>
#endif

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "common/board_history.hpp"
#include "common/sgf_codec.hpp"
#include "common/zobrist.hpp"
#include "framing/standalone_acceptance.hpp"
#include "framing/tsumego_framer.hpp"
#include "topology/topology_analyzer.hpp"
#include "tsumego/v1/solver_config.hpp"

namespace {

using namespace tsumego::v1;

std::filesystem::path MiniFixturePath() {
    return std::filesystem::path(TSUMEGO_SOURCE_DIR) / "tests" / "fixtures" / "wp4_standalone_mini.jsonl";
}

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view prefix) {
        const auto base = std::filesystem::temp_directory_path();
        for (int attempt = 0; attempt < 100; ++attempt) {
            const auto candidate =
                base / (std::string(prefix) + "_" + std::to_string(attempt) + "_" + std::to_string(std::rand()));
            std::error_code ec;
            if (std::filesystem::create_directories(candidate, ec)) {
                path = candidate;
                return;
            }
        }
        path = base / std::string(prefix);
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
};

void WriteBinaryFile(const std::filesystem::path& path, std::string_view content) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(ofs.is_open()) << path;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ASSERT_TRUE(ofs.good()) << path;
}

std::string ReadTextFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    EXPECT_TRUE(ifs.is_open()) << path;
    return std::string(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
}

int RunExecutableCaptureExitCode(
    const std::filesystem::path& exe,
    const std::vector<std::string>& args) {
#ifndef _WIN32
    const pid_t pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        std::vector<std::string> owned;
        owned.reserve(args.size() + 1U);
        owned.push_back(exe.string());
        for (const std::string& a : args) {
            owned.push_back(a);
        }
        std::vector<char*> argv;
        argv.reserve(owned.size() + 1U);
        for (std::string& s : owned) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);
        // Silence stdout/stderr during negative CLI tests so CTest output stays clean.
        FILE* dev_null = std::fopen("/dev/null", "w");
        if (dev_null != nullptr) {
            dup2(fileno(dev_null), STDOUT_FILENO);
            dup2(fileno(dev_null), STDERR_FILENO);
            std::fclose(dev_null);
        }
        execv(exe.c_str(), argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
#else
    boost::asio::io_context io;
    boost::process::v2::process child(io, boost::process::v2::filesystem::path(exe.native()), args);
    return child.wait();
#endif
}

TEST(StandaloneAcceptanceTest, FixedMiniDatasetPassesFullT23AndT24AcceptanceWithCoverageAndSymmetry) {
    static_assert(std::is_const_v<std::remove_reference_t<
        decltype(std::declval<const StandaloneDatasetLoadResult&>().cases())>>);

    const auto loaded = LoadStandaloneCasesJsonl(MiniFixturePath());
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    EXPECT_TRUE(loaded->is_bound());
    ASSERT_EQ(loaded->cases().size(), 11U);
    EXPECT_EQ(loaded->dataset_sha256().size(), 64U);

    StandaloneAcceptanceOptions options;
    options.framing_config = MakeFramingConfig(SolverConfig{});
    options.expected_positive_count = 6U;
    options.expected_file_sha256 = loaded->dataset_sha256();
    options.verify_color_swap_symmetry = true;

    const StandaloneAcceptanceReport rep = RunStandaloneFramingAcceptance(*loaded, options);
    EXPECT_TRUE(rep.overall_passed) << FormatStandaloneAcceptanceSummary(rep);
    EXPECT_TRUE(rep.integrity_errors.empty());
    EXPECT_EQ(rep.total_cases, 11U);
    EXPECT_EQ(rep.positive_cases, 6U);
    EXPECT_EQ(rep.passed_positives, 6U);
    EXPECT_EQ(rep.failed_positives, 0U);
    EXPECT_EQ(rep.negative_cases, 5U);
    EXPECT_EQ(rep.passed_negatives, 5U);
    EXPECT_EQ(rep.failed_negatives, 0U);
    EXPECT_TRUE(rep.failures.empty());

    EXPECT_GE(rep.coverage.corner_positives, 2U);
    EXPECT_GE(rep.coverage.edge_positives, 1U);
    EXPECT_GE(rep.coverage.center_positives, 1U);
    EXPECT_GE(rep.coverage.game_history_positives, 1U);

    // Check negative coverage slots for each triggered FramingError in mini fixture.
    EXPECT_EQ(rep.coverage.passed_negatives_by_error[static_cast<std::size_t>(FramingError::kRoiTooLarge) - 1U], 1U);
    EXPECT_EQ(rep.coverage.passed_negatives_by_error[static_cast<std::size_t>(FramingError::kOpenLadderEscapeRisk) - 1U], 1U);
    EXPECT_EQ(rep.coverage.passed_negatives_by_error[static_cast<std::size_t>(FramingError::kKoBankInfeasible) - 1U], 1U);
    EXPECT_EQ(rep.coverage.passed_negatives_by_error[static_cast<std::size_t>(FramingError::kFrameInvariantFailed) - 1U], 1U);

    const std::string json_str = FormatStandaloneAcceptanceReportJson(rep);
    const auto rep_json = nlohmann::json::parse(json_str);
    EXPECT_TRUE(rep_json.at("overall_passed").get<bool>());
    EXPECT_EQ(rep_json.at("passed_positives").get<std::size_t>(), 6U);
    EXPECT_EQ(rep_json.at("passed_negatives").get<std::size_t>(), 5U);

    // Mid-edge (ja) and interior (dd) positives under sente_dame_enabled=false override
    const std::string non_corner_jsonl =
        R"JSON({"problem_id":"mid_edge_ja","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ja]AW[ha][hb][ib][jb][kb][ka])","history_origin":"kSetupPosition","target_coord":"ja","polarity":"kLive","purpose":"mid-edge positive under sente_dame=false","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"interior_dd","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[cd][dc][ed][ce][ee][df])","history_origin":"kSetupPosition","target_coord":"dd","polarity":"kLive","purpose":"interior positive under sente_dame=false","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n";
    const auto non_corner_ds = ParseStandaloneCasesJsonlText(non_corner_jsonl, "non_corner.jsonl");
    ASSERT_TRUE(non_corner_ds.has_value()) << non_corner_ds.error().message;
    StandaloneAcceptanceOptions no_dame_opts;
    no_dame_opts.framing_config = MakeFramingConfig(SolverConfig{});
    no_dame_opts.framing_config.sente_dame_enabled = false;
    no_dame_opts.expected_positive_count = 2U;
    const StandaloneAcceptanceReport non_corner_rep =
        RunStandaloneFramingAcceptance(*non_corner_ds, no_dame_opts);
    EXPECT_TRUE(non_corner_rep.overall_passed) << FormatStandaloneAcceptanceSummary(non_corner_rep);
    EXPECT_EQ(non_corner_rep.coverage.edge_positives, 1U);
    EXPECT_EQ(non_corner_rep.coverage.center_positives, 1U);

    // A2.1 regression: corner (ba), mid-edge (ja), box interior/center (dd, jj), and original
    // diamond interior/center (dd, jj) ALL pass under default frozen FramingConfig + color swap.
    const std::string a21_all_locations_jsonl =
        R"JSON({"problem_id":"a21_corner_ba","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"corner positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"a21_mid_edge_ja","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ja]AW[ha][hb][ib][jb][kb][ka])","history_origin":"kSetupPosition","target_coord":"ja","polarity":"kLive","purpose":"mid-edge positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"a21_interior_dd","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[bb][cb][db][eb][fb][bf][cf][df][ef][ff][bc][bd][be][fc][fd][fe])","history_origin":"kSetupPosition","target_coord":"dd","polarity":"kLive","purpose":"box interior positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"a21_center_jj","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[jj]AW[hh][ih][jh][kh][lh][hl][il][jl][kl][ll][hi][hj][hk][li][lj][lk])","history_origin":"kSetupPosition","target_coord":"jj","polarity":"kLive","purpose":"box center positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"original_dd","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[dd]AW[cd][dc][ed][ce][ee][df])","history_origin":"kSetupPosition","target_coord":"dd","polarity":"kLive","purpose":"diamond interior positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"original_jj","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[jj]AW[ij][ji][kj][ik][kk][jl])","history_origin":"kSetupPosition","target_coord":"jj","polarity":"kLive","purpose":"diamond center positive under default sente_dame=true","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n";
    const auto a21_ds = ParseStandaloneCasesJsonlText(a21_all_locations_jsonl, "a21_locations.jsonl");
    ASSERT_TRUE(a21_ds.has_value()) << a21_ds.error().message;
    StandaloneAcceptanceOptions a21_opts;
    a21_opts.framing_config = MakeFramingConfig(SolverConfig{});
    a21_opts.expected_positive_count = 6U;
    a21_opts.verify_color_swap_symmetry = true;
    const StandaloneAcceptanceReport a21_rep = RunStandaloneFramingAcceptance(*a21_ds, a21_opts);
    EXPECT_TRUE(a21_rep.overall_passed) << FormatStandaloneAcceptanceSummary(a21_rep);
    EXPECT_EQ(a21_rep.passed_positives, 6U);
    EXPECT_EQ(a21_rep.coverage.corner_positives, 1U);
    EXPECT_EQ(a21_rep.coverage.edge_positives, 1U);
    EXPECT_GE(a21_rep.coverage.center_positives, 4U);
    // P1-1 positive controls: kGameHistory with explicit empty Black-to-play base vs omitted base
    const std::string empty_hist_pos =
        R"JSON({"problem_id":"empty_hist_explicit","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kGameHistory","history_base_board":"(;FF[4]GM[1]SZ[19]PL[B])","pre_moves":[["B","ba"],["W","ca"],["B","ab"],["W","cb"],["B","bb"],["W","ac"],["B","pass"],["W","bc"],["B","pass"],["W","cc"]],"target_coord":"ba","polarity":"kLive","purpose":"explicit empty history_base_board","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"empty_hist_omitted","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kGameHistory","pre_moves":[["B","ba"],["W","ca"],["B","ab"],["W","cb"],["B","bb"],["W","ac"],["B","pass"],["W","bc"],["B","pass"],["W","cc"]],"target_coord":"ba","polarity":"kLive","purpose":"omitted history_base_board defaults to empty Black-to-play","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n";
    const auto empty_hist_ds = ParseStandaloneCasesJsonlText(empty_hist_pos, "empty_hist.jsonl");
    ASSERT_TRUE(empty_hist_ds.has_value()) << empty_hist_ds.error().message;
    StandaloneAcceptanceOptions hist_opts;
    hist_opts.framing_config = MakeFramingConfig(SolverConfig{});
    hist_opts.expected_positive_count = 2U;
    const StandaloneAcceptanceReport empty_hist_rep =
        RunStandaloneFramingAcceptance(*empty_hist_ds, hist_opts);
    EXPECT_TRUE(empty_hist_rep.overall_passed) << FormatStandaloneAcceptanceSummary(empty_hist_rep);
    EXPECT_EQ(empty_hist_rep.passed_positives, 2U);
    EXPECT_EQ(empty_hist_rep.coverage.game_history_positives, 2U);
}

TEST(StandaloneAcceptanceTest, IntegrityGatesForbidSkippingFailedPositivesCountDriftOrHashTampering) {
    // P1-2: Unbound dataset object is refused cleanly.
    {
        StandaloneDatasetLoadResult unbound;
        EXPECT_FALSE(unbound.is_bound());
        const StandaloneAcceptanceReport rep_unbound = RunStandaloneFramingAcceptance(unbound);
        EXPECT_FALSE(rep_unbound.overall_passed);
        EXPECT_FALSE(rep_unbound.integrity_errors.empty());
    }

    // Pair 1 positive + 1 mislabeled open-ladder positive: must never skip or drop the failing positive.
    const std::string text =
        R"JSON({"problem_id":"good_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"valid positive","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n"
        R"JSON({"problem_id":"mislabeled_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[hh]AW[hg][gh])","history_origin":"kSetupPosition","target_coord":"hh","polarity":"kLive","purpose":"mislabeled open ladder","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n";

    const auto parsed = ParseStandaloneCasesJsonlText(text, "in_memory.jsonl");
    ASSERT_TRUE(parsed.has_value()) << parsed.error().message;

    StandaloneAcceptanceOptions opts;
    opts.framing_config = MakeFramingConfig(SolverConfig{});
    opts.expected_positive_count = 2U;
    const StandaloneAcceptanceReport rep_fail_pos = RunStandaloneFramingAcceptance(*parsed, opts);
    EXPECT_FALSE(rep_fail_pos.overall_passed);
    EXPECT_EQ(rep_fail_pos.positive_cases, 2U);
    EXPECT_EQ(rep_fail_pos.passed_positives, 1U);
    EXPECT_EQ(rep_fail_pos.failed_positives, 1U);
    ASSERT_EQ(rep_fail_pos.failures.size(), 1U);
    EXPECT_EQ(rep_fail_pos.failures[0].problem_id, "mislabeled_pos");
    EXPECT_EQ(rep_fail_pos.failures[0].failing_stage, "frame_construction");
    ASSERT_TRUE(rep_fail_pos.failures[0].actual_framing_error.has_value());
    EXPECT_EQ(*rep_fail_pos.failures[0].actual_framing_error, FramingError::kOpenLadderEscapeRisk);

    // Count drift gate & SHA256SUMS / expected_file_sha256 gates (fast 1-record fixture)
    const std::string single_pos_text =
        R"JSON({"problem_id":"fast_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"fast positive for integrity gates","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n";
    const auto fast_loaded = ParseStandaloneCasesJsonlText(single_pos_text, "fast_pos.jsonl");
    ASSERT_TRUE(fast_loaded.has_value());

    StandaloneAcceptanceOptions count_opts;
    count_opts.framing_config = MakeFramingConfig(SolverConfig{});
    count_opts.expected_positive_count = 2U;
    const StandaloneAcceptanceReport rep_count_drift = RunStandaloneFramingAcceptance(*fast_loaded, count_opts);
    EXPECT_FALSE(rep_count_drift.overall_passed);
    EXPECT_FALSE(rep_count_drift.integrity_errors.empty());

    // SHA256SUMS + expected_file_sha256 gates
    ScopedTempDir tmp("tsumego_sa_hash");
    const auto copy_jsonl = tmp.path / "fast_pos.jsonl";
    const auto sums_file = tmp.path / "SHA256SUMS";
    WriteBinaryFile(copy_jsonl, single_pos_text);
    WriteBinaryFile(sums_file, fast_loaded->dataset_sha256() + "  fast_pos.jsonl\n");

    const auto reloaded = LoadStandaloneCasesJsonl(copy_jsonl);
    ASSERT_TRUE(reloaded.has_value());

    // P1-2: require_frozen_digest rejects calls lacking both expected_file_sha256 and sha256sums_path.
    {
        StandaloneAcceptanceOptions missing_digest_opts;
        missing_digest_opts.framing_config = MakeFramingConfig(SolverConfig{});
        missing_digest_opts.require_frozen_digest = true;
        const StandaloneAcceptanceReport rep_no_digest =
            RunStandaloneFramingAcceptance(*reloaded, missing_digest_opts);
        EXPECT_FALSE(rep_no_digest.overall_passed);
        EXPECT_FALSE(rep_no_digest.integrity_errors.empty());
    }

    StandaloneAcceptanceOptions good_hash_opts;
    good_hash_opts.framing_config = MakeFramingConfig(SolverConfig{});
    good_hash_opts.expected_positive_count = 1U;
    good_hash_opts.sha256sums_path = sums_file;
    good_hash_opts.expected_file_sha256 = reloaded->dataset_sha256();
    good_hash_opts.require_frozen_digest = true;
    const StandaloneAcceptanceReport rep_hash_ok = RunStandaloneFramingAcceptance(*reloaded, good_hash_opts);
    EXPECT_TRUE(rep_hash_ok.overall_passed) << FormatStandaloneAcceptanceSummary(rep_hash_ok);

    // Tamper SHA256SUMS digest -> rejected
    std::string bad_digest = reloaded->dataset_sha256();
    bad_digest[0] = (bad_digest[0] == 'a') ? 'b' : 'a';
    WriteBinaryFile(sums_file, bad_digest + "  fast_pos.jsonl\n");
    const StandaloneAcceptanceReport rep_hash_bad = RunStandaloneFramingAcceptance(*reloaded, good_hash_opts);
    EXPECT_FALSE(rep_hash_bad.overall_passed);
    EXPECT_FALSE(rep_hash_bad.integrity_errors.empty());

    // Ambiguous duplicate basename entries in SHA256SUMS -> rejected
    WriteBinaryFile(
        sums_file,
        reloaded->dataset_sha256() + "  dir_a/fast_pos.jsonl\n" +
        bad_digest + "  dir_b/fast_pos.jsonl\n");
    const StandaloneAcceptanceReport rep_hash_ambig = RunStandaloneFramingAcceptance(*reloaded, good_hash_opts);
    EXPECT_FALSE(rep_hash_ambig.overall_passed);
    EXPECT_FALSE(rep_hash_ambig.integrity_errors.empty());

    // Direct SHA256 mismatch -> rejected
    good_hash_opts.sha256sums_path.reset();
    good_hash_opts.expected_file_sha256 = bad_digest;
    const StandaloneAcceptanceReport rep_direct_sha_bad = RunStandaloneFramingAcceptance(*reloaded, good_hash_opts);
    EXPECT_FALSE(rep_direct_sha_bad.overall_passed);
    EXPECT_FALSE(rep_direct_sha_bad.integrity_errors.empty());

    // P1-2: Mutating in-memory cases even via const_cast cannot bypass digest-bound raw byte acceptance.
    {
        const auto failing_file = tmp.path / "mislabeled_neg.jsonl";
        const auto failing_sums = tmp.path / "FAIL_SHA256SUMS";
        WriteBinaryFile(
            failing_file,
            R"JSON({"problem_id":"mislabeled_neg","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[hh]AW[hg][gh])","history_origin":"kSetupPosition","target_coord":"hh","polarity":"kLive","purpose":"wrong expected","expected":{"framing_supported":false,"framing_error":"kRoiTooLarge","expected_stop_reason":"kFramingUnsupported"}})JSON"
            "\n");
        auto failing_loaded = LoadStandaloneCasesJsonl(failing_file);
        ASSERT_TRUE(failing_loaded.has_value());
        WriteBinaryFile(failing_sums, failing_loaded->dataset_sha256() + "  mislabeled_neg.jsonl\n");

        auto& mutable_cases = const_cast<std::vector<StandaloneRegressionCase>&>(failing_loaded->cases());
        mutable_cases[0].expected.framing_error = FramingError::kOpenLadderEscapeRisk;

        StandaloneAcceptanceOptions frozen_opts;
        frozen_opts.framing_config = MakeFramingConfig(SolverConfig{});
        frozen_opts.expected_file_sha256 = failing_loaded->dataset_sha256();
        frozen_opts.sha256sums_path = failing_sums;
        frozen_opts.require_frozen_digest = true;
        const StandaloneAcceptanceReport rep_forged =
            RunStandaloneFramingAcceptance(*failing_loaded, frozen_opts);
        EXPECT_FALSE(rep_forged.overall_passed);
        EXPECT_EQ(rep_forged.failed_negatives, 1U);
    }
}

TEST(StandaloneAcceptanceTest, NegativeMismatchAndHistoryConflictInvariantDiagnostics) {
    // 1. Wrong expected FramingError on open ladder fails cleanly with expected vs actual diagnostics.
    const std::string mismatch_jsonl =
        R"JSON({"problem_id":"wrong_err_neg","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[hh]AW[hg][gh])","history_origin":"kSetupPosition","target_coord":"hh","polarity":"kLive","purpose":"mismatched error","expected":{"framing_supported":false,"framing_error":"kRoiTooLarge","expected_stop_reason":"kFramingUnsupported"}})JSON"
        "\n";
    const auto parsed_mismatch = ParseStandaloneCasesJsonlText(mismatch_jsonl);
    ASSERT_TRUE(parsed_mismatch.has_value());
    const StandaloneAcceptanceReport rep_mismatch = RunStandaloneFramingAcceptance(*parsed_mismatch);
    EXPECT_FALSE(rep_mismatch.overall_passed);
    EXPECT_EQ(rep_mismatch.failed_negatives, 1U);
    ASSERT_EQ(rep_mismatch.failures.size(), 1U);
    EXPECT_EQ(rep_mismatch.failures[0].failing_stage, "negative_expectation");
    EXPECT_EQ(rep_mismatch.failures[0].expected_framing_error, FramingError::kRoiTooLarge);
    EXPECT_EQ(rep_mismatch.failures[0].actual_framing_error, FramingError::kOpenLadderEscapeRisk);

    // 2. Positive unexpectedly marked negative fails cleanly.
    const std::string pos_as_neg =
        R"JSON({"problem_id":"pos_as_neg","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"positive labeled negative","expected":{"framing_supported":false,"framing_error":"kRoiTooLarge","expected_stop_reason":"kFramingUnsupported"}})JSON"
        "\n";
    const auto parsed_pan = ParseStandaloneCasesJsonlText(pos_as_neg);
    ASSERT_TRUE(parsed_pan.has_value());
    const StandaloneAcceptanceReport rep_pan = RunStandaloneFramingAcceptance(*parsed_pan);
    EXPECT_FALSE(rep_pan.overall_passed);
    EXPECT_EQ(rep_pan.failed_negatives, 1U);

    // 3. VerifyFramedProbeInvariants catches kHistoryFrameConflict on a valid kGameHistory problem
    // while keeping HistoryAssumption::kVerifiedHistory and StopReason::kFramingUnsupported.
    TsumegoProblem hist_prob;
    {
        const auto base = ParseSgf("(;FF[4]GM[1]SZ[19]PL[B]AB[bb][ca]AW[ba][ab][ac][bc][cc][da][db])");
        ASSERT_TRUE(base.has_value());
        hist_prob.history_base_board = ExtractSgfRootSetup(*base)->board;
        const auto cur = ParseSgf("(;FF[4]GM[1]SZ[19]PL[W]AB[aa][bb][ca]AW[ab][ac][bc][cc][da][db])");
        ASSERT_TRUE(cur.has_value());
        hist_prob.initial_board = ExtractSgfRootSetup(*cur)->board;
        hist_prob.to_play = Color::kWhite;
        hist_prob.history_origin = HistoryOrigin::kGameHistory;
        hist_prob.pre_moves = {ColoredMove{Color::kBlack, MoveOrPass::from_coord(*ParseSgfCoord("aa"))}};
        hist_prob.target_coord = *ParseSgfCoord("aa");
        hist_prob.polarity = ProblemPolarity::kKill;
    }
    const auto ctx = AnalyzeProblemF1(hist_prob);
    ASSERT_TRUE(ctx.has_value());
    EXPECT_EQ(ctx->history.history_assumption, HistoryAssumption::kVerifiedHistory);
    const FramingConfig cfg = MakeFramingConfig(SolverConfig{});
    const auto framed = FrameTsumegoProblem(hist_prob, *ctx, cfg);
    ASSERT_TRUE(framed.has_value());
    FramedProbe tampered = framed->probes[0];
    std::optional<Coord> conflict_pt;
    for (uint16_t idx = 0U; idx < kBoardIntersections; ++idx) {
        if (tampered.iron_wall_white_stones.test(idx)) {
            conflict_pt = MoveOrPass{idx}.to_coord();
            break;
        }
    }
    ASSERT_TRUE(conflict_pt.has_value());
    ASSERT_TRUE(tampered.framed_history_base_board.has_value());
    tampered.framed_history_base_board->white_stones.reset(*conflict_pt);
    SyncPositionHash(*tampered.framed_history_base_board);
    const auto inv_res = VerifyFramedProbeInvariants(tampered, hist_prob, *ctx, framed->roi.roi_mask, cfg);
    ASSERT_FALSE(inv_res.has_value());
    EXPECT_EQ(inv_res.error().error, FramingError::kHistoryFrameConflict);
    EXPECT_EQ(inv_res.error().history_assumption, HistoryAssumption::kVerifiedHistory);
    EXPECT_EQ(inv_res.error().stop_reason, StopReason::kFramingUnsupported);
    const SolveReport unsup = BuildFramingUnsupportedReport(hist_prob, *ctx, inv_res.error());
    EXPECT_EQ(unsup.stop_reason, StopReason::kFramingUnsupported);
    EXPECT_EQ(unsup.framing_error, FramingError::kHistoryFrameConflict);
    EXPECT_EQ(unsup.history_assumption, HistoryAssumption::kVerifiedHistory);

    // 4. Strict JSONL loader rejections: BOM, blank lines, duplicate ID, missing purpose/expected,
    // moves in SGF, missing PL, unknown keys, invalid history, out-of-range budget.
    const std::string valid_line =
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"ok","expected":{"framing_supported":true,"framing_error":null}})JSON";

    EXPECT_FALSE(ParseStandaloneCasesJsonlText(std::string("\xEF\xBB\xBF") + valid_line).has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(valid_line + "\n\n").has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(valid_line + "\n" + valid_line).has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba];B[ca])","history_origin":"kSetupPosition","target_coord":"ba","purpose":"moves","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","purpose":"no pl","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","purpose":"unknown","extra":1,"expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kKoOnlyWithoutHistory","target_coord":"ba","purpose":"missing ko","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    // P1-1: Omitting history_base_board defaults to empty board Black-to-play, so starting with W is rejected.
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kGameHistory","pre_moves":[["W","ba"]],"target_coord":"ba","purpose":"omitted base must start B","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    // P1-1: Consecutive same-color pre_moves must be rejected even if annotated with expected_stop_reason.
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kGameHistory","history_base_board":"(;FF[4]GM[1]SZ[19]PL[W])","pre_moves":[["W","dd"],["W","ee"]],"target_coord":"ba","purpose":"consecutive W moves","expected":{"framing_supported":false,"framing_error":null,"expected_stop_reason":"kInvalidHistory"}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa][bb][ca]AW[ab][ac][bc][cc][da][db])","history_origin":"kGameHistory","history_base_board":"(;FF[4]GM[1]SZ[19]PL[B]AB[bb][ca]AW[ba][ab][ac][bc][cc][da][db])","pre_moves":[["W","aa"]],"target_coord":"aa","purpose":"wrong pre_moves parity","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());
    EXPECT_FALSE(ParseStandaloneCasesJsonlText(
        R"JSON({"problem_id":"p1","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","budget":{"total_query_budget":65},"purpose":"bad budget","expected":{"framing_supported":true,"framing_error":null}})JSON")
                     .has_value());

    // P2-1: Unicode codepoint length validation (100 CJK chars accepted; 257 rejected; 2048/2049 notes)
    // and out-of-range JSON floats like 1e999 cleanly rejected instead of aborting.
    {
        std::string cjk_100;
        for (int i = 0; i < 100; ++i) cjk_100 += "\xE4\xB8\xAD"; // U+4E2D (3 UTF-8 bytes)
        std::string cjk_257;
        for (int i = 0; i < 257; ++i) cjk_257 += "\xE4\xB8\xAD";
        std::string cjk_2048;
        for (int i = 0; i < 2048; ++i) cjk_2048 += "\xE4\xB8\xAD";
        std::string cjk_2049 = cjk_2048 + "\xE4\xB8\xAD";

        const std::string line_100 =
            R"JSON({"problem_id":"p_u100","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","purpose":")JSON" +
            cjk_100 +
            R"JSON(","expected":{"framing_supported":true,"framing_error":null,"notes":")JSON" +
            cjk_2048 + R"JSON("}})JSON";
        EXPECT_TRUE(ParseStandaloneCasesJsonlText(line_100).has_value());

        const std::string line_257 =
            R"JSON({"problem_id":"p_u257","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","purpose":")JSON" +
            cjk_257 +
            R"JSON(","expected":{"framing_supported":true,"framing_error":null}})JSON";
        EXPECT_FALSE(ParseStandaloneCasesJsonlText(line_257).has_value());

        const std::string line_notes_2049 =
            R"JSON({"problem_id":"p_n2049","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","purpose":"ok","expected":{"framing_supported":true,"framing_error":null,"notes":")JSON" +
            cjk_2049 + R"JSON("}})JSON";
        EXPECT_FALSE(ParseStandaloneCasesJsonlText(line_notes_2049).has_value());

        const auto overflow_res = ParseStandaloneCasesJsonlText(
            R"JSON({"problem_id":"p_inf","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","budget":{"total_query_budget":1e999},"purpose":"overflow","expected":{"framing_supported":true,"framing_error":null}})JSON");
        EXPECT_FALSE(overflow_res.has_value());
        EXPECT_EQ(overflow_res.error().field, "json");
    }
}

TEST(StandaloneAcceptanceTest, CliExecutableEndToEndExitCodesAndJsonReport) {
    const std::filesystem::path exe(TSUMEGO_FRAMING_ACCEPT_BIN);
    ASSERT_TRUE(std::filesystem::exists(exe)) << exe;

    ScopedTempDir tmp("tsumego_sa_cli");
    const auto report_path = tmp.path / "report.json";
    const auto mini_loaded = LoadStandaloneCasesJsonl(MiniFixturePath());
    ASSERT_TRUE(mini_loaded.has_value());

    const int ok_code = RunExecutableCaptureExitCode(
        exe,
        {
            "--input",
            MiniFixturePath().string(),
            "--expected-positives",
            "6",
            "--expected-sha256",
            mini_loaded->dataset_sha256(),
            "--verify-color-swap",
            "--report",
            report_path.string(),
        });
    EXPECT_EQ(ok_code, 0);
    ASSERT_TRUE(std::filesystem::exists(report_path));
    const auto rep_json = nlohmann::json::parse(ReadTextFile(report_path));
    EXPECT_TRUE(rep_json.at("overall_passed").get<bool>());
    EXPECT_EQ(rep_json.at("passed_positives").get<std::size_t>(), 6U);
    EXPECT_EQ(rep_json.at("passed_negatives").get<std::size_t>(), 5U);
    EXPECT_TRUE(rep_json.at("failures").empty());

    // Failing positive -> exit code 1
    const auto bad_jsonl = tmp.path / "bad.jsonl";
    WriteBinaryFile(
        bad_jsonl,
        R"JSON({"problem_id":"bad_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[hh]AW[hg][gh])","history_origin":"kSetupPosition","target_coord":"hh","polarity":"kLive","purpose":"mislabeled","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n");
    const int fail_code = RunExecutableCaptureExitCode(
        exe,
        {"--input", bad_jsonl.string(), "--expected-positives", "1"});
    EXPECT_EQ(fail_code, 1);

    // P2-1 CLI: 1e999 in JSONL exits cleanly with code 1 (no signal abort)
    const auto inf_jsonl = tmp.path / "inf.jsonl";
    WriteBinaryFile(
        inf_jsonl,
        R"JSON({"problem_id":"inf_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba])","history_origin":"kSetupPosition","target_coord":"ba","budget":{"total_query_budget":1e999},"purpose":"overflow","expected":{"framing_supported":true,"framing_error":null}})JSON"
        "\n");
    EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", inf_jsonl.string()}), 1);

    // P1-3: --report colliding with --input (exact, relative .., symlink, hard link), --manifest, --sha256sums
    {
        const std::string prot_content =
            R"JSON({"problem_id":"prot_pos","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[ba][ab][bb]AW[ca][cb][ac][bc][cc])","history_origin":"kSetupPosition","target_coord":"ba","polarity":"kLive","purpose":"protected","expected":{"framing_supported":true,"framing_error":null}})JSON"
            "\n";
        const auto prot_dir = tmp.path / "sub";
        std::filesystem::create_directories(prot_dir);
        const auto prot_input = tmp.path / "prot.jsonl";
        WriteBinaryFile(prot_input, prot_content);
        const auto prot_loaded = LoadStandaloneCasesJsonl(prot_input);
        ASSERT_TRUE(prot_loaded.has_value());

        const std::string manifest_content =
            R"JSON({"freeze_stage":"pre_blind","solver_config":{"max_roi_area":64,"komi_alpha":0.55,"ko_swing_alpha":2.0,"sente_dame_enabled":true,"closed_roi_margin":2,"semi_open_roi_margin_min":3,"semi_open_roi_margin_max":4,"allow_until_depth":1000000000,"ko_threat_template_set_version":"v2-compact"}})JSON";
        const auto prot_manifest = tmp.path / "manifest.json";
        WriteBinaryFile(prot_manifest, manifest_content);

        const std::string sums_content = prot_loaded->dataset_sha256() + "  prot.jsonl\n";
        const auto prot_sums = tmp.path / "SHA256SUMS";
        WriteBinaryFile(prot_sums, sums_content);

        const auto rel_report = prot_dir / ".." / "prot.jsonl";
        const auto hard_report = tmp.path / "hard_prot.jsonl";
        std::filesystem::create_hard_link(prot_input, hard_report);
#ifndef _WIN32
        const auto sym_report = tmp.path / "sym_prot.jsonl";
        std::filesystem::create_symlink(prot_input, sym_report);
#endif

        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--report", prot_input.string()}), 2);
        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--report", rel_report.string()}), 2);
        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--report", hard_report.string()}), 2);
#ifndef _WIN32
        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--report", sym_report.string()}), 2);
#endif
        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--manifest", prot_manifest.string(), "--report", prot_manifest.string()}), 2);
        EXPECT_EQ(RunExecutableCaptureExitCode(exe, {"--input", prot_input.string(), "--sha256sums", prot_sums.string(), "--report", prot_sums.string()}), 2);

        EXPECT_EQ(ReadTextFile(prot_input), prot_content);
        EXPECT_EQ(ReadTextFile(prot_manifest), manifest_content);
        EXPECT_EQ(ReadTextFile(prot_sums), sums_content);
    }

    // Missing input file -> exit code 2
    const int missing_code = RunExecutableCaptureExitCode(
        exe,
        {"--input", (tmp.path / "does_not_exist.jsonl").string()});
    EXPECT_EQ(missing_code, 2);
}

std::filesystem::path FrozenEnvironment(const char* name) {
#ifdef _WIN32
    const std::wstring key(name, name + std::char_traits<char>::length(name));
    wchar_t* value = nullptr;
    std::size_t bytes = 0;
    if (_wdupenv_s(&value, &bytes, key.c_str()) != 0 || !value) return {};
    std::filesystem::path path(value);
    std::free(value);
    return path;
#else
    const char* value = std::getenv(name);
    return value ? value : "";
#endif
}

TEST(StandaloneAcceptanceTest, OptionalFrozenDatasetAcceptanceHook) {
    const auto env_path = FrozenEnvironment("TSUMEGO_WP4_STANDALONE_JSONL");
    if (env_path.empty()) {
        GTEST_SKIP() << "TSUMEGO_WP4_STANDALONE_JSONL is unset (awaiting T0.6 freeze).";
    }

    StandaloneAcceptanceOptions opts;
    opts.framing_config = MakeFramingConfig(SolverConfig{});
    opts.expected_positive_count = 200U;
    opts.verify_color_swap_symmetry = true;
    opts.require_frozen_digest = true;
    const auto sha = FrozenEnvironment("TSUMEGO_WP4_STANDALONE_SHA256");
    if (!sha.empty()) opts.expected_file_sha256 = sha.string();
    const auto sums = FrozenEnvironment("TSUMEGO_WP4_STANDALONE_SHA256SUMS");
    if (!sums.empty()) opts.sha256sums_path = sums;

    const auto res = RunStandaloneFramingAcceptanceFromFile(std::filesystem::path(env_path), opts);
    ASSERT_TRUE(res.has_value()) << res.error().message;
    EXPECT_TRUE(res->overall_passed) << FormatStandaloneAcceptanceSummary(*res);
    EXPECT_EQ(res->positive_cases, 200U);
    EXPECT_EQ(res->failed_positives, 0U);
    EXPECT_EQ(res->failed_negatives, 0U);
}

} // namespace
