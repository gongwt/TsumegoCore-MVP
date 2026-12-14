#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "engine/canonical_json.hpp"
#include "engine/katago_client.hpp"
#include "engine/manifest_loader.hpp"
// The framing module's header, in this translation unit on purpose: HeaderCoexistenceTest.
#include "framing/tsumego_framer.hpp"
#include "picosha2.h"

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace tsumego::v1;

const std::string kCommit = "fd0723fdbc0e9d82cf269c9630af8c27c57c07c4";
const std::string kModel = "kata1-b18c384nbt-s9996604416-d4316597426";
const std::string kWinAsset =
    "https://github.com/lightvector/KataGo/releases/download/v1.18.2/katago-v1.18.2-cuda12.8-cudnn9.8.0-windows-x64.zip";
// Must agree with analysis_config in BuildDocument().
const std::string kGoodConfig = "# frozen analysis config\n"
                                "reportAnalysisWinratesAs = BLACK\n"
                                "rules = chinese-ogs\n"
                                "ignorePreRootHistory = false\n"
                                "ignoreAllHistory = false\n"
                                "numAnalysisThreads = 2\n"
                                "numSearchThreadsPerAnalysisThread = 16\n"
                                "nnMaxBatchSize = 64\n"
                                "cudaUseFP16 = true\n";

std::string Sha256(const std::string_view bytes) {
    return picosha2::hash256_hex_string(bytes.begin(), bytes.end());
}

std::string SelfHash(const json& document) {
    json body = document;
    body.erase("manifest_sha256");
    std::string canonical;
    if (!CanonicalJsonText(body, canonical)) {
        ADD_FAILURE() << "the test document holds a non-finite number";
        return {};
    }
    return Sha256(canonical);
}

void Write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << bytes;
    ASSERT_TRUE(out.good()) << "cannot write " << path.string();
}

// The failure message, after checking that every refusal is a kProtocolError.
std::string ErrorOf(const Expected<EngineManifest, EngineError>& result) {
    if (result.has_value()) {
        return {};
    }
    EXPECT_EQ(result.error().code, EngineErrorCode::kProtocolError);
    return result.error().message;
}

// "" when the variable is not set (std::getenv itself is a deprecation error under MSVC /WX).
std::string EnvironmentVariable(const char* name) {
#if defined(_WIN32)
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || value == nullptr) {
        return {};
    }
    std::string text(value);
    free(value);
    return text;
#else
    const char* env = std::getenv(name);
    return env != nullptr ? env : "";
#endif
}

// Unit fixtures exercise automatic root discovery inside their temporary repository.
int SetEngineRootForTest(const std::string& value) {
#if defined(_WIN32)
    return _putenv_s("TSUMEGO_ENGINE_ROOT", value.c_str());
#else
    return value.empty() ? unsetenv("TSUMEGO_ENGINE_ROOT") : setenv("TSUMEGO_ENGINE_ROOT", value.c_str(), 1);
#endif
}

class ManifestLoaderTest : public ::testing::Test {
protected:
    void SetUp() override {
        savedEngineRoot_ = EnvironmentVariable("TSUMEGO_ENGINE_ROOT");
        if (!savedEngineRoot_.empty()) {
            ASSERT_EQ(SetEngineRootForTest(""), 0);
        }
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = fs::temp_directory_path() / ("tsumego_manifest_test_" + std::to_string(stamp));
        Write(root_ / "engine" / "katago.exe", "executable-payload");
        Write(root_ / "engine" / "runtime.dll", "library-payload");
        Write(root_ / "model" / (kModel + ".bin.gz"), "weights-payload");
        Write(root_ / "analysis.cfg", kGoodConfig);
        document_ = BuildDocument();
        Seal();
    }

    void TearDown() override {
        if (!savedEngineRoot_.empty()) {
            EXPECT_EQ(SetEngineRootForTest(savedEngineRoot_), 0);
        }
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }

    static json BuildDocument() {
        json library = {{"name", "runtime.dll"},
                        {"version", "9.8.0.87"},
                        {"sha256", Sha256("library-payload")},
                        {"bytes", 15},
                        {"origin", "unit-archive.zip"}};
        return json{
            {"schema_version", 1},
            {"freeze_stage", "engine"},
            {"created_utc", "2026-12-04T00:00:00.000Z"},
            {"created_by", "ManifestLoaderTest"},
            {"engine",
             {{"name", "KataGo"},
              {"version", "1.18.2"},
              {"backend", "cuda-cudnn"},
              {"executable_file", "katago.exe"},
              {"executable_sha256", Sha256("executable-payload")},
              {"source",
               {{"kind", "release_asset"},
                {"url", kWinAsset},
                {"archive_sha256", std::string(64, '4')},
                {"git_commit", kCommit},
                {"git_tag", "v1.18.2"},
                {"build_options", json::array({"unit"})}}}}},
            {"model",
             {{"name", kModel},
              {"file", kModel + ".bin.gz"},
              {"source", "https://example.invalid/weights.bin.gz"},
              {"sha256", Sha256("weights-payload")},
              {"bytes", 15}}},
            {"platform",
             {{"os", "windows"},
              {"arch", "x64"},
              {"hardware", "unit CPU"},
              {"gpu", "unit GPU"},
              {"gpu_driver", "0"},
              {"backend_version", "CUDA 12.8 / cuDNN 9.8.0.87"},
              {"precision", "fp16"},
              {"compiler", "MSVC 19.44.35228.0 (v143)"},
              {"boost_version", "1.92.0"},
              {"vcpkg_triplet", "x64-windows"},
              {"runtime_dlls", json::array({library})}}},
            {"analysis_config",
             {{"file", "analysis.cfg"},
              {"sha256", Sha256(kGoodConfig)},
              {"rules", "chinese-ogs"},
              {"report_analysis_winrates_as", "BLACK"},
              {"ignore_pre_root_history", false},
              {"ignore_all_history", false},
              {"max_analysis_threads", 2},
              {"num_search_threads_per_analysis_thread", 16},
              {"nn_max_batch_size", 64},
              {"engine_process_count", 1},
              {"max_in_flight", 2},
              {"max_queue", 64},
              {"trt_engine_cache_dir", nullptr},
              {"precision_param", "true"},
              {"startup_overrides", json::object()}}}};
    }

    // Writes the manifest with a correct self hash (keep_hash = true simulates tampering instead).
    void Seal(const bool keepHash = false) {
        if (!keepHash) {
            document_["manifest_sha256"] = SelfHash(document_);
        }
        Write(root_ / "engine_manifest.test.json", document_.dump());
    }

    // A backend without an official release asset has to be built from the pinned tag.
    void SetSourceBuild() {
        document_["engine"]["source"] = {{"kind", "source_build"},
                                         {"git_commit", kCommit},
                                         {"git_tag", "v1.18.2"},
                                         {"build_options", json::array({"-DUSE_BACKEND=METAL"})}};
    }

    Expected<EngineManifest, EngineError> Load(ManifestLoadOptions options = {}) const {
        return LoadEngineManifest(root_ / "engine_manifest.test.json", options);
    }

    std::string savedEngineRoot_;
    fs::path root_;
    json document_;
};

