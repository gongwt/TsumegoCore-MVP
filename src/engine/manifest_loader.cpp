#include "engine/manifest_loader.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/canonical_json.hpp"
#include "picosha2.h"

namespace tsumego::v1 {
namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

constexpr std::string_view kEngineVersion = "1.18.2";
constexpr std::string_view kFrozenModelName = "kata1-b18c384nbt-s9996604416-d4316597426";
constexpr std::size_t kHashChunkBytes = std::size_t{1} << 20;
constexpr std::uint64_t kUntilDepth = 1000000000ull;

EngineError ProtocolError(std::string message) {
    return EngineError{EngineErrorCode::kProtocolError, std::move(message), std::nullopt, std::nullopt};
}

std::string Quote(const std::string_view text) {
    return "\"" + std::string(text) + "\"";
}

// fs::path::string() throws for characters outside the ANSI code page on Windows; UTF-8 never does.
std::string PathText(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

bool IsLowerHex(const std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](const char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool IsSha256(const std::string_view text) {
    return text.size() == 64 && IsLowerHex(text);
}

bool IsCommit(const std::string_view text) {
    return text.size() == 40 && IsLowerHex(text);
}

bool IsName(const std::string_view text) {  // ^[A-Za-z0-9][A-Za-z0-9._+-]*$
    const auto alnum = [](const char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    return !text.empty() && alnum(text.front()) && std::all_of(text.begin(), text.end(), [&](const char c) {
        return alnum(c) || c == '.' || c == '_' || c == '+' || c == '-';
    });
}

bool IsUtcStamp(const std::string_view text) {  // ^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z$
    const auto digits = [&](const std::size_t at, const std::size_t count) {
        return at + count <= text.size()
            && std::all_of(text.begin() + static_cast<std::ptrdiff_t>(at), text.begin() + static_cast<std::ptrdiff_t>(at + count),
                           [](const char c) { return c >= '0' && c <= '9'; });
    };
    return text.size() >= 17 && digits(0, 4) && text[4] == '-' && digits(5, 2) && text[7] == '-' && digits(8, 2) && text[10] == 'T'
        && text.back() == 'Z' && std::all_of(text.begin() + 11, text.end() - 1, [](const char c) {
               return (c >= '0' && c <= '9') || c == '.' || c == ':';
           });
}

bool IsBoostVersion(const std::string_view text) {  // ^[0-9]+\.[0-9]+\.[0-9]+$
    std::size_t groups = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t start = i;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            ++i;
        }
        if (i == start) {
            return false;
        }
        ++groups;
        if (i < text.size() && text[i] == '.') {
            ++i;
        }
    }
    return groups == 3 && text.back() != '.';
}

bool IsConfigPath(const std::string_view text) {  // relative, no "..", charset ^[A-Za-z0-9_./-]+$
    if (text.empty() || text.front() == '/' || text.find("..") != std::string_view::npos) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](const char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '/' || c == '-';
    });
}

std::string Sha256Bytes(const std::string_view bytes) {
    return picosha2::hash256_hex_string(bytes.begin(), bytes.end());
}

std::optional<std::string> ReadText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Collects violations; the first few end up in the EngineError message.
class Problems {
public:
    void Add(std::string what) {
        if (messages_.size() < 5) {
            messages_.push_back(std::move(what));
        }
    }

    [[nodiscard]] bool Empty() const noexcept { return messages_.empty(); }

    [[nodiscard]] std::string Join() const {
        std::string out;
        for (const auto& message : messages_) {
            out += out.empty() ? "" : "; ";
            out += message;
        }
        return out;
    }

private:
    std::vector<std::string> messages_;
};

// Typed access to the document that mirrors bench/schemas/engine_manifest.schema.json. Every getter
// records what is wrong and returns a neutral value, so one pass reports several violations.
class Document {
public:
    explicit Document(Problems& problems) : problems_(problems) {}

    template <std::size_t N>
    void OnlyKeys(const json& object, const std::string_view where, const std::array<std::string_view, N>& allowed) const {
        for (auto it = object.begin(); it != object.end(); ++it) {
            if (std::find(allowed.begin(), allowed.end(), it.key()) == allowed.end()) {
                Report(std::string(where) + ": unknown key " + Quote(it.key()));
            }
        }
    }

    void Report(std::string what) const { problems_.Add(std::move(what)); }

    [[nodiscard]] const json* Need(const json& object, const std::string_view where, const std::string_view key,
                                   const json::value_t type) const {
        const auto it = object.find(key);
        if (it == object.end()) {
            Report(std::string(where) + "." + std::string(key) + " is required");
            return nullptr;
        }
        if (it->type() != type) {
            Report(std::string(where) + "." + std::string(key) + " has the wrong type");
            return nullptr;
        }
        return &*it;
    }

    // Required string; empty is rejected unless mayBeEmpty.
    [[nodiscard]] std::string Text(const json& object, const std::string_view where, const std::string_view key,
                                   const std::size_t maxLength, const bool mayBeEmpty = false) const {
        if (const json* value = Need(object, where, key, json::value_t::string)) {
            std::string text = value->get<std::string>();
            if (text.size() > maxLength || (!mayBeEmpty && text.empty())) {
                Report(std::string(where) + "." + std::string(key) + " has an invalid length");
            }
            return text;
        }
        return {};
    }

    // Absent or null gives nullopt; otherwise a string of at most maxLength bytes.
    [[nodiscard]] std::optional<std::string> NullableText(const json& object, const std::string_view where, const std::string_view key,
                                                          const std::size_t maxLength) const {
        const auto it = object.find(key);
        if (it == object.end() || it->is_null()) {
            return std::nullopt;
        }
        if (!it->is_string()) {
            Report(std::string(where) + "." + std::string(key) + " must be a string or null");
            return std::nullopt;
        }
        std::string text = it->get<std::string>();
        if (text.size() > maxLength) {
            Report(std::string(where) + "." + std::string(key) + " is too long");
        }
        return text;
    }

    // Required integer in [minimum, maximum]; an integral float is accepted like by the schema type "integer".
    [[nodiscard]] std::uint64_t Count(const json& object, const std::string_view where, const std::string_view key,
                                      const std::uint64_t minimum, const std::uint64_t maximum) const {
        const auto it = object.find(key);
        if (it == object.end()) {
            Report(std::string(where) + "." + std::string(key) + " is required");
            return minimum;
        }
        if (!it->is_number()) {
            Report(std::string(where) + "." + std::string(key) + " has the wrong type");
            return minimum;
        }
        const double number = it->get<double>();
        if (!std::isfinite(number) || std::floor(number) != number || number < static_cast<double>(minimum)
            || number > static_cast<double>(maximum)) {
            Report(std::string(where) + "." + std::string(key) + " is not an integer in range");
            return minimum;
        }
        return static_cast<std::uint64_t>(number);
    }

