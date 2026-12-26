#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include <boost/asio/awaitable.hpp>

#include "tsumego/v1/types.hpp"

namespace tsumego::v1 {

enum class ProblemPolarity : uint8_t {
    kAuto = 0, // 自动推断（目标块与攻守角色唯一可解时解析为 kLive/kKill，歧义则返回 kAmbiguousGoal）
    kLive = 1, // 做活题（解题方 = 防守方）
    kKill = 2  // 杀棋题（解题方 = 进攻方）
};

enum class QueryObjectiveMode : uint8_t {
    kFindBestStatus     = 0, // 默认：求当前极性下的最高生死等级（如做活求净活、杀棋求净死）
    kFindSatisfyingMove = 1  // 达标模式（如“至少成劫”）：求一手落入 acceptable_statuses 集合的达标着
};

enum class SurvivalSemantics : uint8_t {
    kLiveInZone        = 0, // 允许弃子后在 target_zone 内重活（默认，兼容倒脱靴）
    kKeepOriginalChain = 1  // 必须保住原 target_chains 存活
};

enum class LifePreferenceOrder : uint8_t {
    kFavorableKoOverSeki = 0, // 默认：净活 > 守方有利劫 > 双活 > 守方不利劫 > 净死
    kSekiOverKo          = 1  // 可选覆写：净活 > 双活 > 守方有利劫 > 守方不利劫 > 净死
};

enum class HistoryOrigin : uint8_t {
    kSetupPosition        = 0, // 纯摆子新起题（以当前盘面建立新的 PSK 历史起点）
    kGameHistory          = 1, // 延续实战历史（须提供 history_base_board + pre_moves 并通过原盘+加框盘双重核验）
    kKoOnlyWithoutHistory = 2  // 仅有摆子与 initial_ko_point、缺失完整可重放前序历史
};

enum class HistoryAssumption : uint8_t {
    kFreshSetup       = 0, // 以当前摆子态作为唯一历史起点
    kVerifiedHistory  = 1, // 已重放并核验前序历史、盘面、行棋方与禁着一致
    kIncompleteKoOnly = 2  // 仅有劫点且缺失完整 PSK 历史（默认返回 kIncompleteHistory）
};

// 原始生死状态统一采用【守方视角】定义；对外展示时另按解题方极性转换为解题方收益表述
enum class LifeStatus : uint8_t {
    kUnconditionalAlive    = 5, // 守方净活
    kDefenderFavorableKo   = 4, // 守方有利劫（杀棋题中对攻方不利）
    kSeki                  = 3, // 双活
    kDefenderUnfavorableKo = 2, // 守方不利劫（杀棋题中对攻方有利）
    kDead                  = 1, // 守方净死
    kUnknown               = 0  // 未决（严禁参与极值排序，须单独隔离）
};

using LifeStatusMask = uint8_t; // 显式可接受状态位掩码（杜绝数值猜题意）

constexpr LifeStatusMask ToStatusBit(LifeStatus s) noexcept {
    return static_cast<LifeStatusMask>(1u << static_cast<uint8_t>(s));
}

inline constexpr LifeStatusMask kValidDefinedStatusMask =
    ToStatusBit(LifeStatus::kDead) |
    ToStatusBit(LifeStatus::kDefenderUnfavorableKo) |
    ToStatusBit(LifeStatus::kSeki) |
    ToStatusBit(LifeStatus::kDefenderFavorableKo) |
    ToStatusBit(LifeStatus::kUnconditionalAlive);

enum class EvidenceLevel : uint8_t {
    kUnresolved      = 0, // 未决（超时/预算耗尽/低访问未补查/构框不支持/历史缺失/目标歧义/配置非法/双活结构未判清）
    kEngineEstimated = 1, // 引擎有限预算估计（所有经探针/PV/ROI搜索得出的结论上限均在此级）
    kRuleProven      = 2  // 原盘确定性规则直接证明（原题根盘面或原盘合法落子后未加框子盘面的独立规则核验）
};

enum class StopReason : uint8_t {
    kRuleTerminated       = 0,  // 根盘命中终局，或候选证明成功触发合法短路
    kSearchConverged      = 1,  // 引擎探针与深化已收敛
    kBudgetExhausted      = 2,  // 全局查询预算耗尽
    kTimeout              = 3,  // 墙钟超时
    kCancelled            = 4,  // 调用方取消整题；成功短路取消兄弟查询仅记入子查询轨迹
    kFramingUnsupported   = 5,  // 死活框、劫材库不可无损构造或加框历史重放冲突
    kEngineError          = 6,  // 底层引擎异常
    kIncompleteHistory    = 7,  // 仅有劫点且无法确认结论独立于缺失的 PSK 前序历史
    kInvalidHistory       = 8,  // pre_moves 原盘重放所得盘面/行棋方/禁着与题面声明不一致
    kAmbiguousGoal        = 9,  // kAuto 无法唯一解析目标块、守方颜色或攻防极性
    kInvalidProblemConfig = 10  // 非 19 路、非法盘面、显式极性矛盾、非法目标或非法达标掩码；附 error_detail
};

// 并发多原因裁决优先级（高者优先）：
// kInvalidProblemConfig > kInvalidHistory > kAmbiguousGoal > kIncompleteHistory >
// kRuleTerminated > kCancelled > kFramingUnsupported > kEngineError >
// kTimeout > kBudgetExhausted > kSearchConverged
constexpr uint8_t StopReasonPriority(StopReason reason) noexcept {
    switch (reason) {
        case StopReason::kInvalidProblemConfig: return 11;
        case StopReason::kInvalidHistory:       return 10;
        case StopReason::kAmbiguousGoal:        return 9;
        case StopReason::kIncompleteHistory:    return 8;
        case StopReason::kRuleTerminated:       return 7;
        case StopReason::kCancelled:            return 6;
        case StopReason::kFramingUnsupported:   return 5;
        case StopReason::kEngineError:          return 4;
        case StopReason::kTimeout:              return 3;
        case StopReason::kBudgetExhausted:      return 2;
        case StopReason::kSearchConverged:      return 1;
    }
    return 0;
}

enum class FramingError : uint8_t {
    kRoiTooLarge          = 1,
    kOpenLadderEscapeRisk = 2,
    kKoBankInfeasible     = 3,
    kFrameInvariantFailed = 4,
    kHistoryFrameConflict = 5  // 原始历史有效，但加框探针盘重放 pre_moves 冲突
};

struct SgfLabel {
    Coord coord;
    std::string text;
};

struct SgfNode {
    std::optional<ColoredMove> move;
    std::vector<Coord> add_black;
    std::vector<Coord> add_white;
    std::vector<Coord> add_empty;
    std::optional<Color> player_to_move;
    std::string comment;
    // WP-1 预留标准 SGF 视觉标记，供 WP-6a 零改动复用
    std::vector<Coord> squares;     // SQ: 原目标块/目标区
    std::vector<Coord> triangles;   // TR: goal_proving_move
    std::vector<Coord> marks;       // MA: Top-3 诱错败着
    std::vector<SgfLabel> labels;   // LB[xx:1]: 候选排名
    std::vector<SgfNode> children;
};

struct SgfTree {
    uint8_t board_size = kDefaultBoardSize;
    std::string game_comment;
    SgfNode root;
};

enum class Tier2BranchStopReason : uint8_t {
    kSettled         = 0,
    kRefuted         = 1,
    kDepthLimit      = 2,
    kBudgetExhausted = 3,
    kTimeout         = 4,
    kCancelled       = 5,
    kEngineError     = 6,
    kInsufficientEvidence = 7
};

struct Tier2BranchRecord {
    MoveOrPass root_candidate;
    uint32_t reached_plies = 0; // 从候选子盘计 0，每追加一手加 1
    Tier2BranchStopReason branch_stop_reason = Tier2BranchStopReason::kSettled;
    std::vector<ColoredMove> line;
};

struct KoDiagnosticRecord {
    bool involved = false;
    std::optional<Color> first_capture_side;
    std::optional<Color> first_threat_side;
    std::optional<int32_t> approach_extra_plies;
    std::optional<double> exchange_delta_solver;
};

struct QueryDiagnosticRecord {
    std::string query_id;
    std::string stage;
    std::string probe_id;       // strict / lenient / equal / single_step_refill / tier2 / fallback
    double calibrated_komi = 0.0;
    uint32_t visits = 0;
    uint32_t elapsed_ms = 0;
    std::string completion_reason;
    bool rules_overridden = false;
};

struct CandidateTraceRecord {
    MoveOrPass move;
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    bool satisfies_target = false;
    std::string proof_or_probe_source;
    uint32_t visits_strict = 0;
    uint32_t visits_lenient = 0;
    std::optional<uint32_t> visits_equal;
    std::optional<bool> is_sente_solver;
    // 取平均前的单探针 ROI 局部目数（解题方视角，缺值保留原因而非填 0）
    std::optional<double> roi_score_strict_solver;
    std::optional<double> roi_score_lenient_solver;
    std::optional<double> roi_score_lead_solver;
    std::optional<std::string> missing_metric_reason;
    std::vector<MoveOrPass> pv;
};

struct TrajectoryRecord {
    uint32_t schema_version = 1;
    std::string problem_id;
    std::string input_sha256;
    std::string manifest_sha256;
    std::optional<ProblemPolarity> resolved_polarity;
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    QueryObjectiveMode objective_mode = QueryObjectiveMode::kFindBestStatus;
    LifeStatusMask acceptable_statuses = 0;
    std::optional<MoveOrPass> goal_proving_move;
    bool status_goal_achieved = false;
    bool tiebreak_optimization_completed = false;
    bool all_candidates_evaluated = false;
    bool root_optimality_confirmed = false;
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    std::optional<FramingError> framing_error;
    bool root_candidates_enumerated = false;
    uint32_t legal_root_candidate_count = 0;
    std::vector<CandidateTraceRecord> candidates;
    std::vector<Tier2BranchRecord> tier2_branches;
    std::vector<QueryDiagnosticRecord> query_diagnostics;
    KoDiagnosticRecord ko_diagnostic;
};

struct QueryBudgetConfig {
    uint32_t total_query_budget = 32;   // 全流程总查询硬上限（覆盖根探针+聚焦/低访问补查+Tier-2+回退）
    uint32_t max_focus_queries = 4;     // C++ 显式急所聚焦与低访问补查优先额度
    uint32_t max_tier2_queries = 20;    // Tier-2 深化上限
    uint32_t max_fallback_queries = 18; // 回退全扫上限（仍受 total_query_budget 剩余额度约束）
    uint32_t min_candidate_visits = 30; // 初始参考值：每 (候选 × 必需探针) 进入 F5 矩阵的最低 visits（200题调参集标定冻结）
    uint32_t tier2_max_plies = 4;       // 显式验证的初始深度（从候选子盘算起），入 manifest
    uint32_t timeout_ms = 5000;
};

struct BudgetUsageStats {
    uint32_t root_probe_queries = 0;
    uint32_t focus_and_refill_queries = 0; // 急所聚焦 + 低访问必需探针补查
    uint32_t tier2_queries = 0;
    uint32_t fallback_queries = 0;
    uint32_t total_wall_ms = 0;
    std::vector<MoveOrPass> unchecked_candidates; // 已完整枚举但尚未尝试定性的原盘合法着，含仅因 ROI 限制而未查者
};

struct TsumegoProblem {
    BoardState initial_board;
    Color to_play = Color::kBlack;
    ProblemPolarity polarity = ProblemPolarity::kAuto;
    QueryObjectiveMode objective_mode = QueryObjectiveMode::kFindBestStatus;
    LifeStatusMask acceptable_statuses = 0; // kFindSatisfyingMove 时必填（如“守方至少成劫”显式指定可接受位掩码）
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki;
    bool optimize_sente_and_score = true; // 是否承诺在最高生死等级内继续完成先手与 ROI 目数优选
    HistoryOrigin history_origin = HistoryOrigin::kSetupPosition;
    std::optional<BoardState> history_base_board;
    std::vector<ColoredMove> pre_moves; // kGameHistory 必填带颜色前序着法序列（与 KataGo moves 协议对齐）
    std::optional<Coord> initial_ko_point;
    std::optional<Coord> target_coord;
    std::optional<BitMask361> target_zone;
    QueryBudgetConfig budget;
};

struct MoveEvalSummary {
    MoveOrPass move;
    LifeStatus status = LifeStatus::kUnknown;                  // 守方视角原始状态
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved; // 该候选自身真实证据等级（不因他手未决而被降级）
    bool satisfies_target = false;                             // 在 kFindSatisfyingMove 下是否落入 acceptable_statuses
    std::optional<bool> is_sente_solver;                       // 解题方是否先手定型
    std::optional<double> roi_score_lead_solver;               // 解题方视角 ROI 局部目数期望（越大对解题方越有利）
    std::string solver_facing_label;                           // 解题方视角可读标签（如杀棋题将 kDefenderUnfavorableKo 译为“攻方有利劫”）
    bool is_suboptimal = false;
    std::vector<MoveOrPass> pv;
};

struct SolveReport {
    std::optional<ProblemPolarity> resolved_polarity; // kAuto 唯一解析后的实际极性（kLive/kKill），歧义时为空
    LifeStatus best_status = LifeStatus::kUnknown;    // 有主推荐时镜像其状态；根盘已证时为根盘状态（守方视角）
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved; // 镜像主推荐；根盘已证时为该盘面证据
    std::optional<MoveOrPass> goal_proving_move;      // 当且仅当 status_goal_achieved == true 时非空，按 F5 规则指明 kRuleProven 证明着
    bool all_candidates_evaluated = false;            // 原盘全集已建立、非空且每手均获定性
    bool root_optimality_confirmed = false;           // 仅在能严格证明不存在更高等级且满足本次同级优选要求时为 true
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    bool status_goal_achieved = false;            // 是否存在原盘 kRuleProven 候选证明当前查询目标成立
    bool tiebreak_optimization_completed = false; // 本次排序所需比较已完成；可含引擎估计
    std::optional<FramingError> framing_error;
    std::optional<ErrorDetail> error_detail; // 非空用于 kInvalidProblemConfig / kInvalidHistory / kEngineError 等结构化排障
    std::optional<bool> is_sente_solver;           // 镜像主推荐着法 best_moves[0].is_sente_solver
    std::optional<double> roi_score_lead_solver;   // 镜像主推荐着法 best_moves[0].roi_score_lead_solver
    std::vector<MoveEvalSummary> best_moves;       // 包含原盘 kRuleProven 候选（免受访问门禁限制）及通过访问门禁且已定性的引擎估计候选
    std::vector<MoveEvalSummary> unresolved_moves; // 单独隔离保存的超时/低访问/未决引擎候选
    BudgetUsageStats budget_stats;
    SgfTree solution_sgf;
    TrajectoryRecord flywheel_record; // 显式继承 goal_proving_move、单候选证据级、all_candidates_evaluated、root_optimality_confirmed 与 manifest 哈希
};

// ---------------- 预留只读进度观测契约（WP-4 预留，WP-6/二期人机交互消费） ----------------
enum class SolveStage : uint8_t {
    kProblemParsed     = 0,
    kRootRuleCheck     = 1,
    kFramed            = 2,
    kRootProbesRunning = 3,
    kRefillAndFocus    = 4,
    kTier2Verifying    = 5,
    kFallbackSweep     = 6,
    kCompleted         = 7
};

struct SolveProgressEvent {
    SolveStage stage = SolveStage::kProblemParsed;
    uint32_t queries_used = 0;
    uint32_t total_query_budget = 0;
    uint32_t elapsed_ms = 0;
    std::optional<MoveOrPass> tentative_best_move; // 仅原盘合法候选（绝不含探针人工着法），仅作过程展示提示
    LifeStatus tentative_status = LifeStatus::kUnknown;
    EvidenceLevel tentative_evidence = EvidenceLevel::kUnresolved; // 不得将估计态抬升为 kRuleProven
};

class ISolveProgressSink {
public:
    virtual ~ISolveProgressSink() = default;
    // 只读、非阻塞、noexcept：在求解器 Asio strand 上同步触发，严禁阻塞或修改求解状态/预算/排序/短路行为；
    // 1) 调用方生命周期：`sink` 为非拥有裸指针，调用方必须保持 `*sink` 在整个 `async_solve` 协程生命周期内有效——
    //    包括收到取消信号后的 `Cancelling` / `Draining` 排空期间，直至 `async_solve` 协程返回（`co_return SolveReport` 或退出）；
    //    `async_solve` 返回后求解器保证零进一步 `on_progress` 回调，调用方可安全析构 `sink`；
    // 2) 终态派发与返回后静默：当 `sink != nullptr` 时，无论正常完成还是取消排空（`Cancelling` / `Draining`）结束，
    //    求解器在 `co_return SolveReport` 前恰好同步回调 1 次终态 `SolveStage::kCompleted` 事件，随后停止回调；
    // 3) 事件引用与跨线程转发：`const SolveProgressEvent&` 仅在本次同步 `on_progress` 调用期间有效；
    //    跨线程适配器必须在同步 `on_progress` 回调内完成按值复制 `SolveProgressEvent`，再交给显示线程；
    // 4) 慢消费者隔离与合并：终端/UI 等慢 I/O 严禁直接在求解 strand 执行；适配器须在 strand 外维护“最新覆盖单槽位（latest-wins）”缓冲，
    //    消费者未及时消费时允许合并/丢弃中间非终态帧，但终态 `SolveStage::kCompleted` 必须送达且不得被覆盖丢失；
    // 5) `problem_id` 由上层 service/CLI 适配器在各自的 Sink 实例中绑定，不侵入 `TsumegoProblem` 领域结构。
    virtual void on_progress(const SolveProgressEvent& event) noexcept = 0;
};

// Phase 1 与 Phase 2 领域层解耦的核心 C++20 Concept（零 KataGo DTO 泄露）
// 兼容两参默认调用（sink = nullptr 零开销）与三参进度观测调用；同一确定性回包下两者的 SolveReport 必须完全一致
template <typename S>
concept TsumegoSolverBackend = requires(
    S& solver, const TsumegoProblem& problem, std::stop_token st, ISolveProgressSink* sink) {
    { solver.async_solve(problem, st) } -> std::same_as<boost::asio::awaitable<SolveReport>>;
    { solver.async_solve(problem, st, sink) } -> std::same_as<boost::asio::awaitable<SolveReport>>;
};

} // namespace tsumego::v1