// ---- canonical JSON -------------------------------------------------------------------------------
TEST(CanonicalJsonTest, NumbersFollowTheCrossLanguageVectors) {
    // The same vectors are asserted in bench/scripts/tests/test_trace_contract.py.
    const std::array<std::pair<double, std::string>, 20> vectors{{
        {0.0, "0.0"},
        {-0.0, "-0.0"},
        {2.0, "2.0"},
        {100.0, "100.0"},
        {3.5, "3.5"},
        {0.1, "0.1"},
        {0.08, "0.08"},
        {0.35, "0.35"},
        {0.55, "0.55"},
        {0.65, "0.65"},
        {0.30000000000000004, "0.30000000000000004"},
        {1e-07, "0.0000001"},
        {1e-05, "0.00001"},
        {5e-324, "0." + std::string(323, '0') + "5"},
        {1e15, "1000000000000000.0"},
        {1e16, "10000000000000000.0"},
        {1e21, "1000000000000000000000.0"},
        {1234567890123456.0, "1234567890123456.0"},
        {2.5e-05, "0.000025"},
        {1.5e22, "15000000000000000000000.0"},
    }};
    for (const auto& [value, expected] : vectors) {
        std::string text;
        ASSERT_TRUE(CanonicalNumberText(value, text));
        EXPECT_EQ(text, expected) << value;
    }
    std::string unused;
    EXPECT_FALSE(CanonicalNumberText(std::numeric_limits<double>::infinity(), unused));
    EXPECT_FALSE(CanonicalNumberText(std::numeric_limits<double>::quiet_NaN(), unused));
}

TEST(CanonicalJsonTest, IntegersKeepTheirType) {
    std::string text;
    ASSERT_TRUE(CanonicalJsonText(json::parse(R"({"a":2,"b":2.0,"c":-0,"d":-0.0,"e":9007199254740993,"f":0})"), text));
    EXPECT_EQ(text, R"({"a":2,"b":2.0,"c":0,"d":-0.0,"e":9007199254740993,"f":0})");
}

TEST(CanonicalJsonTest, ReproducesThePythonReferenceHash) {
    // Text, length and SHA-256 come from bench_common.canonical_json_bytes + hashlib in Python.
    const std::string input =
        R"({"b":[1,2.0,-0.0,0.35,1e-05,1e16,1234567890123456.0,0.30000000000000004,5e-324,-7,0],)"
        R"("a":{"é中":"quote\" backslash\\ newline\n tab\t ctrl\u0001 del\u007f","z":null,"y":true,"x":false,"":"empty key"},)"
        R"("":0,"B":"uppercase sorts before lowercase","list":[[],{},""]})";
    std::string text;
    ASSERT_TRUE(CanonicalJsonText(json::parse(input), text));
    EXPECT_EQ(text.size(), 595u);
    EXPECT_EQ(Sha256(text), "9c8fd7324767d53880ad63215b1aae36f7a3261a974857d2436852c52f2782ab");
    EXPECT_EQ(text.substr(0, 49), R"({"":0,"B":"uppercase sorts before lowercase","a":)");
}

// ---- loading a consistent manifest ----------------------------------------------------------------
TEST_F(ManifestLoaderTest, LoadsAndMapsEverySection) {
    const auto manifest = Load();
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    EXPECT_EQ(manifest->backend, EngineBackend::kCudaCudnn);
    EXPECT_EQ(manifest->platform.precision, EnginePrecision::kFp16);
    EXPECT_EQ(manifest->engine_version, "1.18.2");
    EXPECT_EQ(manifest->engine_root, root_);
    EXPECT_EQ(manifest->executable_path, root_ / "engine" / "katago.exe");
    EXPECT_EQ(manifest->model_path, root_ / "model" / (kModel + ".bin.gz"));
    EXPECT_EQ(manifest->analysis_config_path, root_ / "analysis.cfg");
    EXPECT_EQ(manifest->executable_sha256, Sha256("executable-payload"));
    EXPECT_EQ(manifest->analysis_config.max_analysis_threads, 2u);
    EXPECT_EQ(manifest->analysis_config.num_search_threads_per_analysis_thread, 16u);
    EXPECT_EQ(manifest->analysis_config.max_in_flight, 2u);
    EXPECT_EQ(manifest->analysis_config.max_queue, 64u);
    EXPECT_EQ(manifest->analysis_config.precision_param, "true");
    EXPECT_FALSE(manifest->freeze_stage_pre_blind);
    EXPECT_FALSE(manifest->solver_config.has_value());
    ASSERT_EQ(manifest->platform.runtime_libraries.size(), 1u);
    EXPECT_EQ(manifest->platform.runtime_libraries.front().name, "runtime.dll");
    EXPECT_EQ(manifest->platform.runtime_libraries.front().version.value_or(""), "9.8.0.87");
    EXPECT_EQ(manifest->source.git_commit.value_or(""), kCommit);
    EXPECT_TRUE(manifest->source.is_release_asset);
    EXPECT_EQ(manifest->manifest_sha256, SelfHash(document_));
}