    // Required number in [minimum, maximum]; the schema type "number" admits integers.
    [[nodiscard]] double Real(const json& object, const std::string_view where, const std::string_view key, const double minimum,
                              const double maximum) const {
        const auto it = object.find(key);
        if (it == object.end()) {
            Report(std::string(where) + "." + std::string(key) + " is required");
            return minimum;
        }
        if (!it->is_number()) {
            Report(std::string(where) + "." + std::string(key) + " has the wrong type");
            return minimum;
        }
        const double number = it->get<double>();
        if (!std::isfinite(number) || number < minimum || number > maximum) {
            Report(std::string(where) + "." + std::string(key) + " is out of range");
        }
        return number;
    }

    // number | null
    [[nodiscard]] std::optional<double> NullableReal(const json& object, const std::string_view where, const std::string_view key,
                                                     const double minimum, const double maximum) const {
        const auto it = object.find(key);
        if (it == object.end()) {
            Report(std::string(where) + "." + std::string(key) + " is required");
            return std::nullopt;
        }
        if (it->is_null()) {
            return std::nullopt;
        }
        if (!it->is_number()) {
            Report(std::string(where) + "." + std::string(key) + " must be a number or null");
            return std::nullopt;
        }
        const double number = it->get<double>();
        if (!std::isfinite(number) || number < minimum || number > maximum) {
            Report(std::string(where) + "." + std::string(key) + " is out of range");
        }
        return number;
    }

    // integer | null
    [[nodiscard]] std::optional<std::uint32_t> NullableCount(const json& object, const std::string_view where,
                                                             const std::string_view key, const std::uint64_t minimum,
                                                             const std::uint64_t maximum) const {
        const auto it = object.find(key);
        if (it == object.end()) {
            Report(std::string(where) + "." + std::string(key) + " is required");
            return std::nullopt;
        }
        if (it->is_null()) {
            return std::nullopt;
        }
        if (!it->is_number()) {
            Report(std::string(where) + "." + std::string(key) + " must be an integer or null");
            return std::nullopt;
        }
        const double number = it->get<double>();
        if (!std::isfinite(number) || std::floor(number) != number || number < static_cast<double>(minimum)
            || number > static_cast<double>(maximum)) {
            Report(std::string(where) + "." + std::string(key) + " is not an integer in range");
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(number);
    }

    [[nodiscard]] bool Flag(const json& object, const std::string_view where, const std::string_view key) const {
        if (const json* value = Need(object, where, key, json::value_t::boolean)) {
            return value->get<bool>();
        }
        return false;
    }

    template <std::size_t N>
    [[nodiscard]] std::string Choice(const json& object, const std::string_view where, const std::string_view key,
                                     const std::array<std::string_view, N>& choices) const {
        const std::string text = Text(object, where, key, 64);
        if (std::find(choices.begin(), choices.end(), text) == choices.end()) {
            Report(std::string(where) + "." + std::string(key) + " is " + Quote(text));
            return std::string(choices.front());
        }
        return text;
    }

private:
    Problems& problems_;
};

std::optional<EngineBackend> BackendFrom(const std::string& text) {
    if (text == "cuda-cudnn") {
        return EngineBackend::kCudaCudnn;
    }
    if (text == "tensorrt") {
        return EngineBackend::kTensorRT;
    }
    if (text == "opencl-eigen") {
        return EngineBackend::kOpenCLEigen;
    }
    if (text == "metal") {
        return EngineBackend::kMetal;
    }
    if (text == "eigen") {
        return EngineBackend::kEigen;
    }
    return std::nullopt;
}

std::optional<EnginePrecision> PrecisionFrom(const std::string& text) {
    if (text == "fp32") {
        return EnginePrecision::kFp32;
    }
    if (text == "fp16") {
        return EnginePrecision::kFp16;
    }
    if (text == "auto") {
        return EnginePrecision::kAuto;
    }
    if (text == "int8") {
        return EnginePrecision::kInt8;
    }
    return std::nullopt;
}

std::string TripletFor(const std::string_view os) {
    return os == "windows" ? "x64-windows" : os == "linux" ? "x64-linux" : "arm64-osx";
}

// ---- hashing ------------------------------------------------------------------------------------
std::string HashOne(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    picosha2::hash256_one_by_one hasher;
    std::vector<char> buffer(kHashChunkBytes);
    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            hasher.process(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(got));
        }
    }
    if (in.bad()) {
        return {};
    }
    hasher.finish();
    std::vector<unsigned char> digest(32);
    hasher.get_hash_bytes(digest.begin(), digest.end());
    return picosha2::bytes_to_hex_string(digest);
}

// Files are hashed independently of each other, so the pool overlaps them; a single file is still one
// sequential picosha2 pass (about 95 MiB/s per thread in Release), so the largest runtime library sets
// the duration of a full verification.
std::vector<std::string> HashFiles(const std::vector<fs::path>& paths) {
    std::vector<std::string> digests(paths.size());
    std::atomic<std::size_t> next{0};
    const auto worker = [&]() {
        for (std::size_t index = next.fetch_add(1); index < paths.size(); index = next.fetch_add(1)) {
            digests[index] = HashOne(paths[index]);
        }
    };
    const unsigned hardware = std::thread::hardware_concurrency();
    const unsigned count = std::max(1u, std::min({hardware != 0u ? hardware : 1u, 8u, static_cast<unsigned>(paths.size())}));
    std::vector<std::jthread> pool;
    pool.reserve(count - 1);
    for (unsigned i = 1; i < count; ++i) {
        pool.emplace_back(worker);
    }
    worker();  // the calling thread takes part; the pool joins on destruction
    return digests;
}

// ---- config text parsing (mirror of bench_common.parse_katago_config) -----------------------------
bool IsBlank(const char c) noexcept {
    return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r' || c == '\n';
}

