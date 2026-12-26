#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

// ----------------以下为 Phase 1 内部 KataGo v1.18.2 客户端契约 ----------------

struct KataGoOverrideSettings {
    double wide_root_noise = 0.08;
    std::optional<double> root_policy_temperature;
    std::optional<double> root_fpu_reduction_max;
    std::optional<uint32_t> root_num_symmetries_to_sample;
};

struct KataGoQuery {
    std::string query_id;
    std::string rules = "chinese-ogs";          // 锁定 AREA + KO_POSITIONAL
    BoardState initial_framed_board;            // 固定初始死活框盘面（kGameHistory 时为通过加框重放核验的 framed_history_base_board）
    std::vector<ColoredMove> moves;             // 仅用于 kSetupPosition(展开路径) 或双重核验通过的 kGameHistory(pre_moves + 展开路径)；v1.18.2 无 initialKoPoint 字段
    Color initial_player = Color::kBlack;       // KataGo initialPlayer：初始摆子盘的轮走方；moves 的颜色须自 initial_player 起逐手交替（含 pass）
    Color defender_color = Color::kBlack;       // 题目目标的守方颜色，供适配器将 BLACK 视角归一化为守方视角
    float calibrated_komi = 0.0f;               // 针对本探针盘独立计算，0.5 步长对齐，范围 [-400, +400]
    uint32_t max_visits = 800;
    bool include_ownership = true;
    bool include_moves_ownership = true;
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> allow_moves_black;  // ROI ∪ 黑方发起／兑现及应答白方劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    std::vector<MoveOrPass> allow_moves_white;  // ROI ∪ 白方发起／兑现及应答黑方劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    uint32_t allow_until_depth = 1000000000U;   // v1.18.2 协议上限，每次查询均设置，覆盖探针整个搜索深度
};

struct MoveEvalInfo {
    MoveOrPass move;
    uint32_t visits = 0;
    double winrate_defender = 0.0;              // Adapter 基于 BLACK 视角及 defender_color 归一化为防守方视角
    double score_lead_defender = 0.0;
    double policy_prior = 0.0;
    std::vector<MoveOrPass> pv;
    std::optional<std::array<float, 361>> ownership_defender;
};

// 一条已发出的查询被取消时的两段停算延迟（毫秒），取自同一次请求；与 KataGoClientStats 聚合统计计入的是
// 同两个时间差。cancel_dispatch_ms：request_stop() 至 terminate 完整写入引擎 stdin；stop_confirm_ms：
// terminate 写入至原查询正确 turnNumber 的终包整行读完（不含本机解析）。
struct KataGoCancelTiming {
    double cancel_dispatch_ms = 0.0;
    double stop_confirm_ms = 0.0;
};

struct KataGoResult {
    uint32_t root_visits = 0;                   // 来自 KataGo rootInfo.visits（补查单步子查询时直接绑定为该候选 m 在探针 p 上的实际 visits）
    double root_winrate_defender = 0.0;
    double root_score_lead_defender = 0.0;
    std::optional<std::array<float, 361>> root_ownership_defender; // 来自顶层 ownership；提前终止或缺失时为 nullopt
    std::vector<MoveEvalInfo> move_infos;
    bool no_results = false;                    // KataGo 返回 noResults=true（含合法取消提前终止）
    bool was_cancelled = false;                 // 本次查询由 std::stop_token 取消并以终包收尾
    // 仅当本请求经 stop_token 取消、terminate 已完整写入、且原查询终包已到达时存在：排队期间取消、终包先于
    // terminate 写完即到达、完成之后才取消时为空；取消排空超时与进程故障以 EngineError 收尾，不返回结果。
    std::optional<KataGoCancelTiming> cancel_timing;
    // SubmitOnStrand 入队至 SendTo 离队派发（或入队态取消/超时）的单调时钟耗时（毫秒）；
    // 未排队即刻派发记 0；入队前拒收或模拟客户端未上报时保持 nullopt。
    std::optional<uint32_t> queue_ms = std::nullopt;
};

enum class EngineErrorCode : uint8_t {
    kRulesOverridden          = 1, // KataGo 发出 rules 替换警告，作废本查询与该题引擎路径
    kProcessCrashed           = 2, // 子进程异常退出或看门狗触发重启
    kWriteFailed              = 3, // 管道写入失败
    kReadFailed               = 4, // 管道读取或 JSON 解析失败
    kCancelTimeout            = 5, // 发送 terminate 后 Draining 超时
    kQueueBackpressureTimeout = 6, // 在途排队超时
    kProtocolError            = 7  // 启动握手 / Manifest 校验 / 协议字段异常
};

struct EngineError {
    EngineErrorCode code = EngineErrorCode::kProtocolError;
    std::string message;
    std::optional<std::string> query_id;
    std::optional<std::string> actual_rules;
    std::optional<uint32_t> queue_ms = std::nullopt;
};

class IKataGoClient {
public:
    virtual ~IKataGoClient() = default;
    virtual boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query, std::stop_token st) = 0;
};

} // namespace tsumego::v1