TEST_F(ManifestLoaderTest, IdentityVerificationDoesNotTouchFiles) {
    ManifestLoadOptions identity;
    identity.verification = ManifestVerification::kIdentity;
    fs::remove(root_ / "engine" / "katago.exe");
    const auto manifest = Load(identity);
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    // Without the executable beside the manifest the convention falls back to <parent of parent>/.cache/engine.
    EXPECT_EQ(manifest->engine_root, root_.parent_path().parent_path() / ".cache" / "engine");
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("file not found"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, ExplicitEngineRootOverridesTheConvention) {
    const fs::path elsewhere = root_ / "elsewhere";
    fs::create_directories(elsewhere / "engine");
    fs::create_directories(elsewhere / "model");
    fs::copy(root_ / "engine" / "katago.exe", elsewhere / "engine" / "katago.exe");
    fs::copy(root_ / "engine" / "runtime.dll", elsewhere / "engine" / "runtime.dll");
    fs::copy(root_ / "model" / (kModel + ".bin.gz"), elsewhere / "model" / (kModel + ".bin.gz"));
    fs::remove_all(root_ / "engine");
    fs::remove_all(root_ / "model");
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("file not found"), std::string::npos) << error;
    ManifestLoadOptions options;
    options.engine_root = elsewhere;
    const auto manifest = Load(options);
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    EXPECT_EQ(manifest->engine_root, elsewhere);
}

TEST_F(ManifestLoaderTest, RepositoryCacheDirectoryIsFoundWithoutOptions) {
    // <repo>/bench/manifests/engine_manifest.json resolves <repo>/.cache/engine when nothing sits beside it.
    const fs::path repo = root_ / "repo";
    const fs::path manifests = repo / "bench" / "manifests";
    Write(manifests / "analysis.cfg", kGoodConfig);
    Write(repo / ".cache" / "engine" / "engine" / "katago.exe", "executable-payload");
    Write(repo / ".cache" / "engine" / "engine" / "runtime.dll", "library-payload");
    Write(repo / ".cache" / "engine" / "model" / (kModel + ".bin.gz"), "weights-payload");
    Write(manifests / "engine_manifest.json", document_.dump());
    const auto manifest = LoadEngineManifest(manifests / "engine_manifest.json");
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    EXPECT_EQ(manifest->engine_root, repo / ".cache" / "engine");
}