bool IsKeyChar(const char c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

std::string_view Trim(const std::string_view text) noexcept {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && IsBlank(text[begin])) {
        ++begin;
    }
    while (end > begin && IsBlank(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

void SkipPadding(std::string_view& text) noexcept {
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\v' || text[i] == '\f')) {
        ++i;
    }
    text.remove_prefix(i);
}

// float(): decimal text only, so 0x10, inf and nan are rejected exactly like in Python.
bool ParseDecimal(const std::string_view text, double& out) {
    std::string_view body = Trim(text);
    const bool leadingPlus = !body.empty() && body.front() == '+';
    if (leadingPlus || (!body.empty() && body.front() == '-')) {
        body.remove_prefix(1);
    }
    std::size_t i = 0;
    std::size_t digits = 0;
    while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
        ++i;
        ++digits;
    }
    if (i < body.size() && body[i] == '.') {
        ++i;
        while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
            ++i;
            ++digits;
        }
    }
    if (digits == 0) {
        return false;
    }
    if (i < body.size() && (body[i] == 'e' || body[i] == 'E')) {
        std::size_t j = i + 1;
        if (j < body.size() && (body[j] == '+' || body[j] == '-')) {
            ++j;
        }
        const std::size_t exponentStart = j;
        while (j < body.size() && body[j] >= '0' && body[j] <= '9') {
            ++j;
        }
        if (j == exponentStart) {
            return false;
        }
        i = j;
    }
    if (i != body.size()) {
        return false;
    }
    const std::string_view full = Trim(text);
    const char* first = full.data() + (leadingPlus ? 1 : 0);  // from_chars accepts a minus sign only
    const auto parsed = std::from_chars(first, full.data() + full.size(), out);
    return parsed.ec == std::errc() && parsed.ptr == full.data() + full.size();
}

bool ParseBoolText(const std::string& raw, bool& out) {
    std::string lowered(raw.size(), '\0');
    std::transform(raw.begin(), raw.end(), lowered.begin(), [](const unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const std::string_view text = Trim(lowered);
    if (text == "true" || text == "1") {
        out = true;
        return true;
    }
    if (text == "false" || text == "0") {
        out = false;
        return true;
    }
    return false;
}

bool ParseCountText(const std::string& raw, std::uint64_t& out) {
    const std::string_view text = Trim(raw);
    if (text.empty() || !std::all_of(text.begin(), text.end(), [](const char c) { return c >= '0' && c <= '9'; })) {
        return false;
    }
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), out);
    return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
}

constexpr std::array<std::string_view, 11> kRootKeys{
    "schema_version", "freeze_stage", "created_utc", "created_by", "notes", "engine",
    "model",          "platform",     "analysis_config", "solver_config", "manifest_sha256"};
constexpr std::array<std::string_view, 6> kEngineKeys{"name", "version", "backend", "executable_file", "executable_sha256", "source"};
constexpr std::array<std::string_view, 6> kSourceKeys{"kind", "url", "archive_sha256", "git_commit", "git_tag", "build_options"};
constexpr std::array<std::string_view, 5> kModelKeys{"name", "file", "source", "sha256", "bytes"};
constexpr std::array<std::string_view, 14> kPlatformKeys{"os",        "os_version", "arch",         "hostname",     "hardware", "gpu",
                                                         "gpu_driver", "backend_version", "precision", "compiler", "boost_version",
                                                         "vcpkg_triplet", "runtime_dlls", "system_prerequisites"};
constexpr std::array<std::string_view, 5> kLibraryKeys{"name", "version", "sha256", "bytes", "origin"};
constexpr std::array<std::string_view, 15> kAnalysisKeys{
    "file",                          "sha256",           "rules",                          "report_analysis_winrates_as",
    "ignore_pre_root_history",       "ignore_all_history", "max_analysis_threads",         "num_search_threads_per_analysis_thread",
    "nn_max_batch_size",             "engine_process_count", "max_in_flight",               "max_queue",
    "trt_engine_cache_dir",          "precision_param",  "startup_overrides"};
constexpr std::array<std::string_view, 21> kSolverKeys{
    "theta_unconditional_alive",  "theta_unconditional_dead",   "theta_ko_alive",              "theta_ko_dead",
    "theta_dame_neutral",         "probe_stability_max_diff",   "suboptimal_score_gap",        "ko_swing_alpha",
    "closed_roi_margin",          "semi_open_roi_margin_min",   "semi_open_roi_margin_max",    "max_roi_area",
    "komi_alpha",                 "sente_dame_enabled",         "roi_tiebreak_conflict_policy", "max_visits",
    "allow_until_depth",          "override_settings",          "default_budget",             "budget_presets",
    "ko_threat_template_set_version"};
constexpr std::array<std::string_view, 4> kPerQueryKeys{"wideRootNoise", "rootPolicyTemperature", "rootFpuReductionMax",
                                                        "rootNumSymmetriesToSample"};
constexpr std::array<std::string_view, 7> kBudgetKeys{"total_query_budget", "max_focus_queries", "max_tier2_queries",
                                                      "max_fallback_queries", "min_candidate_visits", "tier2_max_plies", "timeout_ms"};
constexpr std::array<std::string_view, 2> kPresetKeys{"regular_total_query_budget", "advanced_total_query_budget"};

// ---- the analysis config the engine will really load ------------------------------------------------
// It must agree with analysis_config: viewpoint, rule set, full-history locks, the mirrors, the
// backend's precision key and the start-up overrides.
void CheckAnalysisConfig(const EngineManifest& manifest, const std::string& configText, Problems& problems) {
    std::map<std::string, std::string> values;
    std::string parseError;
    if (!ParseKataGoConfig(configText, values, parseError)) {
        problems.Add("analysis_config: " + parseError);
        return;
    }
    const EngineAnalysisConfig& locked = manifest.analysis_config;
    const std::string precisionKey = PrecisionKeyFor(manifest.backend);
    const std::array<std::tuple<std::string_view, std::string_view, std::string>, 3> texts{{
        {"rules", "rules", locked.rules},
        {"reportAnalysisWinratesAs", "report_analysis_winrates_as", locked.report_analysis_winrates_as},
        {"cudaUseFP16", "precision_param", locked.precision_param},
    }};
    for (const auto& [key, field, expected] : texts) {
        const std::string name = field == "precision_param" ? precisionKey : std::string(key);
        const auto it = values.find(name);
        if (it == values.end()) {
            problems.Add("analysis_config: " + name + " must be stated explicitly (expected " + Quote(expected) + ")");
        } else if (it->second != expected) {
            problems.Add("analysis_config: " + name + "=" + Quote(it->second) + " but the manifest locks " + std::string(field)
                         + "=" + Quote(expected));
        }
    }
    const std::array<std::pair<std::string_view, bool>, 2> flags{{
        {"ignorePreRootHistory", locked.ignore_pre_root_history},
        {"ignoreAllHistory", locked.ignore_all_history},
    }};
    for (const auto& [key, expected] : flags) {
        const auto it = values.find(std::string(key));
        bool parsed = false;
        const std::string expectedText = expected ? "true" : "false";
        if (it == values.end() || !ParseBoolText(it->second, parsed)) {
            problems.Add("analysis_config: " + std::string(key) + " must be stated explicitly (expected " + expectedText + ")");
        } else if (parsed != expected) {
            problems.Add("analysis_config: " + std::string(key) + "=" + Quote(it->second) + " but the manifest locks " + expectedText);
        }
    }
    const std::array<std::pair<std::string_view, std::uint64_t>, 3> counts{{
        {"numAnalysisThreads", locked.max_analysis_threads},
        {"numSearchThreadsPerAnalysisThread", locked.num_search_threads_per_analysis_thread},
        {"nnMaxBatchSize", locked.nn_max_batch_size},
    }};
    for (const auto& [key, expected] : counts) {
        const auto it = values.find(std::string(key));
        std::uint64_t parsed = 0;
        const std::string expectedText = std::to_string(expected);
        if (it == values.end() || !ParseCountText(it->second, parsed)) {
            problems.Add("analysis_config: " + std::string(key) + " must be stated explicitly (expected " + expectedText + ")");
        } else if (parsed != expected) {
            problems.Add("analysis_config: " + std::string(key) + "=" + Quote(it->second) + " but the manifest locks " + expectedText);
        }
    }
    for (const EngineBackend other : {EngineBackend::kCudaCudnn, EngineBackend::kTensorRT, EngineBackend::kMetal,
                                      EngineBackend::kOpenCLEigen, EngineBackend::kEigen}) {
        const std::string key = PrecisionKeyFor(other);
        if (key != precisionKey && values.count(key) != 0) {
            problems.Add("analysis_config: " + key + " belongs to another backend; this manifest's backend reads " + precisionKey);
        }
    }
    std::map<std::string, double> overrides;
    const auto overrideText = values.find("overrideSettings");
    const std::string empty;
    if (!ParseKataGoOverrideSettings(overrideText == values.end() ? empty : overrideText->second, overrides, parseError)) {
        problems.Add("analysis_config: " + parseError);
        return;
    }
    if (overrides != locked.startup_overrides) {  // std::map compares keys and exact double values
        problems.Add("analysis_config: overrideSettings differ from the manifest's startup_overrides");
    }
}

