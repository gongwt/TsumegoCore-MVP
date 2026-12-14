#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "engine/manifest_loader.hpp"
#include "tsumego/v1/engine_client.hpp"

namespace tsumego::v1 {

// T3.3：KataGo v1.18.2 守护池客户端的启动选项。
struct KataGoClientOptions {
    std::filesystem::path executable;      // 引擎可执行文件
    std::vector<std::string> arguments;    // 可执行文件之后的完整参数（analysis -config <cfg> -model <model>）
    std::filesystem::path working_directory;  // 默认：可执行文件所在目录（动态库所在处）

    // 启动握手：引擎在 stderr 上打印版本行、配置块和就绪行，全部核对通过后才放行请求。
    std::string expected_version = "1.18.2";   // 必须出现 "KataGo v<expected_version>"；空串则不核对版本
    std::string ready_marker = "Started, ready to begin handling requests";
    std::vector<std::string> required_config_lines = {  // 就绪前必须在配置块中逐行出现
        "reportAnalysisWinratesAs = BLACK",
        "ignorePreRootHistory = false",
        "ignoreAllHistory = false",
    };

    std::uint32_t process_count = 1;            // 守护池大小（清单 analysis_config.engine_process_count）
    std::uint32_t max_in_flight = 2;            // 已写入引擎、尚未收尾的请求总数上限（max_in_flight）
    std::uint32_t max_queue = 64;               // 等待空闲槽位的排队上限（max_queue）；超出立即拒收
    std::uint32_t analysis_slots_per_process = 2;  // 每个引擎进程同时分析的请求数（max_analysis_threads）

    std::chrono::milliseconds queue_timeout{5000};        // 排队等待槽位的上限，超时 kQueueBackpressureTimeout
    std::chrono::milliseconds cancel_drain_timeout{1000}; // 发出 terminate 到收到终包的上限，超时 kCancelTimeout
    std::chrono::milliseconds startup_timeout{600000};    // 启动握手（含 TRT engine cache 预热）的上限
    std::chrono::milliseconds shutdown_grace{3000};       // 关闭时关闭 stdin 后等待引擎自行退出的时间