// ---- tampering ------------------------------------------------------------------------------------
TEST_F(ManifestLoaderTest, TamperedExecutableIsRefused) {
    Write(root_ / "engine" / "katago.exe", "executable-payloae");
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("engine.executable: SHA-256 mismatch for katago.exe"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, TamperedWeightsAreRefused) {
    Write(root_ / "model" / (kModel + ".bin.gz"), "weights-payloae");
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("model: SHA-256 mismatch"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, WrongWeightSizeIsRefused) {
    Write(root_ / "model" / (kModel + ".bin.gz"), "weights-payload-longer");
    document_["model"]["sha256"] = Sha256("weights-payload-longer");
    document_["model"]["bytes"] = 15;  // the size claim is checked independently of the hash
    Seal();
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("differs from manifest"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, TamperedRuntimeLibraryIsRefusedAtFullVerificationOnly) {
    Write(root_ / "engine" / "runtime.dll", "library-payloae");
    const auto manifest = Load();  // the default tier stops at the core set
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    ManifestLoadOptions full;
    full.verification = ManifestVerification::kFull;
    const std::string error = ErrorOf(Load(full));
    EXPECT_NE(error.find("runtime_dll:runtime.dll: SHA-256 mismatch"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, MissingFilesAreNamed) {
    fs::remove(root_ / "model" / (kModel + ".bin.gz"));
    EXPECT_NE(ErrorOf(Load()).find("model: file not found"), std::string::npos);
    fs::remove(root_ / "engine_manifest.test.json");
    EXPECT_NE(ErrorOf(Load()).find("cannot read the engine manifest"), std::string::npos);
    Write(root_ / "engine_manifest.test.json", "{ not json");
    EXPECT_NE(ErrorOf(Load()).find("is not valid JSON"), std::string::npos);
}

TEST_F(ManifestLoaderTest, WrongEngineVersionIsRefused) {
    document_["engine"]["version"] = "1.18.1";
    Seal();
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("engine.version is \"1.18.1\""), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, SelfHashTamperIsRefused) {
    document_["created_by"] = "someone else";
    Seal(true);
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("manifest_sha256 does not match"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, UnknownKeysAndViewpointConflictsAreRefused) {
    document_["surprise"] = 1;
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("unknown key \"surprise\""), std::string::npos);
    document_.erase("surprise");
    document_["analysis_config"]["report_analysis_winrates_as"] = "WHITE";
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("report_analysis_winrates_as is \"WHITE\""), std::string::npos);
    document_["analysis_config"]["report_analysis_winrates_as"] = "BLACK";
    document_["analysis_config"]["ignore_pre_root_history"] = true;
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("full-history lock"), std::string::npos);
}

TEST_F(ManifestLoaderTest, TensorrtPrebuiltAndForeignWeightsAreRefused) {
    document_["engine"]["backend"] = "tensorrt";
    document_["analysis_config"]["trt_engine_cache_dir"] = "trt-cache";
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("must be a source_build"), std::string::npos);
    document_["engine"]["backend"] = "cuda-cudnn";
    document_["analysis_config"]["trt_engine_cache_dir"] = nullptr;
    document_["model"]["name"] = "kata1-b40c384nbt-s1234567890-d1234567890";
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("model.name must be the frozen phase-1 weight"), std::string::npos);
}

TEST_F(ManifestLoaderTest, DuplicateRuntimeNamesAreRefused) {
    document_["platform"]["runtime_dlls"].push_back(document_["platform"]["runtime_dlls"][0]);
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("duplicate name \"runtime.dll\""), std::string::npos);
}

// ---- analysis config locks ------------------------------------------------------------------------
TEST_F(ManifestLoaderTest, ConfigContentMustAgreeWithTheManifest) {
    struct Mutation {
        std::string_view find;
        std::string_view replacement;
        std::string_view expected;
    };
    // The manifest's config hash follows each mutation, so only the content lock can refuse.
    const std::array<Mutation, 9> mutations{{
        {"reportAnalysisWinratesAs = BLACK", "reportAnalysisWinratesAs = WHITE", "reportAnalysisWinratesAs=\"WHITE\""},
        {"ignorePreRootHistory = false", "ignorePreRootHistory = true", "ignorePreRootHistory"},
        {"rules = chinese-ogs", "rules = chinese", "rules=\"chinese\""},
        {"cudaUseFP16 = true", "cudaUseFP16 = false", "cudaUseFP16=\"false\""},
        {"numAnalysisThreads = 2", "numAnalysisThreads = 4", "numAnalysisThreads=\"4\""},
        {"cudaUseFP16 = true\n", "cudaUseFP16 = true\ntrtUseFP16 = true\n", "belongs to another backend"},
        {"cudaUseFP16 = true\n", "cudaUseFP16 = true\ncudaUseFP16 = true\n", "duplicate key"},
        {"cudaUseFP16 = true\n", "cudaUseFP16 = true\noverrideSettings = wideRootNoise = 0.1\n", "overrideSettings differ"},
        {"# frozen analysis config\n", "@include other.cfg\n", "@include"},
    }};
    for (const auto& mutation : mutations) {
        SCOPED_TRACE(mutation.replacement);
        std::string config = kGoodConfig;
        const std::size_t at = config.find(std::string(mutation.find));
        ASSERT_NE(at, std::string::npos);
        config.replace(at, std::string(mutation.find).size(), std::string(mutation.replacement));
        Write(root_ / "analysis.cfg", config);
        document_["analysis_config"]["sha256"] = Sha256(config);
        Seal();
        const std::string error = ErrorOf(Load());
        EXPECT_NE(error.find("analysis_config"), std::string::npos) << error;
        EXPECT_NE(error.find(std::string(mutation.expected)), std::string::npos) << error;
    }
}