// "" when the variable is not set.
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

fs::path ResolveEngineRoot(const fs::path& manifestPath, const std::string& executableFile, const fs::path& overrideRoot) {
    if (!overrideRoot.empty()) {
        return overrideRoot;
    }
    const std::string env = EnvironmentVariable("TSUMEGO_ENGINE_ROOT");
    if (!env.empty()) {
        return fs::path(env);
    }
    const fs::path beside = manifestPath.parent_path();
    const fs::path cache = beside.parent_path().parent_path() / ".cache" / "engine";
    for (const fs::path& candidate : {beside, cache}) {
        if (fs::is_regular_file(candidate / "engine" / executableFile)) {
            return candidate;
        }
    }
    return cache;
}

void ReadBudget(const json& object, const std::string_view where, const Document& doc, QueryBudgetConfig& budget) {
    budget.total_query_budget = static_cast<std::uint32_t>(doc.Count(object, where, "total_query_budget", 1, 64));
    budget.max_focus_queries = static_cast<std::uint32_t>(doc.Count(object, where, "max_focus_queries", 0, 64));
    budget.max_tier2_queries = static_cast<std::uint32_t>(doc.Count(object, where, "max_tier2_queries", 0, 64));
    budget.max_fallback_queries = static_cast<std::uint32_t>(doc.Count(object, where, "max_fallback_queries", 0, 64));
    budget.min_candidate_visits = static_cast<std::uint32_t>(doc.Count(object, where, "min_candidate_visits", 1, 100000));
    budget.tier2_max_plies = static_cast<std::uint32_t>(doc.Count(object, where, "tier2_max_plies", 0, 256));
    budget.timeout_ms = static_cast<std::uint32_t>(doc.Count(object, where, "timeout_ms", 1, 3600000));
}

void ReadOverrideSettings(const json& object, const std::string_view where, const Document& doc, KataGoOverrideSettings& settings) {
    settings.wide_root_noise = doc.Real(object, where, "wideRootNoise", 0.0, 1.0);
    settings.root_policy_temperature = doc.NullableReal(object, where, "rootPolicyTemperature", 0.01, 100.0);
    settings.root_fpu_reduction_max = doc.NullableReal(object, where, "rootFpuReductionMax", 0.0, 2.0);
    settings.root_num_symmetries_to_sample = doc.NullableCount(object, where, "rootNumSymmetriesToSample", 1, 1024);
}

void ReadSource(const json& source, EngineSource& info, const Document& doc) {
    constexpr std::string_view where = "engine.source";
    doc.OnlyKeys(source, where, kSourceKeys);
    info.is_release_asset =
        doc.Choice(source, where, "kind", std::array<std::string_view, 2>{"release_asset", "source_build"}) == "release_asset";
    info.url = doc.NullableText(source, where, "url", 2048).value_or("");
    info.archive_sha256 = doc.NullableText(source, where, "archive_sha256", 64);
    if (info.archive_sha256 && !IsSha256(*info.archive_sha256)) {
        doc.Report(std::string(where) + ".archive_sha256 is not a lowercase SHA-256");
    }
    info.git_commit = doc.NullableText(source, where, "git_commit", 64);
    if (info.git_commit && !IsCommit(*info.git_commit)) {
        doc.Report(std::string(where) + ".git_commit is not a full 40-hex commit id");
    }
    info.git_tag = doc.NullableText(source, where, "git_tag", 64);
    if (const auto it = source.find("build_options"); it != source.end() && doc.Need(source, where, "build_options", json::value_t::array)) {
        if (it->size() > 64) {
            doc.Report(std::string(where) + ".build_options has more than 64 entries");
        }
        for (const json& option : *it) {
            if (!option.is_string()) {
                doc.Report(std::string(where) + ".build_options entries must be strings");
            } else if (option.get_ref<const std::string&>().empty() || option.get_ref<const std::string&>().size() > 256) {
                doc.Report(std::string(where) + ".build_options entries must hold 1..256 characters");
            } else {
                info.build_options.push_back(option.get<std::string>());
            }
        }
    }
}

