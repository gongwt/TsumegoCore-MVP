#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "tsumego/v1/engine_client.hpp"
#include "tsumego/v1/solver_config.hpp"

namespace tsumego::v1 {

// T3.1：engine_manifest.<os>.json 的独立复核器（bench/schemas/engine_manifest.schema.json 与
// bench/scripts/manifest_tool.py 的 C++ 镜像）。清单只记录身份；路径按 --engine-root /
// $TSUMEGO_ENGINE_ROOT 约定解析。任何版本、哈希、锁项不符都归为 EngineErrorCode::kProtocolError。

enum class EngineBackend : uint8_t {
    kCudaCudnn   = 0,
    kTensorRT    = 1,
    kOpenCLEigen = 2,
    kMetal       = 3,
    kEigen       = 4
};

enum class EnginePrecision : uint8_t {
    kFp32 = 0,
    kFp16 = 1,
    kAuto = 2,
    kInt8 = 3
};

struct EngineRuntimeLibrary {
    std::string name;                        // <engine-root>/engine/<name>
    std::optional<std::string> version;
    std::string sha256;
    std::uint64_t bytes = 0;
    std::string origin;                      // 来源归档/包名
};

struct EngineSource {
    bool is_release_asset = true;
    std::string url;                        // release_asset 时必填
    std::optional<std::string> archive_sha256;
    std::optional<std::string> git_commit;  // source_build 时为完整 40 位提交
    std::optional<std::string> git_tag;
    std::vector<std::string> build_options;
};

struct EngineAnalysisConfig {
    std::string file;                        // 相对清单所在目录
    std::string sha256;
    std::string rules;                       // "chinese-ogs"
    std::string report_analysis_winrates_as; // "BLACK"
    bool ignore_pre_root_history = false;    // 完整历史设置：恒为 false
    bool ignore_all_history = false;
    std::uint32_t max_analysis_threads = 0;
    std::uint32_t num_search_threads_per_analysis_thread = 0;
    std::uint32_t nn_max_batch_size = 0;
    std::uint32_t engine_process_count = 0;  // 守护池大小
    std::uint32_t max_in_flight = 0;         // 客户端最大在途
    std::uint32_t max_queue = 0;             // 客户端排队上限
    std::optional<std::string> trt_engine_cache_dir;
    std::string precision_param;             // auto / true / false
    std::map<std::string, double> startup_overrides;  // 启动覆盖项（overrideSettings 实际内容）
};

struct EngineModel {
    std::string name;
    std::string file;                        // <engine-root>/model/<file>
    std::string source;
    std::string sha256;
    std::uint64_t bytes = 0;
};

struct EnginePlatform {
    std::string os;                          // windows / linux / macos
    std::string os_version;
    std::string arch;                        // x64 / arm64
    std::string hardware;
    std::string gpu;
    std::string gpu_driver;
    std::string backend_version;
    EnginePrecision precision = EnginePrecision::kAuto;
    std::string compiler;
    std::string boost_version;
    std::string vcpkg_triplet;
    std::vector<EngineRuntimeLibrary> runtime_libraries;
    std::vector<std::string> system_prerequisites;
    std::optional<std::string> hostname;
};

// 清单 solver_config 里的两项构框参数。名字带 EngineManifest：tsumego::v1::FramingConfig 是构框模块的完整
// 配置（framing/tsumego_framer.hpp），两者曾在同一命名空间同名，同时包含引擎与求解器头文件的翻译单元因此
// 无法编译。
struct EngineManifestFramingConfig {
    std::uint32_t max_roi_area = 64;
    double komi_alpha = 0.55;
};

struct BudgetPresets {
    std::uint32_t regular_total_query_budget = 32;
    std::uint32_t advanced_total_query_budget = 64;
};

struct EngineManifest {
    std::filesystem::path path;              // 清单文件
    std::string manifest_sha256;
    bool freeze_stage_pre_blind = false;
    std::string created_utc;
    std::string created_by;
    std::string notes;
    std::string engine_version;              // "1.18.2"
    EngineBackend backend = EngineBackend::kCudaCudnn;
    std::string executable_file;             // 文件名
    std::string executable_sha256;
    EngineSource source;
    EngineModel model;
    EnginePlatform platform;
    EngineAnalysisConfig analysis_config;
    // freeze_stage = pre_blind 时存在：完整求解与构框配置。
    std::optional<SolverConfig> solver_config;
    EngineManifestFramingConfig framing;
    KataGoOverrideSettings override_settings;  // solver_config.override_settings
    std::string ko_threat_template_set_version;
    BudgetPresets budget_presets;

    // 解析后的实际位置（清单本身不含绝对路径）。
    std::filesystem::path engine_root;
    std::filesystem::path executable_path;
    std::filesystem::path model_path;
    std::filesystem::path analysis_config_path;
};

// 复核范围。picosha2 是逐字节实现，哈希耗时随文件体积线性增长，且单个文件无法并行。本机
// （权重 98 MB + 引擎 21 MB，运行时库 25 个约 1.8 GB）实测：Release 下 kCore 约 1 s、kFull 约 6 s；
// Debug 构建慢约 40 倍，kCore 约 40 s、kFull 约 15 分钟。
enum class ManifestVerification : std::uint8_t {
    kIdentity = 0,  // 只复核清单文档（结构、锁项、自哈希）：不读引擎文件，毫秒级
    kCore    = 1,   // + 引擎二进制、权重、分析配置的 SHA-256 与配置锁项（T3.1 判据范围）
    kFull    = 2    // + 每个运行时库的 SHA-256（安装验收 / 发布前复核）
};

struct ManifestLoadOptions {
    std::filesystem::path engine_root;  // 默认：$TSUMEGO_ENGINE_ROOT，否则清单所在目录或 <repo>/.cache/engine
    // 默认 kCore：凡是会启动引擎的调用方（Debug 与 Release 相同）不传参即满足“哈希篡改时启动拒跑”；
    // 只读取清单或固定回放、不启动引擎的调用方显式降到 kIdentity；安装验收与发布前复核显式升到 kFull。
    ManifestVerification verification = ManifestVerification::kCore;
    bool require_pre_blind = false;     // 只接受 freeze_stage = pre_blind（盲测前冻结）
};

/// 加载并复核 engine_manifest.json。失败一律返回 EngineErrorCode::kProtocolError，message 说明
/// 第一个不符项（文件、清单值、实际值）。
[[nodiscard]] Expected<EngineManifest, EngineError> LoadEngineManifest(
    const std::filesystem::path& manifest_path, const ManifestLoadOptions& options = {});

/// 文件 SHA-256（十六进制小写）。picosha2 分块计算；无法读取时返回空串。
[[nodiscard]] std::string Sha256File(const std::filesystem::path& path);

/// KataGo v1.18.2 分析配置的扁平 key = value 解析（与 bench_common.parse_katago_config 同规则）。
/// 返回 false 表示配置文本本身不合法（重复键、无法解析、@include、缺值）。
[[nodiscard]] bool ParseKataGoConfig(const std::string& text, std::map<std::string, std::string>& out,
                                     std::string& error);

/// 每查询覆盖项 `k1 = v1, k2 = v2` 的解析结果（与 bench_common.parse_katago_override_settings 同规则）。
[[nodiscard]] bool ParseKataGoOverrideSettings(const std::string& text, std::map<std::string, double>& out,
                                               std::string& error);

/// 当前后端读取的精度键：cudaUseFP16 / trtUseFP16 / metalUseFP16 / eigenUseFP16 / openclUseFP16。
[[nodiscard]] std::string PrecisionKeyFor(EngineBackend backend);

} // namespace tsumego::v1