TEST_F(ManifestLoaderTest, MissingConfigKeyIsRefused) {
    std::string config = kGoodConfig;
    const std::size_t start = config.find("ignoreAllHistory");
    config.erase(start, config.find('\n', start) - start + 1);
    Write(root_ / "analysis.cfg", config);
    document_["analysis_config"]["sha256"] = Sha256(config);
    Seal();
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("ignoreAllHistory must be stated explicitly"), std::string::npos) << error;
}

TEST_F(ManifestLoaderTest, PrecisionKeyFollowsTheBackend) {
    std::string config = kGoodConfig;
    config.replace(config.find("cudaUseFP16"), std::string("cudaUseFP16").size(), "metalUseFP16");
    Write(root_ / "analysis.cfg", config);
    document_["analysis_config"]["sha256"] = Sha256(config);
    document_["engine"]["backend"] = "metal";
    document_["engine"]["executable_file"] = "katago";
    fs::rename(root_ / "engine" / "katago.exe", root_ / "engine" / "katago");
    document_["platform"]["os"] = "macos";
    document_["platform"]["vcpkg_triplet"] = "arm64-osx";
    document_["platform"]["runtime_dlls"] = json::array();
    SetSourceBuild();
    Seal();
    const auto manifest = Load();
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    EXPECT_EQ(manifest->backend, EngineBackend::kMetal);
    EXPECT_EQ(PrecisionKeyFor(EngineBackend::kMetal), "metalUseFP16");
    config.replace(config.find("metalUseFP16"), std::string("metalUseFP16").size(), "cudaUseFP16");
    Write(root_ / "analysis.cfg", config);
    document_["analysis_config"]["sha256"] = Sha256(config);
    Seal();
    const std::string error = ErrorOf(Load());
    EXPECT_NE(error.find("metalUseFP16 must be stated explicitly"), std::string::npos) << error;
}

// ---- second freeze step ---------------------------------------------------------------------------
TEST_F(ManifestLoaderTest, PreBlindRequiresTheSolverConfig) {
    document_["freeze_stage"] = "pre_blind";
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("pre_blind requires the complete solver_config"), std::string::npos);
    document_["freeze_stage"] = "engine";
    Seal();
    ManifestLoadOptions strict;
    strict.require_pre_blind = true;
    EXPECT_NE(ErrorOf(Load(strict)).find("pre_blind freeze is required"), std::string::npos);
}