// One pass over the document: fills `manifest` and reports every violation of the schema and of the
// cross-field rules (the C++ mirror of bench_common.check_manifest_semantics).
void ValidateDocument(const json& root, const ManifestLoadOptions& options, EngineManifest& manifest, Problems& problems) {
    if (!root.is_object()) {
        problems.Add("manifest: the document must be a JSON object");
        return;
    }
    const Document doc(problems);
    const std::string version(kEngineVersion);
    doc.OnlyKeys(root, "manifest", kRootKeys);
    if (doc.Count(root, "manifest", "schema_version", 1, 1) != 1) {
        problems.Add("manifest.schema_version must be 1");
    }
    manifest.freeze_stage_pre_blind =
        doc.Choice(root, "manifest", "freeze_stage", std::array<std::string_view, 2>{"engine", "pre_blind"}) == "pre_blind";
    if (options.require_pre_blind && !manifest.freeze_stage_pre_blind) {
        problems.Add("manifest.freeze_stage is \"engine\" but a pre_blind freeze is required");
    }
    manifest.created_utc = doc.Text(root, "manifest", "created_utc", 64);
    if (!IsUtcStamp(manifest.created_utc)) {
        problems.Add("manifest.created_utc is " + Quote(manifest.created_utc));
    }
    manifest.created_by = doc.Text(root, "manifest", "created_by", 128);
    if (const auto it = root.find("notes"); it != root.end()) {
        if (!it->is_string()) {
            problems.Add("manifest.notes has the wrong type");
        } else {
            manifest.notes = it->get<std::string>();
            if (manifest.notes.size() > 4096) {
                problems.Add("manifest.notes is too long");
            }
        }
    }

    const json* engine = doc.Need(root, "manifest", "engine", json::value_t::object);
    const json* model = doc.Need(root, "manifest", "model", json::value_t::object);
    const json* platform = doc.Need(root, "manifest", "platform", json::value_t::object);
    const json* analysis = doc.Need(root, "manifest", "analysis_config", json::value_t::object);
    if (engine == nullptr || model == nullptr || platform == nullptr || analysis == nullptr) {
        return;
    }

    // ---- engine -------------------------------------------------------------------------------
    doc.OnlyKeys(*engine, "engine", kEngineKeys);
    if (doc.Text(*engine, "engine", "name", 16) != "KataGo") {
        problems.Add("engine.name must be \"KataGo\"");
    }
    const std::string engineVersion = doc.Text(*engine, "engine", "version", 16);
    if (engineVersion != version) {
        problems.Add("engine.version is " + Quote(engineVersion) + "; only the locked analysis-protocol baseline " + version
                     + " is supported");
    }
    manifest.engine_version = version;
    const std::string backendText = doc.Choice(*engine, "engine", "backend",
                                               std::array<std::string_view, 5>{"cuda-cudnn", "tensorrt", "opencl-eigen", "metal", "eigen"});
    manifest.backend = BackendFrom(backendText).value_or(EngineBackend::kCudaCudnn);
    manifest.executable_file = doc.Text(*engine, "engine", "executable_file", 256);
    if (!IsName(manifest.executable_file)) {
        problems.Add("engine.executable_file must be a plain file name");
    }
    manifest.executable_sha256 = doc.Text(*engine, "engine", "executable_sha256", 64);
    if (!IsSha256(manifest.executable_sha256)) {
        problems.Add("engine.executable_sha256 is not a lowercase SHA-256");
    }
    if (const json* source = doc.Need(*engine, "engine", "source", json::value_t::object)) {
        ReadSource(*source, manifest.source, doc);
        const EngineSource& info = manifest.source;
        if (info.is_release_asset) {
            const std::string asset = info.url.substr(info.url.rfind('/') + 1);
            if (info.url.find("/download/v" + version + "/") == std::string::npos
                || asset.find("-v" + version + "-") == std::string::npos) {
                problems.Add("engine.source.url must point at the official v" + version + " release asset, got " + Quote(info.url));
            }
            if (!info.archive_sha256) {
                problems.Add("release_asset source requires archive_sha256");
            }
        } else {
            if (!info.git_commit) {
                problems.Add("source_build source requires the full 40-hex git_commit");
            }
            if (info.git_tag.value_or("") != "v" + version) {
                problems.Add("source_build git_tag must be v" + version);
            }
            if (info.build_options.empty()) {
                problems.Add("source_build source requires build_options");
            }
        }
        const bool needsSourceBuild = manifest.backend == EngineBackend::kTensorRT || manifest.backend == EngineBackend::kMetal
            || manifest.backend == EngineBackend::kEigen || manifest.backend == EngineBackend::kOpenCLEigen;
        if (needsSourceBuild && info.is_release_asset) {
            problems.Add(backendText + " backend has no official v" + version + " release asset and must be a source_build");
        }
    }

    // ---- model --------------------------------------------------------------------------------
    doc.OnlyKeys(*model, "model", kModelKeys);
    manifest.model.name = doc.Text(*model, "model", "name", 128);
    if (manifest.model.name != kFrozenModelName) {
        problems.Add("model.name must be the frozen phase-1 weight " + std::string(kFrozenModelName) + ", got "
                     + Quote(manifest.model.name));
    }
    manifest.model.file = doc.Text(*model, "model", "file", 128);
    if (manifest.model.file != manifest.model.name + ".bin.gz") {
        problems.Add("model.file must be <model.name>.bin.gz");
    }
    manifest.model.source = doc.Text(*model, "model", "source", 2048);
    manifest.model.sha256 = doc.Text(*model, "model", "sha256", 64);
    if (!IsSha256(manifest.model.sha256)) {
        problems.Add("model.sha256 is not a lowercase SHA-256");
    }
    manifest.model.bytes = doc.Count(*model, "model", "bytes", 1, std::numeric_limits<std::uint64_t>::max());

    // ---- platform -----------------------------------------------------------------------------
    doc.OnlyKeys(*platform, "platform", kPlatformKeys);
    manifest.platform.os = doc.Choice(*platform, "platform", "os", std::array<std::string_view, 3>{"windows", "linux", "macos"});
    manifest.platform.os_version = doc.NullableText(*platform, "platform", "os_version", 128).value_or("");
    manifest.platform.arch = doc.Choice(*platform, "platform", "arch", std::array<std::string_view, 2>{"x64", "arm64"});
    manifest.platform.hostname = doc.NullableText(*platform, "platform", "hostname", 128);
    manifest.platform.hardware = doc.Text(*platform, "platform", "hardware", 256);
    manifest.platform.gpu = doc.Text(*platform, "platform", "gpu", 256);
    manifest.platform.gpu_driver = doc.Text(*platform, "platform", "gpu_driver", 64, true);
    manifest.platform.backend_version = doc.Text(*platform, "platform", "backend_version", 128);
    const std::string precisionText = doc.Choice(*platform, "platform", "precision",
                                                 std::array<std::string_view, 4>{"fp32", "fp16", "auto", "int8"});
    manifest.platform.precision = PrecisionFrom(precisionText).value_or(EnginePrecision::kAuto);
    manifest.platform.compiler = doc.Text(*platform, "platform", "compiler", 128);
    manifest.platform.boost_version = doc.Text(*platform, "platform", "boost_version", 64);
    if (!IsBoostVersion(manifest.platform.boost_version)) {
        problems.Add("platform.boost_version must look like X.Y.Z, got " + Quote(manifest.platform.boost_version));
    }
    manifest.platform.vcpkg_triplet = doc.Choice(*platform, "platform", "vcpkg_triplet",
                                                 std::array<std::string_view, 3>{"x64-windows", "x64-linux", "arm64-osx"});
    if (manifest.platform.vcpkg_triplet != TripletFor(manifest.platform.os)) {
        problems.Add("platform.vcpkg_triplet must be " + TripletFor(manifest.platform.os) + " on " + manifest.platform.os);
    }
    const std::string expectedExe = manifest.platform.os == "windows" ? "katago.exe" : "katago";
    if (manifest.executable_file != expectedExe) {
        problems.Add("engine.executable_file must be " + expectedExe + " on " + manifest.platform.os);
    }
    if (const json* libraries = doc.Need(*platform, "platform", "runtime_dlls", json::value_t::array)) {
        if (libraries->empty() && manifest.platform.os == "windows") {
            problems.Add("platform.runtime_dlls must not be empty on windows");
        }
        const std::size_t maxLibraries = manifest.platform.os == "macos" ? 128 : 64;
        if (libraries->size() > maxLibraries) {
            problems.Add("platform.runtime_dlls has more than " + std::to_string(maxLibraries) + " entries");
        }
        std::map<std::string, int> seen;
        for (const json& entry : *libraries) {
            if (!entry.is_object()) {
                problems.Add("platform.runtime_dlls entries must be objects");
                continue;
            }
            doc.OnlyKeys(entry, "platform.runtime_dlls[]", kLibraryKeys);
            EngineRuntimeLibrary library;
            library.name = doc.Text(entry, "platform.runtime_dlls[]", "name", 256);
            if (!IsName(library.name)) {
                problems.Add("platform.runtime_dlls[].name must be a plain file name, got " + Quote(library.name));
            }
            library.version = doc.NullableText(entry, "platform.runtime_dlls[]", "version", 64);
            library.sha256 = doc.Text(entry, "platform.runtime_dlls[]", "sha256", 64);
            if (!IsSha256(library.sha256)) {
                problems.Add("platform.runtime_dlls[" + library.name + "].sha256 is not a lowercase SHA-256");
            }
            library.bytes = doc.Count(entry, "platform.runtime_dlls[]", "bytes", 1, std::numeric_limits<std::uint64_t>::max());
            library.origin = doc.Text(entry, "platform.runtime_dlls[]", "origin", 128);
            if (++seen[library.name] > 1) {
                problems.Add("platform.runtime_dlls has duplicate name " + Quote(library.name));
            }
            manifest.platform.runtime_libraries.push_back(std::move(library));
        }
    }
    if (const auto it = platform->find("system_prerequisites"); it != platform->end()) {
        const bool valid = it->is_array() && it->size() <= 64
            && std::all_of(it->begin(), it->end(), [](const json& item) {
                   return item.is_string() && item.get_ref<const std::string&>().size() <= 256;
               });
        if (!valid) {
            problems.Add("platform.system_prerequisites must be a list of up to 64 strings of at most 256 characters");
        } else {
            for (const json& item : *it) {
                manifest.platform.system_prerequisites.push_back(item.get<std::string>());
            }
        }
    }

    // ---- analysis_config ----------------------------------------------------------------------
    doc.OnlyKeys(*analysis, "analysis_config", kAnalysisKeys);
    EngineAnalysisConfig& config = manifest.analysis_config;
    config.file = doc.Text(*analysis, "analysis_config", "file", 1024);
    if (!IsConfigPath(config.file)) {
        problems.Add("analysis_config.file must be a relative path inside the tree (no absolute paths, no '..')");
    }
    config.sha256 = doc.Text(*analysis, "analysis_config", "sha256", 64);
    if (!IsSha256(config.sha256)) {
        problems.Add("analysis_config.sha256 is not a lowercase SHA-256");
    }
    config.rules = doc.Choice(*analysis, "analysis_config", "rules", std::array<std::string_view, 1>{"chinese-ogs"});
    config.report_analysis_winrates_as =
        doc.Choice(*analysis, "analysis_config", "report_analysis_winrates_as", std::array<std::string_view, 1>{"BLACK"});
    config.ignore_pre_root_history = doc.Flag(*analysis, "analysis_config", "ignore_pre_root_history");
    config.ignore_all_history = doc.Flag(*analysis, "analysis_config", "ignore_all_history");
    if (config.ignore_pre_root_history || config.ignore_all_history) {
        problems.Add("analysis_config.ignore_pre_root_history and ignore_all_history must both be false (full-history lock)");
    }
    config.max_analysis_threads = static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "max_analysis_threads", 1, 1024));
    config.num_search_threads_per_analysis_thread =
        static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "num_search_threads_per_analysis_thread", 1, 1024));
    config.nn_max_batch_size = static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "nn_max_batch_size", 1, 4096));
    config.engine_process_count = static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "engine_process_count", 1, 64));
    config.max_in_flight = static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "max_in_flight", 1, 4096));
    config.max_queue = static_cast<std::uint32_t>(doc.Count(*analysis, "analysis_config", "max_queue", 1, 100000));
    config.trt_engine_cache_dir = doc.NullableText(*analysis, "analysis_config", "trt_engine_cache_dir", 1024);
    if (manifest.backend == EngineBackend::kTensorRT && !config.trt_engine_cache_dir) {
        problems.Add("analysis_config.trt_engine_cache_dir is required for the TensorRT backend");
    }
    config.precision_param =
        doc.Choice(*analysis, "analysis_config", "precision_param", std::array<std::string_view, 3>{"auto", "true", "false"});
    const std::string_view precisionOf = config.precision_param == "true" ? "fp16" : config.precision_param == "false" ? "fp32" : "auto";
    if (precisionOf != precisionText) {
        problems.Add("platform.precision must correspond to analysis_config.precision_param (true->fp16, false->fp32, auto->auto)");
    }
    if (const json* overrides = doc.Need(*analysis, "analysis_config", "startup_overrides", json::value_t::object)) {
        if (overrides->size() > 64) {
            problems.Add("analysis_config.startup_overrides has more than 64 keys");
        }
        for (auto it = overrides->begin(); it != overrides->end(); ++it) {
            if (it->is_number() && std::isfinite(it->get<double>())) {
                config.startup_overrides.emplace(it.key(), it->get<double>());
            } else {
                problems.Add("analysis_config.startup_overrides." + it.key() + " must be a finite number");
            }
        }
    }

    // ---- solver_config (second freeze step) ----------------------------------------------------
    const auto solver = root.find("solver_config");
    if (solver == root.end()) {
        if (manifest.freeze_stage_pre_blind) {
            problems.Add("freeze_stage pre_blind requires the complete solver_config");
        }
    } else if (!solver->is_object()) {
        problems.Add("solver_config has the wrong type");
    } else {
        constexpr std::string_view where = "solver_config";
        doc.OnlyKeys(*solver, where, kSolverKeys);
        SolverConfig solverConfig;
        solverConfig.theta_unconditional_alive = doc.Real(*solver, where, "theta_unconditional_alive", 0.001, 1.0);
        solverConfig.theta_unconditional_dead = doc.Real(*solver, where, "theta_unconditional_dead", -1.0, -0.001);
        solverConfig.theta_ko_alive = doc.Real(*solver, where, "theta_ko_alive", 0.001, 1.0);
        solverConfig.theta_ko_dead = doc.Real(*solver, where, "theta_ko_dead", -1.0, -0.001);
        solverConfig.theta_dame_neutral = doc.Real(*solver, where, "theta_dame_neutral", 0.001, 1.0);
        solverConfig.probe_stability_max_diff = doc.Real(*solver, where, "probe_stability_max_diff", 0.0, 1.0);
        solverConfig.suboptimal_score_gap = doc.Real(*solver, where, "suboptimal_score_gap", 0.0, 1000.0);
        solverConfig.ko_swing_alpha = doc.Real(*solver, where, "ko_swing_alpha", 1.0, 100.0);
        solverConfig.closed_roi_margin = static_cast<std::uint8_t>(doc.Count(*solver, where, "closed_roi_margin", 0, 18));
        solverConfig.semi_open_roi_margin_min =
            static_cast<std::uint8_t>(doc.Count(*solver, where, "semi_open_roi_margin_min", 0, 18));
        solverConfig.semi_open_roi_margin_max =
            static_cast<std::uint8_t>(doc.Count(*solver, where, "semi_open_roi_margin_max", 0, 18));
        manifest.framing.max_roi_area = static_cast<std::uint32_t>(doc.Count(*solver, where, "max_roi_area", 4, 361));
        manifest.framing.komi_alpha = doc.Real(*solver, where, "komi_alpha", 0.0, 1.0);
        solverConfig.enable_neutral_sente_dame_test = doc.Flag(*solver, where, "sente_dame_enabled");
        solverConfig.roi_tiebreak_conflict_policy =
            doc.Choice(*solver, where, "roi_tiebreak_conflict_policy",
                       std::array<std::string_view, 2>{"kUseMean", "kSkipScoreKeyOnConflict"}) == "kUseMean"
                ? RoiTiebreakConflictPolicy::kUseMean
                : RoiTiebreakConflictPolicy::kSkipScoreKeyOnConflict;
        solverConfig.default_max_visits = static_cast<std::uint32_t>(doc.Count(*solver, where, "max_visits", 1, 1000000));
        solverConfig.allow_until_depth =
            static_cast<std::uint32_t>(doc.Count(*solver, where, "allow_until_depth", kUntilDepth, kUntilDepth));
        if (const json* perQuery = doc.Need(*solver, where, "override_settings", json::value_t::object)) {
            doc.OnlyKeys(*perQuery, "solver_config.override_settings", kPerQueryKeys);
            ReadOverrideSettings(*perQuery, "solver_config.override_settings", doc, manifest.override_settings);
        }
        if (const json* budget = doc.Need(*solver, where, "default_budget", json::value_t::object)) {
            doc.OnlyKeys(*budget, "solver_config.default_budget", kBudgetKeys);
            ReadBudget(*budget, "solver_config.default_budget", doc, solverConfig.default_budget);
        }
        if (const json* presets = doc.Need(*solver, where, "budget_presets", json::value_t::object)) {
            doc.OnlyKeys(*presets, "solver_config.budget_presets", kPresetKeys);
            manifest.budget_presets.regular_total_query_budget =
                static_cast<std::uint32_t>(doc.Count(*presets, "solver_config.budget_presets", "regular_total_query_budget", 32, 32));
            manifest.budget_presets.advanced_total_query_budget =
                static_cast<std::uint32_t>(doc.Count(*presets, "solver_config.budget_presets", "advanced_total_query_budget", 64, 64));
        }
        manifest.ko_threat_template_set_version = doc.Text(*solver, where, "ko_threat_template_set_version", 128);
        if (solverConfig.theta_ko_alive > solverConfig.theta_unconditional_alive) {
            problems.Add("solver_config.theta_ko_alive must not exceed theta_unconditional_alive");
        }
        if (solverConfig.theta_ko_dead < solverConfig.theta_unconditional_dead) {
            problems.Add("solver_config.theta_ko_dead must not be below theta_unconditional_dead");
        }
        if (solverConfig.semi_open_roi_margin_min > solverConfig.semi_open_roi_margin_max) {
            problems.Add("solver_config.semi_open_roi_margin_min must not exceed semi_open_roi_margin_max");
        }
        if (solverConfig.default_budget.min_candidate_visits > solverConfig.default_max_visits) {
            problems.Add("solver_config.default_budget.min_candidate_visits must not exceed max_visits");
        }
        if (solverConfig.default_budget.total_query_budget > manifest.budget_presets.advanced_total_query_budget) {
            problems.Add("solver_config.default_budget.total_query_budget must not exceed the advanced preset");
        }
        if (manifest.budget_presets.regular_total_query_budget > manifest.budget_presets.advanced_total_query_budget) {
            problems.Add("solver_config.budget_presets.regular_total_query_budget must not exceed the advanced preset");
        }
        manifest.solver_config = solverConfig;
    }

    // ---- self hash ----------------------------------------------------------------------------
    manifest.manifest_sha256 = doc.Text(root, "manifest", "manifest_sha256", 64);
    json body = root;
    body.erase("manifest_sha256");
    std::string canonical;
    if (!CanonicalJsonText(body, canonical)) {
        problems.Add("manifest holds a non-finite number");
    } else if (!IsSha256(manifest.manifest_sha256)) {
        problems.Add("manifest.manifest_sha256 is not a lowercase SHA-256");
    } else if (Sha256Bytes(canonical) != manifest.manifest_sha256) {
        problems.Add("manifest_sha256 does not match the recomputed self hash");
    }
}

} // namespace