    // 每个新启动的引擎进程在放行正式请求前先完成这一查询并丢弃结果：TensorRT 后端借此先建好 engine
    // cache。预热不计入请求与延迟样本，预热失败视为该进程启动失败。KataGoClientOptionsFromManifest 为
    // TensorRT 后端（backend = tensorrt）自动设置一条 8 次访问的空盘预热查询。
    std::optional<KataGoQuery> warmup_query;
    // 空闲（无在途请求）持续该时长后向每个引擎发送 clear_cache；0 表示不发送。
    std::chrono::milliseconds idle_clear_cache_interval{0};
};

// 供 T3.4 / T5 披露的运行统计。延迟样本只收正常收尾的请求：因进程故障、取消超时收尾的请求不计入
// 正常停算样本（计入 stop_samples_excluded）。
struct KataGoClientStats {
    std::uint64_t requests_completed = 0;       // 以结果收尾（含 was_cancelled；预热查询不计入）
    std::uint64_t requests_cancelled = 0;       // 其中 was_cancelled = true
    std::uint64_t requests_failed = 0;          // 以 EngineError 收尾（预热失败算启动失败，不计入）
    std::uint64_t requests_refused = 0;         // 发送前就被拒（查询本身不合法）
    std::uint64_t backpressure_rejections = 0;  // 提交时队列已满
    std::uint64_t queue_timeouts = 0;           // 排队超时
    std::uint64_t requests_abandoned = 0;       // 调用方在收尾前停止等待
    std::uint64_t engine_errors_with_id = 0;    // 引擎的带 ID error
    std::uint64_t unattributed_errors = 0;      // 引擎的无 ID error，按进程代次故障结清
    std::uint64_t rules_warnings = 0;           // 规则替换告警
    std::uint64_t drained_packages_discarded = 0;  // 作废查询排空到的终包
    std::uint64_t stale_lines_dropped = 0;      // 已收尾请求或旧代次的回包、无主 ID 的回包
    std::uint64_t interim_reports = 0;          // isDuringSearch = true 的中间报告
    std::uint64_t control_echoes = 0;
    std::uint64_t cancel_timeouts = 0;
    std::uint64_t generations_started = 0;      // 引擎进程启动次数
    std::uint64_t generation_faults = 0;
    std::uint64_t warmups_completed = 0;
    std::size_t in_flight_peak = 0;
    std::size_t queue_peak = 0;
    std::size_t in_flight = 0;                  // 当前在途数
    std::size_t queued = 0;                     // 当前排队数
    std::size_t process_count = 0;              // 当前存活且可用的引擎进程数
    std::uint64_t dispatch_delays_ms_count = 0; // stop 请求 → terminate 写入 stdin
    std::uint64_t stop_confirm_delays_ms_count = 0;  // terminate 写入 → 原查询终包到达（不含本机解析时间）
    double dispatch_delays_ms_p95 = 0.0;
    double stop_confirm_delays_ms_p95 = 0.0;
    std::uint64_t stop_samples_excluded = 0;
    // T3.4：同一批样本的最大值。派发门禁（< 5 ms）对每个样本成立，分位数看不出单个越界样本。
    double dispatch_delays_ms_max = 0.0;
    double stop_confirm_delays_ms_max = 0.0;
    // T3.4：停算确认的后两段，与 stop_confirm 取自同一条请求、逐请求求差。“终包到达”是整行读完的时刻；
    // 之后是本机解析、投递和调用方协程恢复，不是引擎的确认，但属于调用方实际等到的时间。
    std::uint64_t stop_handover_delays_ms_count = 0;  // 终包整行读完 → 调用方协程恢复（解析与投递）
    double stop_handover_delays_ms_p95 = 0.0;
    double stop_handover_delays_ms_max = 0.0;
    std::uint64_t stop_to_caller_delays_ms_count = 0;  // terminate 写入 → 调用方协程恢复（以上两段之和）
    double stop_to_caller_delays_ms_p95 = 0.0;
    double stop_to_caller_delays_ms_max = 0.0;
};

// IKataGoClient 的 v1.18.2 实现：Boost.Process v2 + Asio 守护池。
//
// 线程模型：引擎的管道读写、请求表、FIFO 写队列和全部状态只在一条内部 strand 上被访问，由客户端
// 自己的引擎线程驱动；async_analyze 可以从任何执行器上 co_await，调用方协程在它自己的执行器上恢复。
//
// 请求：调用方给的 query_id 允许重复，上线路径 ID 另行编号并带上进程代次，旧代次的迟到回包找不到
// 任何请求。控制请求的 ID 与分析 ID 不同前缀，永不冲突。
//
// 取消（std::stop_token）：回调只投递取消。排队中的请求直接以 was_cancelled 收尾；已发出的请求写入
// terminate，回显只记收悉，直到原 (id, turnNumber) 的 isDuringSearch = false 终包（含 noResults = true）
// 才以 was_cancelled = true 的结果收尾，每个请求只收尾一次。调用方若在收尾前停止等待，客户端同样
// 发 terminate 回收引擎算力。
//
// 停算延迟（KataGoResult::cancel_timing）：已发出的请求被取消后，它的结果带两段逐请求的延迟——
// request_stop() 至 terminate 完整写入引擎 stdin、terminate 写入至原查询终包整行读完——与下面的聚合
// 统计取自同样的三个时刻、同两个时间差。三个时刻缺任何一个（排队期间取消、终包先于 terminate 写完即
// 到达、完成之后才取消）时为空，不以零代替；以 EngineError 收尾的请求没有结果可带。
//
// 错误：查询不合法在发送前以 kProtocolError 拒绝；队列已满或排队超时为 kQueueBackpressureTimeout；
// 规则替换告警为 kRulesOverridden（带 actual_rules），该查询的后续终包排空后丢弃；带 ID 的引擎 error
// 归属原请求（kProtocolError）；无 ID 的 error 结清该进程代次全部在途请求，随后热重启该进程，排队
// 中的请求不受影响；子进程退出、写失败、行解析失败分别以 kProcessCrashed / kWriteFailed / kReadFailed
// 回收该代在途请求并热重启；取消排空超时为 kCancelTimeout，并重启该进程。
class KataGoClient final : public IKataGoClient {
public:
    // 启动全部引擎进程并完成启动握手。任何进程启动失败（无法创建、就绪前退出、启动超时）为
    // kProcessCrashed；版本或配置锁项不符为 kProtocolError。message 带引擎 stderr 的末尾若干行。
    static Expected<std::unique_ptr<KataGoClient>, EngineError> Create(KataGoClientOptions options);
    ~KataGoClient() override;

    KataGoClient(const KataGoClient&) = delete;
    KataGoClient& operator=(const KataGoClient&) = delete;

    boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(const KataGoQuery& query,
                                                                              std::stop_token stop) override;

    // 统计快照与当前引擎进程号，可从任意线程调用。
    [[nodiscard]] KataGoClientStats Stats() const;
    [[nodiscard]] std::vector<std::uint64_t> ProcessIds() const;

private:
    struct Core;
    explicit KataGoClient(std::shared_ptr<Core> core);
    std::shared_ptr<Core> core_;
    std::jthread thread_;  // 引擎线程：驱动内部 strand 上的全部引擎 I/O
};

// 由已加载并复核过的清单生成真实引擎的启动选项。清单复核本身由调用方用 LoadEngineManifest 完成
//（默认 kCore：二进制、权重或配置的哈希不符即拒跑），或直接用下面的 OpenKataGoClient。
[[nodiscard]] Expected<KataGoClientOptions, EngineError> KataGoClientOptionsFromManifest(const EngineManifest& manifest);

// 启动前至少执行 kCore 复核；显式指定 kFull 时一并校验运行库。
[[nodiscard]] Expected<std::unique_ptr<KataGoClient>, EngineError> OpenKataGoClient(
    const std::filesystem::path& manifest_path, const ManifestLoadOptions& load_options = {});

} // namespace tsumego::v1