TEST_F(ManifestLoaderTest, SolverConfigIsMappedAndRangeChecked) {
    document_["freeze_stage"] = "pre_blind";
    document_["solver_config"] = json{
        {"theta_unconditional_alive", 0.65}, {"theta_unconditional_dead", -0.65},
        {"theta_ko_alive", 0.60}, {"theta_ko_dead", -0.60}, {"theta_dame_neutral", 0.35},
        {"probe_stability_max_diff", 0.10}, {"suboptimal_score_gap", 0.60}, {"ko_swing_alpha", 2.0},
        {"closed_roi_margin", 2}, {"semi_open_roi_margin_min", 3}, {"semi_open_roi_margin_max", 4},
        {"max_roi_area", 64}, {"komi_alpha", 0.55}, {"sente_dame_enabled", true},
        {"roi_tiebreak_conflict_policy", "kUseMean"}, {"max_visits", 800}, {"allow_until_depth", 1000000000},
        {"override_settings",
         {{"wideRootNoise", 0.08}, {"rootPolicyTemperature", nullptr}, {"rootFpuReductionMax", nullptr},
          {"rootNumSymmetriesToSample", nullptr}}},
        {"default_budget",
         {{"total_query_budget", 32}, {"max_focus_queries", 4}, {"max_tier2_queries", 20}, {"max_fallback_queries", 18},
          {"min_candidate_visits", 30}, {"tier2_max_plies", 4}, {"timeout_ms", 5000}}},
        {"budget_presets", {{"regular_total_query_budget", 32}, {"advanced_total_query_budget", 64}}},
        {"ko_threat_template_set_version", "kb-unit-v1"}};
    Seal();
    const auto manifest = Load();
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    ASSERT_TRUE(manifest->solver_config.has_value());
    EXPECT_TRUE(manifest->freeze_stage_pre_blind);
    EXPECT_EQ(manifest->solver_config->theta_ko_alive, 0.60);
    EXPECT_EQ(manifest->solver_config->closed_roi_margin, 2u);
    EXPECT_EQ(manifest->solver_config->default_budget.total_query_budget, 32u);
    EXPECT_EQ(manifest->solver_config->roi_tiebreak_conflict_policy, RoiTiebreakConflictPolicy::kUseMean);
    EXPECT_EQ(manifest->framing.max_roi_area, 64u);
    EXPECT_EQ(manifest->override_settings.wide_root_noise, 0.08);
    EXPECT_FALSE(manifest->override_settings.root_policy_temperature.has_value());
    EXPECT_EQ(manifest->ko_threat_template_set_version, "kb-unit-v1");
    document_["solver_config"]["theta_ko_alive"] = 0.70;
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("theta_ko_alive must not exceed"), std::string::npos);
    document_["solver_config"]["theta_ko_alive"] = 0.60;
    document_["solver_config"]["allow_until_depth"] = 1000000001;
    Seal();
    EXPECT_NE(ErrorOf(Load()).find("allow_until_depth is not an integer in range"), std::string::npos);
}

// ---- the engine's headers and the framing module's in one translation unit ---------------------------
// The manifest and the framer each defined a struct called FramingConfig in tsumego::v1, so a translation
// unit that needed the real engine and the solver together did not compile: the solver's header includes
// the framer's. The manifest's is EngineManifestFramingConfig now. The includes at the top of this file
// bring the two definitions together with committed headers only, and are the regression: a clash again is
// a compile error before there is anything to run.
TEST(HeaderCoexistenceTest, TheManifestAndTheFramerKeepADifferentFramingConfigEach) {
    static_assert(!std::is_same_v<EngineManifestFramingConfig, FramingConfig>);
    // The manifest's holds the two figures of its framing section, with the defaults the loader gives them.
    EngineManifestFramingConfig from_manifest;
    EXPECT_EQ(from_manifest.max_roi_area, 64u);
    EXPECT_EQ(from_manifest.komi_alpha, 0.55);
    // The framer's is the whole configuration its functions take, the same two figures among ten members.
    FramingConfig for_framing{};
    EXPECT_GT(sizeof(for_framing), sizeof(from_manifest));
    EXPECT_EQ(for_framing.max_roi_area, kDefaultMaxRoiArea);
    EXPECT_EQ(for_framing.komi_alpha, kDefaultKomiAlpha);
    // A manifest carries its own, under the member's name as before.
    EngineManifest manifest;
    EXPECT_EQ(manifest.framing.max_roi_area, 64u);
}