// ---- public parsing helpers ---------------------------------------------------------------------
std::string PrecisionKeyFor(const EngineBackend backend) {
    switch (backend) {
    case EngineBackend::kCudaCudnn:
        return "cudaUseFP16";
    case EngineBackend::kTensorRT:
        return "trtUseFP16";
    case EngineBackend::kMetal:
        return "metalUseFP16";
    case EngineBackend::kOpenCLEigen:
        return "openclUseFP16";
    case EngineBackend::kEigen:
        break;
    }
    return "eigenUseFP16";
}

std::string Sha256File(const fs::path& path) {
    return HashOne(path);
}

bool ParseKataGoConfig(const std::string& text, std::map<std::string, std::string>& out, std::string& error) {
    out.clear();
    const std::string_view whole(text);
    std::size_t lineNo = 0;
    std::size_t begin = 0;
    while (true) {
        const std::size_t end = whole.find('\n', begin);
        const std::string_view line = Trim(whole.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin));
        ++lineNo;
        const auto fail = [&](const std::string& why) {
            error = "line " + std::to_string(lineNo) + ": " + why;
            return false;
        };
        if (!line.empty() && line.front() != '#') {
            if (line.front() == '@') {
                return fail("@include directives are not allowed in frozen configs");
            }
            std::size_t i = 0;
            while (i < line.size() && IsKeyChar(line[i])) {
                ++i;
            }
            std::string_view rest = line.substr(i);
            SkipPadding(rest);
            if (!rest.empty() && rest.front() == '=') {
                rest.remove_prefix(1);
                SkipPadding(rest);
            }
            const std::string key(line.substr(0, i));
            if (i == 0 || rest.empty()) {
                return fail(i == 0 ? "cannot parse key/value pair" : "key " + Quote(key) + " has no value");
            }
            std::string value;
            if (rest.front() == '"') {
                bool closed = false;
                for (std::size_t j = 1; j < rest.size(); ++j) {
                    if (rest[j] == '\\') {
                        if (j + 1 >= rest.size()) {
                            return fail("dangling backslash");
                        }
                        value.push_back(rest[j + 1]);
                        ++j;
                    } else if (rest[j] == '"') {
                        closed = true;
                        const std::string_view remainder = Trim(rest.substr(j + 1));
                        if (!remainder.empty() && remainder.front() != '#') {
                            return fail("malformed quoted value");
                        }
                        break;
                    } else {
                        value.push_back(rest[j]);
                    }
                }
                if (!closed) {
                    return fail("malformed quoted value");
                }
            } else {
                const std::size_t comment = rest.find('#');
                const std::string_view plain = Trim(comment == std::string_view::npos ? rest : rest.substr(0, comment));
                if (plain.empty()) {
                    return fail("key " + Quote(key) + " has no value");
                }
                value.assign(plain);
            }
            if (!out.emplace(key, value).second) {
                return fail("duplicate key " + Quote(key));
            }
        }
        if (end == std::string_view::npos) {
            return true;
        }
        begin = end + 1;
    }
}

bool ParseKataGoOverrideSettings(const std::string& text, std::map<std::string, double>& out, std::string& error) {
    out.clear();
    const std::string_view whole(text);
    std::size_t begin = 0;
    while (true) {
        const std::size_t end = whole.find(',', begin);
        const std::string_view part = Trim(whole.substr(begin, end == std::string_view::npos ? std::string_view::npos : end - begin));
        if (!part.empty()) {
            const std::size_t equals = part.find('=');
            double number = 0.0;
            const bool numeric = equals != std::string_view::npos && ParseDecimal(part.substr(equals + 1), number);
            if (!numeric) {
                error = "overrideSettings entry " + Quote(part)
                    + (equals == std::string_view::npos ? " has no '='" : " is not numeric");
                return false;
            }
            out.emplace(std::string(Trim(part.substr(0, equals))), number);
        }
        if (end == std::string_view::npos) {
            return true;
        }
        begin = end + 1;
    }
}

Expected<EngineManifest, EngineError> LoadEngineManifest(const fs::path& manifestPath, const ManifestLoadOptions& options) {
    const auto raw = ReadText(manifestPath);
    if (!raw) {
        return tl::unexpected(ProtocolError("cannot read the engine manifest " + PathText(manifestPath)));
    }
    json root;
    try {
        root = json::parse(*raw);
    } catch (const json::exception& exc) {
        return tl::unexpected(ProtocolError(PathText(manifestPath) + " is not valid JSON: " + exc.what()));
    }
    EngineManifest manifest;
    Problems problems;
    try {
        manifest.path = fs::absolute(manifestPath).lexically_normal();
    } catch (const fs::filesystem_error& exc) {
        return tl::unexpected(ProtocolError(std::string("cannot resolve the manifest path: ") + exc.what()));
    }
    ValidateDocument(root, options, manifest, problems);
    if (!problems.Empty()) {
        return tl::unexpected(ProtocolError(PathText(manifest.path.filename()) + ": " + problems.Join()));
    }
    manifest.engine_root = ResolveEngineRoot(manifest.path, manifest.executable_file, options.engine_root);
    manifest.executable_path = manifest.engine_root / "engine" / manifest.executable_file;
    manifest.model_path = manifest.engine_root / "model" / manifest.model.file;
    manifest.analysis_config_path = manifest.path.parent_path() / manifest.analysis_config.file;
    if (options.verification == ManifestVerification::kIdentity) {
        return manifest;
    }

    struct Target {
        std::string label;
        fs::path path;
        std::string expected;
    };
    std::vector<Target> targets;
    targets.push_back({"engine.executable", manifest.executable_path, manifest.executable_sha256});
    targets.push_back({"model", manifest.model_path, manifest.model.sha256});
    targets.push_back({"analysis_config", manifest.analysis_config_path, manifest.analysis_config.sha256});
    if (options.verification == ManifestVerification::kFull) {
        for (const EngineRuntimeLibrary& library : manifest.platform.runtime_libraries) {
            targets.push_back({"runtime_dll:" + library.name, manifest.engine_root / "engine" / library.name, library.sha256});
        }
    }
    std::vector<fs::path> paths;
    std::error_code ioError;
    for (const Target& target : targets) {
        if (!fs::is_regular_file(target.path, ioError)) {
            return tl::unexpected(ProtocolError(target.label + ": file not found: " + PathText(target.path)));
        }
        paths.push_back(target.path);
    }
    const std::vector<std::string> digests = HashFiles(paths);
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (digests[i].empty()) {
            return tl::unexpected(ProtocolError(targets[i].label + ": cannot read " + PathText(paths[i])));
        }
        if (digests[i] != targets[i].expected) {
            return tl::unexpected(ProtocolError(targets[i].label + ": SHA-256 mismatch for " + PathText(paths[i].filename())
                                                + ": manifest " + targets[i].expected + ", file " + digests[i]));
        }
    }
    const auto modelBytes = fs::file_size(manifest.model_path, ioError);
    if (ioError) {
        return tl::unexpected(ProtocolError("model: cannot read " + PathText(manifest.model_path)));
    }
    if (modelBytes != manifest.model.bytes) {
        return tl::unexpected(ProtocolError("model: size " + std::to_string(modelBytes) + " differs from manifest "
                                            + std::to_string(manifest.model.bytes)));
    }
    const auto configText = ReadText(manifest.analysis_config_path);
    if (!configText) {
        return tl::unexpected(ProtocolError("analysis_config: cannot read " + PathText(manifest.analysis_config_path)));
    }
    Problems configProblems;
    CheckAnalysisConfig(manifest, *configText, configProblems);
    if (!configProblems.Empty()) {
        return tl::unexpected(ProtocolError("analysis_config " + PathText(manifest.analysis_config_path) + ": " + configProblems.Join()));
    }
    return manifest;
}

} // namespace tsumego::v1