// ---- the committed Windows manifest ---------------------------------------------------------------
TEST(CommittedManifestTest, WindowsManifestSelfHashIsReproduced) {
    const fs::path path = fs::path(TSUMEGO_SOURCE_DIR) / "bench" / "manifests" / "engine_manifest.windows.json";
    if (!fs::is_regular_file(path)) {
        GTEST_SKIP() << "engine_manifest.windows.json has not been generated on this checkout";
    }
    ManifestLoadOptions identity;
    identity.verification = ManifestVerification::kIdentity;
    const auto manifest = LoadEngineManifest(path, identity);
    ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
    EXPECT_EQ(manifest->executable_sha256, "e6b5fbba87dd57e810c4b6163d24e3499e2a437552b3cbd8570ecc9bf16fa6a4");
    EXPECT_EQ(manifest->model.sha256, "9d7a6afed8ff5b74894727e156f04f0cd36060a24824892008fbb6e0cba51f1d");
    std::ifstream in(path, std::ios::binary);
    const json stored = json::parse(in);
    EXPECT_EQ(manifest->manifest_sha256, stored["manifest_sha256"].get<std::string>());
}

// The manifest and the setup script of the platform this test binary runs on.
#if defined(_WIN32)
constexpr const char* kPlatformTag = "windows";
constexpr const char* kSetupScript = "scripts/setup_katago_windows.ps1";
#elif defined(__APPLE__)
constexpr const char* kPlatformTag = "macos";
constexpr const char* kSetupScript = "scripts/setup_katago_macos.sh";
#else
constexpr const char* kPlatformTag = "linux";
constexpr const char* kSetupScript = "scripts/setup_katago_linux.sh";
#endif

// End-to-end acceptance on a machine that ran its platform's setup script: every engine, weight, runtime
// library and config hash in the committed manifest of this platform is re-computed by picosha2 against the
// real files. Each tier is timed because the cost is the price of a header-only byte-level SHA-256: about
// 1 s / 6 s for core / full in a Release build on Windows, about 40 s / 15 min in a Debug build.
TEST(CommittedManifestTest, RealEngineRootPassesEveryVerificationTier) {
    const fs::path path = fs::path(TSUMEGO_SOURCE_DIR) / "bench" / "manifests" / ("engine_manifest." + std::string(kPlatformTag) + ".json");
    if (!fs::is_regular_file(path)) {
        GTEST_SKIP() << "engine_manifest." << kPlatformTag << ".json has not been generated on this platform";
    }
    const std::string engineRoot = EnvironmentVariable("TSUMEGO_ENGINE_ROOT");
    if (engineRoot.empty()) {
        GTEST_SKIP() << "set TSUMEGO_ENGINE_ROOT to the directory " << kSetupScript << " installed"
                        " (expect about 1 s per core-tier and 6 s per full-tier pass in Release, minutes in Debug)";
    }
    std::ifstream in(path, std::ios::binary);
    const json stored = json::parse(in);
    const auto libraryCount = stored.at("platform").at("runtime_dlls").size();
    std::ostringstream timings;
    for (const ManifestVerification tier :
         {ManifestVerification::kIdentity, ManifestVerification::kCore, ManifestVerification::kFull}) {
        ManifestLoadOptions options;
        options.engine_root = fs::path(engineRoot);
        options.verification = tier;
        const auto started = std::chrono::steady_clock::now();
        const auto manifest = LoadEngineManifest(path, options);
        ASSERT_TRUE(manifest.has_value()) << ErrorOf(manifest);
        const auto seconds =
            std::chrono::duration_cast<std::chrono::duration<double>>(std::chrono::steady_clock::now() - started);
        timings << static_cast<int>(tier) << "=" << seconds.count() << " s ";
        EXPECT_EQ(manifest->engine_root, fs::path(engineRoot));
        EXPECT_EQ(manifest->platform.runtime_libraries.size(), libraryCount);
    }
    std::cout << "[          ] " << kPlatformTag << ": verification tiers (0 = identity, 1 = core, 2 = full), "
              << libraryCount << " runtime libraries: " << timings.str() << "\n";
}

} // namespace
