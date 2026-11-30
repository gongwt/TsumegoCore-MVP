| 文档属性 | 内容说明 |
| :--- | :--- |
| **项目代号** | `TsumegoCore-MVP`（Phase 1：敏捷验证引擎） |
| **文档版本** | `v1.1`（评审修订版：补齐规则极性、双活/劫材判据、KataGo 协议细节与 Phase 2 解耦契约） |
| **开发语言与标准** | **C++20**（GCC $\ge 12$ / Clang $\ge 15$ / MSVC $\ge 19.34$；macOS 本地开发注意校验 `<stop_token>`/`std::jthread` 工具链支持） |
| **核心技术路线** | 自适应铁壁死活框 + 按需三态可控劫材注入 + 局部 ROI（显式含 `pass`）约束 + KataGo 并行分析引擎驱动 + 预算受控显式子树验证 |
| **设计目标** | 4~5 周（20~24 个工作日）内交付高可靠死活求解核心库与服务接口；18K~5D 题库准确率 $\ge 96\%$；架构在 Solver 领域层预留 Phase 2 自研引擎无缝热插拔接口 |

---

## 一、 设计背景与总体目标

第一阶段（MVP）旨在不从零编写复杂神经网络训练管线的前提下，最大化压榨现有顶尖通用围棋 AI（KataGo）在局部战术上的潜力，通过**严密的工程脚手架修正通用 MCTS 在死活题上的三大原生缺陷**（空白棋盘脱先、劫争状态未定义、深层妙手均值稀释）。

### 本期核心交付指标
1. **完备的定性分类与双极性求解能力**：原生支持**做活题（`kLive`）与杀棋题（`kKill`）**两种题目极性，精准区分 **净活、净死、打劫（精确区分先手劫/有利劫、后手劫/不利劫及缓气劫倾向）、双活（Seki）** 核心结论。
2. **符合人类棋理的选点**：实现“先定生死，再争先手与局部 ROI 目数”的字典序优选，剔除“能活但丢先手或亏损目数”的俗手。
3. **教学级变化图与 Phase 2 数据飞轮沉淀**：自动生成 **正解主线图（Main Line）** 与 **高频诱错反驳图（Refutation Trees）**，并规范化落盘求解轨迹与难例样本，为 Phase 2 局部 PCN 网络训练提供数据闭环。
4. **面向 Phase 2 的领域层零抽象税解耦契约**：通过 C++20 `Concepts` 在 **Solver 领域层**定义 `TsumegoSolverBackend`（`TsumegoProblem -> SolveReport`），将“KataGo 死活框方案（`KataGoFramedSolver`）”与第二阶段自研“128-bit Bitboard + RZS-df-pn 求解器（`RzsDfpnSolver`）”彻底隔离，避免 KataGo 专属查询 DTO 向 Phase 2 泄露。

---

## 二、 程序架构设计

### 2.1 技术栈选型规范
* **语言特性（C++20）**：
  * **C++20 Coroutines（`boost::asio::awaitable<T>` + `boost::asio::co_spawn`）**：直接使用成熟的 Asio 原生协程编排异步多分支博弈树探测，避免在 MVP 周期内自研 `Task<T>` 协程框架引入悬垂帧（UAF）与取消竞态风险。
  * **`Concepts` & `std::span`**：编译期约束 Solver 领域契约，实现棋盘数组与走子序列的零拷贝传递。
  * **`std::jthread` & `std::stop_token` / `std::stop_callback`**：管理引擎守护线程生命周期，支持证明成功后的兄弟分支**协作式短路取消（Cooperative Cancellation）**，并在适配器内部自动桥接 KataGo `terminate` 指令。
  * **`<bit>` 标准库**：加速棋盘掩码运算（`std::popcount`, `std::countr_zero`）。
  * **macOS 与 Linux 工具链兼容**：Apple Silicon macOS 本地开发若默认 Apple Clang 对 `std::jthread`/`std::stop_token` 支持不完整，需在 CMake 中强制检出或切换 Homebrew LLVM/GCC $\ge 12$（或显式启用对应标准库特性）。
* **核心依赖组件**：
  * **构建工具**：CMake ($\ge 3.25$) + Ninja + vcpkg。
  * **JSON 处理**：`simdjson`（每条读协程复用单实例 `simdjson::ondemand::parser` 与带 `SIMDJSON_PADDING` 的缓冲区，极速反序列化 `ownership` 与 `moveInfos`）+ `nlohmann/json`（构造请求）。
  * **异步 I/O 与子进程管道**：`Boost.Asio` + **`Boost.Process v2`**（使用 `boost::process::v2::process` 搭配 `asio::readable_pipe` / `asio::writable_pipe`，避免 Boost 1.86+ 弃用的 `process::v1::async_pipe`）。
  * **底层推理引擎**：KataGo Parallel Analysis Engine（要求版本 $\ge$ v1.16，以支持黑白独立 `allowMoves`、`focusMoves` 及 `[-400, +400]` 贴目范围；配置层抽象推理后端：Linux 生产环境采用 **TensorRT 10**，macOS 本地开发联调支持 **Metal / Eigen** 后端，且全局配置强制锁定 `reportAnalysisWinratesAs = BLACK`）。

### 2.2 系统分层架构图

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│                        接入与服务编排层 (Facade & API Layer)                    │
│   SgfCodec (零拷贝解析/导出)  │  TsumegoSolverService (协程生命周期/超时/落盘)   │
└───────────────────────────────────────┬──────────────────────────────────────┘
                                        ▼ (C++20 Concept: TsumegoSolverBackend)
                                        │  Input: TsumegoProblem -> Output: SolveReport
           ┌────────────────────────────┴────────────────────────────┐
           ▼                                                         ▼
┌───────────────────────────────────────────────────┐  ┌───────────────────────┐
│        [Phase 1] KataGoFramedSolver               │  │ [Phase 2 预留扩展槽位]  │
│                                                   │  │    RzsDfpnSolver      │
│  ┌─────────────────────────────────────────────┐  │  │ (128-bit Bitboard +   │
│  │        博弈控制与后处理层 (Solver Layer)       │  │  │  Benson + RZS-df-pn + │
│  │  TriStateKoProber (严苛/宽松/按需均衡三探器)   │  │  │  轻量 PCN + 字典序)    │
│  │  BudgetedSubtreeVerifier (预算+TT受控展开器)  │  │  │  零 KataGo DTO 耦合    │
│  │  LexicographicRanker (生死>先手>ROI目数)     │  │  └───────────────────────┘
│  │  TreeDistiller (正解/诱错反驳与轨迹落盘)       │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │     盘面拓扑与死活框构建层 (Topology/Framing)  │  │
│  │  TopologyAnalyzer (极性/Benson/倒脱靴安全筛)  │  │
│  │  TsumegoFramer (ROI/铁壁/解析贴目/先手单官)    │  │
│  │  KoThreatInjector (大价值三态劫材库生成器)     │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │        KataGo 异步引擎客户端 (Engine Layer)    │  │
│  │  KataGoAnalysisClient (Boost.Process v2 /   │  │
│  │  Asio 管道 / stop_callback 取消 / 视角归一化) │  │
│  └─────────────────────────────────────────────┘  │
└───────────────────────────────────────────────────┘
```

### 2.3 核心目录与命名空间规划 (`namespace tsumego::v1`)
```text
src/
├── common/          # 基础类型：Coord, MoveOrPass, Color, ProblemGoal, BitMask361, BoardState, SgfTree
├── topology/        # 连通块分析、气数计算、攻防极性识别、Benson无条件净活、倒脱靴安全终局筛、局部急所扫描器
├── framing/         # ROI计算、双向不变量铁壁填充、解析动态Komi计算器、大价值三态劫材模板库、先手单官探针
├── engine/          # KataGo异步子进程管道客户端（Boost.Process v2 + Asio + simdjson）、协议DTO与视角归一化器
├── solver/          # TsumegoSolverBackend Concept、KataGoFramedSolver、三态劫材探针、预算受控子树验证器、字典序排序器、反驳树裁剪器
└── service/         # 对外C++ SDK头文件、CLI/gRPC服务封装及Phase 2轨迹数据集导出器
bench/
└── datasets/        # 黄金基准题库（含Ground-Truth标注）、回归评测脚本与难例沉淀目录
```

---

## 三、 核心功能点与接口详细设计

### 功能点 F1：盘面拓扑感知与安全静态终局算子 (`TopologyAnalyzer`)
**职责**：理解输入残局的物理结构与题目极性，识别受攻目标块与目标区域，并在绝不误剪深层手筋（如倒脱靴）的前提下执行零 GPU 开销的静态判活/判死。
1. **题目极性与攻防角色识别**：
   * 输入模型显式携带 `ProblemGoal`（`kLive` 做活 / `kKill` 杀棋 / `kKoOrBetter` / `kAuto`）与可选 `target_coord` / `target_zone`。
   * 对输入棋盘执行泛洪填充（Flood Fill），提取所有棋块（`Chain`）及其气集合（`Liberties`）。当未显式指定 `target_coord` 时，综合**包围拓扑度（紧邻边界距离 + 外围异色棋子辐射包络角）**与 `ProblemGoal` 自动锁定**防守方受攻棋块集合 `target_chains`**、**目标区域 `target_zone`** 及**攻方外围包围墙 `attacker_walls`**。
   * 明确区分 **解题方（Solver / OR 节点，即初始 `to_play`）** 与 **防守方（Defender，即被包围目标块所属方）**：做活题中二者同色，杀棋题中二者异色。
2. **Benson 无条件净活算子与倒脱靴安全静态终局**：
   * **静态净活（`ProvenAlive`）**：实现经典 Benson 图论迭代消去算法。当某分支走子后，防守方目标块满足 Benson 条件（拥有 $\ge 2$ 个互不依赖的全封闭真眼核心区），**无需继续请求 KataGo，直接在 C++ 侧标记为 `ProvenAlive`**。
   * **静态净死（`ProvenDead`，强制倒脱靴保护）**：严禁仅凭“目标块被提空且当下无立即反提”就判死！在**倒脱靴（Under the Stones）**与弃子做活题型中，原目标块被整块提光后可在空出的腹地落子反杀成活。因此静态 `ProvenDead` 仅在同时满足以下条件时触发：
     1. 原 `target_chains` 全部被提空且不存在合法倒扑/立即反提；
     2. 原 `target_zone` 已被攻方完全占满，**或**攻方在原 ROI 内已形成 Benson 无条件净活，**或**被提空后残余连通空点数 $\le 2$ 且周围攻方棋块气数充足、几何上不可能再构成倒脱靴反杀。
     * 凡存在倒脱靴或二次做眼空间的局面，一律禁止提前剪枝，交由搜索引擎验证。
3. **局部战术急所启发器（`FocusMoveScanner`）**：
   * 扫描局部棋盘的对称中心点、扑吃点（Snapback/Throw-in）、一二路虎口急所，生成 `focus_moves` 列表，配合 `focusProb` 与 `focusWeights` 传给 KataGo 以克服低 Policy 盲区。

---

### 功能点 F2：自适应铁壁死活框与解析贴目配平 (`TsumegoFramer`)
**职责**：将局部残局转化为全盘无脱先诱因、胜负边界清晰且局部气数结构完全保真的 $19 \times 19$ 标准盘面。

1. **动态 ROI（Region of Interest）计算与 `pass` 放行硬约束**：
   * 计算所有原题棋子的最小包围盒 $(x_{\min}, y_{\min}) \sim (x_{\max}, y_{\max})$，向外扩展缓冲带 `margin`（封闭型外围铁壁方向扩展 `2` 路；无外围子阻挡的开放逃出方向扩展 `3 ~ 4` 路，棋盘边缘自然截断）。
   * **强制规则**：传给 KataGo 的黑白双方 `allowMoves` 列表，除 `ROI ∪ 劫材区合法点` 外，**必须显式包含 `"pass"`**！禁止 `pass` 会迫使双活局面下的双方在 ROI 内自填真眼或胡乱引爆劫材，直接破坏双活与局部终局判定。
2. **外围铁壁（Immortal Frame）、双向不变量与先手测试点**：
   * **封锁层**：紧贴 ROI 边界外侧铺设双层攻方棋子，封死目标块向全盘中腹逃逸的可能，并确保封锁墙自身具备独立真眼。
   * **非交战区网格填充**：在 ROI 与封锁层之外的空白区一分为二，分别填充黑白双方的“蜂窝状绝对真眼活棋阵列”（每间隔 3 子留 1 个独立单眼孔洞，并精确处理边角拼接），使 AI 认为全盘官子已收完。
   * **双向自检不变量**：
     1. *正向不变量*：所有人工生成的铁壁与背景填充块必须 100% 通过 Benson 无条件净活自检；
     2. *反向不变量*：人工铁壁严禁与原题活跃外围棋子误粘连，不得给原题目标块额外增加气数或借用假/真眼。
   * **中性先手测试单官（可选辅助探针）**：在远离 ROI 与劫材区的隔离边界预留 1 处价值约 `2` 目、黑白均可走的独立中立官子点（纳入 `allowMoves` 且仅在先手优选阶段按需启用），用于辅助放大“先手活/先手杀”与“后手活/后手杀”的估值区分度。
3. **精确贴目配平公式（Dynamic Komi Calibration）**：
   * 固定采用中国数子规则（`rules: "chinese"`，子空皆地）。
   * 设非 ROI 区域内黑方铁壁与填充阵列共占点数 $A_B$，白方共占点数 $A_W$；ROI 总面积为 $S_{\text{ROI}}$，其中防守方原题子数为 $N_D$、ROI 空点数为 $E_{\text{ROI}}$。
   * 估算防守方存活时在 ROI 内预期子空合计 $S_{\text{alive}} \approx N_D + \alpha E_{\text{ROI}}$（默认 $\alpha = 0.55$，可按角/边/中腹微调），而防守方死亡时预期子空 $S_{\text{dead}} \approx 0$。将生死阈值锚定在“活”与“死”的正中点：
     $$\Delta_{\text{target}} = s_D \cdot \bigl(S_{\text{alive}} - S_{\text{ROI}}\bigr)$$
     其中防守方为黑时 $s_D = +1$，为白时 $s_D = -1$。最终动态贴目为：
     $$\text{Komi}_{\text{calibrated}} = \operatorname{clamp}_{[-400, +400]}\Bigl(\operatorname{round}_{0.5}\bigl((A_B - A_W) + \Delta_{\text{target}}\bigr)\Bigr)$$
     确保满足 KataGo v1.16+ 对贴目为整数或半整数（`0.5` 步长）且在 `[-400, +400]` 内的协议约束。
   * **饱和防御原则**：对于小角部题或对杀题（生死差仅 `6 ~ 10` 目），静态贴目若估偏数目仍可能导致胜率曲线饱和；因此后续定性判定以 **`ownership` 空间张量 + ROI 局部 `scoreLead` 阶跃** 为一等判据，全盘胜率仅作为协同信号。

---

### 功能点 F3：按需三态可控劫材库注入 (`KoThreatInjector`)
**职责**：将隐式劫争显式化，严格剥离“净活”、“双活”、“先手劫/有利劫”、“后手劫/不利劫”与“净死”，并覆盖缓气劫场景。

1. **劫材价值下界硬约束**：
   * 在远离 ROI 的对角线填充区内预留隔离试验田，嵌入**大块接不归 / 大龙生死级单向本身劫材模块**（严禁使用价值过小的普通二路小夹提），强制满足单枚劫材损益下界：
     $$\text{SingleThreatValue} > 2 \times S_{\text{ROI}}$$
     确保单枚劫材价值严格大于整个 ROI 目标块的生死总价值，防止 AI 脱先消劫导致劫材注入失效；单边最多配置 **3 枚阶梯劫材**以覆盖紧气劫、缓一气劫与缓二气劫。
2. **三态劫材盘面变体（常规双并发 + 确认打劫后按需第三探针）**：
   * **$\mathcal{B}_{\text{strict}}$（严苛探针：守方 0 劫材，攻方 3 劫材）**：若守方在此盘面下依然存活，说明无需外部劫材即可成活（**无条件净活或双活**）。
   * **$\mathcal{B}_{\text{lenient}}$（宽松探针：守方 3 劫材，攻方 0 劫材）**：若守方在 $\mathcal{B}_{\text{strict}}$ 中失败，但在 $\mathcal{B}_{\text{lenient}}$ 中成功存活，则数学上锁定最佳结果为 **打劫（Ko）**。
   * **$\mathcal{B}_{\text{equal}}$（均衡探针：守方 2 劫材，攻方 2 劫材，按需触发）**：仅当 $\mathcal{B}_{\text{strict}}$ 与 $\mathcal{B}_{\text{lenient}}$ 锁定为打劫时追发，用于精确剥离先手劫与后手劫：
     * 均衡劫材下守方依然胜出（且 PV 显示守方首提或劫争占优） $\implies$ **`kFavorableKo`（先手劫 / 有利劫）**；
     * 均衡劫材下守方落败 $\implies$ **`kUnfavorableKo`（后手劫 / 不利劫）**；
     * 同时依据 PV 中连续消耗的劫材枚数标注紧气劫 / 缓气劫倾向。

---

### 功能点 F4：领域层解耦契约与基于 C++20 协程的预算受控搜索 (`SearchController`)
**职责**：在 Solver 领域层与 Phase 2 解耦；在 Phase 1 内部以 `boost::asio::awaitable<T>` 并发调度 KataGo Parallel Analysis Engine，克服深层唯一解的 MCTS 均值稀释并严控查询预算。

#### 关键 C++20 接口契约定义
```cpp
namespace tsumego::v1 {

enum class ProblemGoal : uint8_t {
    kAuto       = 0, // 自动推断（默认按被包围块与先手方关系判定）
    kLive       = 1, // 做活题（解题方 = 防守方，最大化 LifeStatus）
    kKill       = 2, // 杀棋题（解题方 = 进攻方，最小化 LifeStatus）
    kKoOrBetter = 3  // 至少成劫
};

enum class LifeStatus : uint8_t {
    kUnconditionalAlive = 5, // 净活
    kFavorableKo        = 4, // 有利劫 / 先手劫
    kSeki               = 3, // 双活
    kUnfavorableKo      = 2, // 不利劫 / 后手劫
    kDead               = 1, // 净死
    kUnknown            = 0
};

struct TsumegoProblem {
    BoardState initial_board;
    Color to_play;
    ProblemGoal goal = ProblemGoal::kAuto;
    std::optional<Coord> target_coord;
    std::optional<BitMask361> target_zone;
    uint32_t max_subqueries = 24;               // Tier-2 全局子查询硬上限
    uint32_t timeout_ms = 5000;
};

struct SolveReport {
    LifeStatus best_status = LifeStatus::kUnknown;
    bool is_sente = false;                      // 解题方是否先手定型
    double roi_score_lead = 0.0;                // 剥离劫材区后的 ROI 局部目数期望
    std::vector<MoveEvalSummary> best_moves;    // 字典序排序后的最优着法集
    SgfTree solution_sgf;                       // 含正解主线与诱错反驳树
    TrajectoryRecord flywheel_record;           // 供 Phase 2 训练/难例挖掘落盘
};

// Phase 1 与 Phase 2 领域层解耦的核心 C++20 Concept（零 KataGo DTO 泄露）
template <typename S>
concept TsumegoSolverBackend = requires(
    S& solver, const TsumegoProblem& problem, std::stop_token st) {
    { solver.async_solve(problem, st) } -> std::same_as<boost::asio::awaitable<SolveReport>>;
};

// ---------------- 以下为 Phase 1 内部 KataGo 引擎客户端契约 ----------------

struct KataGoOverrideSettings {
    double wide_root_noise = 0.08;              // 对应 JSON: "overrideSettings": {"wideRootNoise": ...}
};

struct KataGoQuery {
    std::string query_id;
    BoardState initial_framed_board;            // 固定初始死活框盘面（initialStones）
    std::vector<MoveOrPass> moves;              // 从框初始态到当前子节点的增量走子序列（保留 Ko/Superko 历史）
    Color initial_player;
    float calibrated_komi;                      // 0.5 步长对齐，范围 [-400, +400]
    uint32_t max_visits = 800;
    bool include_ownership = true;
    bool include_moves_ownership = true;        // 开启单着法 ownership，支持逐候选定性
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> allow_moves_black;  // ROI ∪ 黑劫材点 ∪ {"pass"}
    std::vector<MoveOrPass> allow_moves_white;  // ROI ∪ 白劫材点 ∪ {"pass"}
    uint32_t allow_until_depth = 30;
    std::vector<Coord> focus_moves;             // 启发式急所提权点
    double focus_prob = 0.35;
    std::vector<double> focus_weights;
};

struct MoveEvalInfo {
    MoveOrPass move;
    uint32_t visits = 0;
    double winrate_defender = 0.0;              // Adapter 基于 BLACK 视角统一归一化为防守方视角
    double score_lead_defender = 0.0;
    double policy_prior = 0.0;
    bool is_focus_promoted = false;             // weightless 聚焦扫描晋升标记
    std::vector<MoveOrPass> pv;
    std::optional<std::array<float, 361>> ownership_defender; // 来自 includeMovesOwnership 或 Tier-2
};

struct KataGoResult {
    double root_winrate_defender = 0.0;
    double root_score_lead_defender = 0.0;
    std::array<float, 361> root_ownership_defender{}; // 统一为防守方视角：+1 归防守方，-1 归攻方
    std::vector<MoveEvalInfo> move_infos;
};

// 取消契约内聚：Adapter 内部通过 std::stop_callback 自动发送 terminate 并回收引擎残余包
class IKataGoClient {
public:
    virtual ~IKataGoClient() = default;
    virtual boost::asio::awaitable<KataGoResult> async_analyze(
        const KataGoQuery& query, std::stop_token st) = 0;
};

} // namespace tsumego::v1
```

#### 两级搜索协同流程
1. **Tier-1 根节点并发双探 + weightless 聚焦扫描 + 按需第三探针**：
   * 协程通过 `co_await` 并发向 KataGo 投递 $\mathcal{B}_{\text{strict}}$（0 vs 3）与 $\mathcal{B}_{\text{lenient}}$（3 vs 0）两条查询（开启 `includeOwnership: true` 与 `includeMovesOwnership: true`，`allowMoves` 强制含 `"pass"`，`wideRootNoise` 写入 `overrideSettings`）。
   * **聚焦着法显式扫描**：由于 KataGo 中 `focusMoves` 产生的重定向 visits 属于 **weightless visits**，不会直接加权改变 `rootInfo.winrate`，控制器在解析返回后**必须遍历 `moveInfos`**，一旦发现某个聚焦着法在达到最小访问阈值后其防守方/解题方胜率或目标归属度显著优于根节点，立即标记 `is_focus_promoted = true` 并晋升至 Tier-2 验证。
   * **按需第三探针**：当双探针结果发生生死翻转（锁定为打劫）时，自动追发 $\mathcal{B}_{\text{equal}}$（2 vs 2）探针区分 `kFavorableKo` 与 `kUnfavorableKo`。
2. **Tier-2 预算受控显式子树验证（`BudgetedSubtreeVerifier`）**：
   * **触发条件**：根节点或关键候选着法处于模糊区间（`0.20 < winrate < 0.85`）、存在 `is_focus_promoted` 晋升着法、PV 末端胜率剧烈跳升、或处于高段位难题模式时触发。
   * **历史保真与缓存复用**：C++ 侧绝不将落子后的新静态盘面写入 `initialStones`，而是**固定初始死活框 `initialStones` + 增量传递走子序列 `moves`**，完整保留打劫禁着点、Superko 历史，并最大化命中 KataGo 前缀树与 NN Cache。
   * **防节点爆炸与全局预算控制**：放弃固定宽度 $K=4, D=6$ 的暴力展开（最坏 $4^6 = 4096$ 次查询会直接击穿 SLA），改为 **Best-First 优先队列窄分支深化 + 全局子查询硬上限（常规模式 `max_subqueries <= 24`，高段模式 `<= 48`，单节点 `visits = 300 ~ 400`）+ 内存级 Zobrist 置换表去重**。
   * **极性感知的协作式短路取消**：在 OR 节点（解题方），依据 `ProblemGoal` 决定短路目标——**做活题（`kLive`）**在率先证出 `kUnconditionalAlive` 且 ROI 目数/先手无损时触发 `std::stop_source::request_stop()`；**杀棋题（`kKill`）**则在率先证出 `kDead`（且无更优目数/先手分歧）时触发短路，由适配器内部的 `std::stop_callback` 自动向 KataGo 下发 `{"action": "terminate", "terminateId": ...}` 秒级回收 GPU 算力。

---

### 功能点 F5：多维生死定性矩阵、字典序优选与变化图提炼
**职责**：消除单一胜率与单一坐标指标的误判，输出符合职业棋理的结构化解答与反驳树。

1. **多维联合定性判定矩阵（支持根盘面及每个候选着法 `MoveEvalInfo`）**：
   在 Adapter 层已按 `reportAnalysisWinratesAs = BLACK` 统一转换并归一化为**防守方视角**（`+1.0` 归防守方，`-1.0` 归进攻方）后，提取三项空间指标：
   * $\overline{O}_{\text{target}}$：防守方目标块棋子交叉点的平均归属度；
   * $\overline{O}_{\text{attacker\_inner}}$：紧邻目标块的攻方内圈包围子交叉点的平均归属度；
   * $O_{\text{dame}}$：目标块与攻方内圈相邻**公共气空点（Dame）**上的 `|ownership|`（中立公气特征）。

   | $\mathcal{B}_{\text{strict}}$ (0 vs 3) 表现 | $\mathcal{B}_{\text{lenient}}$ (3 vs 0) 表现 | $\mathcal{B}_{\text{equal}}$ (2 vs 2，按需) | 空间归属度与拓扑联合条件（防守方视角） | 最终定性结论 (`LifeStatus`) |
   | :--- | :--- | :--- | :--- | :--- |
   | 目标存活 | 目标存活 | — | $\overline{O}_{\text{target}} \ge +0.65$，且（满足 Benson 净活 **或** 不存在双活公气特征） | **净活 (`kUnconditionalAlive`)** |
   | 稳定无跃变 | 与严苛态 ROI 目数/归属差极小（$< 0.1$） | — | **五重双活判据**：① $\overline{O}_{\text{target}} \ge +0.60$；② $\overline{O}_{\text{attacker\_inner}} \le -0.60$；③ 存在公气空点满足 $|O_{\text{dame}}| < 0.35$；④ 目标块不满足 Benson 两眼净活；⑤ 双探针稳定 | **双活 (`kSeki`)** |
   | 目标死亡（$\overline{O}_{\text{target}} \le -0.60$） | 目标存活（$\overline{O}_{\text{target}} \ge +0.60$） | **守方存活 / 首提占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态守方胜出 | **有利劫 / 先手劫 (`kFavorableKo`)** |
   | 目标死亡（$\overline{O}_{\text{target}} \le -0.60$） | 目标存活（$\overline{O}_{\text{target}} \ge +0.60$） | **守方死亡 / 攻方占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态攻方胜出 | **不利劫 / 后手劫 (`kUnfavorableKo`)** |
   | 目标死亡 | 目标死亡 | — | $\overline{O}_{\text{target}} \le -0.65$ | **净死 (`kDead`)** |

2. **四级字典序二次优选（`LexicographicRanker`）**：
   * 依托 `includeMovesOwnership: true`（或 Tier-2 显式子查询）为每个根候选着法独立定性，按 `ProblemGoal` 选出达到最优 `LifeStatus` 等级的候选集合 $M^*$（做活题取最高等级，杀棋题取最低等级）。
   * 对 $M^*$ 内部着法按以下四级字典序严格排序：
     1. **`LifeStatus` 最优**；
     2. **先手性优先（Sente > Gote）**：检查局部定型 PV 末手是否由对手被迫应答，并结合中性先手测试单官的归属归宿，确保“先手活/先手杀”严格优于“后手活/后手杀”；
     3. **ROI 局部期望目数最高**：**剥离外部劫材区与背景填充区**，仅对 ROI 掩码内的 `ownership` 期望积分计算局部目数差（避免打劫消耗外部劫材污染全盘 `root_score_lead`）；低于最优着法超过 `0.6` 目则降级标记为 **`俗手/亏损解答 (Suboptimal)`**；
     4. **搜索收敛最快 / PV 最简明**。
3. **教学反驳树提炼与轨迹落盘（`TreeDistiller`）**：
   * **正解分支**：沿最优解 PV 截取至局部定型（过滤末端走劫材库、先手测试单官或无意义单官的步骤）。
   * **诱错失败分支**：筛选根节点原始 Policy 概率 $\ge 5\%$（人类第一感易误下的俗手）但最终定性劣于最优等级的着法（最多保留 Top 3），提取对手反击 PV 主线组装标准多分支 SGF 树输出。
   * **Phase 2 数据飞轮沉淀**：将每道题的原始 SGF、ROI 掩码、双/三探针原始输出、最终定性及失败/超时归因结构化落盘（JSONL），直接供第二阶段 PCN 模型训练与难例挖掘使用。

---

## 四、 本期项目实现重点与技术难点攻关

### 难点 1：死活框围墙“借气畸变”导致原题局部战术失真
* **问题描述**：若外围填充墙距离原题棋子太近（如 `margin = 1`），原题外围攻方原本气紧的棋子会意外连上人工铁壁变成“无限气”，或者人工墙意外给守方目标块提供额外外气/借用眼位，产生原本不存在的“卡眼/滚包”手筋。
* **攻关方案**：
  1. **气敏感隔离带 + 双向不变量校验**：原题外围活跃棋块（气数 $\le 4$）严禁与人工封锁墙直接粘连，至少保留 `2` 路纯空白缓冲带；加框后强制执行**双向自检**——所有人工块 100% 满足 Benson 净活，且原题目标块气数、邻接结构及可成眼拓扑与原题 100% 等价。
  2. **征子与逃出探测补偿**：对开放喇叭口（逃出型死活题），ROI 自动向中腹扩充至 `4` 路，并在封锁墙内侧交错放置“软封锁桩（跳封而非铁连）”，逼迫守方展示能否真正冲出包围圈。

### 难点 2：古典死活“盲点妙手”的极低先验概率漏算与 weightless 特性处理
* **问题描述**：部分名题正解第一手是反直觉的“送吃三子”、“一路愚形妙手”或“倒脱靴弃子”，神经网络原始 Policy 可能低至 `0.0003`，PUCT 会将其饿死在 1~2 次访问；同时 KataGo `focusMoves` 分配的访问是无权重的，不会自动反映到 `rootInfo.winrate` 中。
* **攻关方案**：
  1. **根节点噪声 + 聚焦提权 + 显式晋升扫描**：在 `overrideSettings` 中设置 `wideRootNoise = 0.08 ~ 0.12`，通过 `FocusMoveScanner` 填充 `focusMoves` / `focusProb` / `focusWeights`，并在解析阶段**显式遍历 `moveInfos` 捕获高胜率聚焦着法晋升至 Tier-2 验证**。
  2. **回退全扫模式（Fallback Sweep）**：当已知题目存在正解（如入库做活题常规判死）时，自动对 ROI 内所有合法空点（通常仅 $8 \sim 18$ 个点）通过增量 `moves` 并发投递单步强制探测查询，彻底消灭根节点首手盲区。

### 难点 3：中国规则下双活（Seki）与先手劫/后手劫/缓气劫的精确剥离
* **问题描述**：在纯胜率视角下，贴目稍有偏差就会把双活误判为净活或净死；同时在中国数子规则下，双活棋块**棋子本身依然归属各自活子**，若错误套用“棋子归属度接近 0”会导致双活被大量误判为净活；此外，传统双探针无法区分先手劫与后手劫。
* **攻关方案**：
  * **以公气中立性为核心的五重双活判据**：在中国规则下，双活的特征是**双方棋子均保持高绝对归属度（守方 $\ge +0.60$、攻方内圈 $\le -0.60$），而夹在双方之间的公气空点（Dame）呈现 `0.0` 附近的灰色中立分布（$|O_{\text{dame}}| < 0.35$）**，叠加“非 Benson 两眼净活”与“严苛/宽松双探针稳定”，可精准区分双活、净活与未收敛的 50/50 疑难题。
  * **大价值劫材 + 按需均衡第三探针**：通过强制单枚劫材价值 $> 2 \times S_{\text{ROI}}$ 防止 AI 脱先消劫，并在锁定打劫后追发均衡探针 $\mathcal{B}_{\text{equal}}$（2 vs 2）剥离先手劫与后手劫。

### 难点 4：长驻子进程高并发管道通信、取消回收与跨平台后端管理
* **问题描述**：KataGo 加载引擎耗时较长，必须长驻复用；但在异步全双工管道下，大段 JSON 拆包粘包、`terminate` 后的晚到残余响应包泄漏、跨线程恢复协程导致的数据竞争、以及 NN Cache 膨胀都是常见工程事故。
* **攻关方案**：
  1. **Asio + Boost.Process v2 异步帧驱动**：使用 `boost::process::v2::process` 搭配 `asio::readable_pipe`/`writable_pipe` 独立读写协程，按 `\n` 定界读取 `stdout`；读协程独占并复用单个 `simdjson::ondemand::parser`（带 `SIMDJSON_PADDING` 复用缓冲），通过并发 `QueryRegistry` 路由结果并经由 **`asio::post` 切回挂起协程所在 executor** 再唤醒，杜绝跨线程数据竞争。
  2. **取消闭环与残余包回收**：`async_analyze` 内通过 `std::stop_callback` 发送 `terminate`，但不在发送瞬间粗暴删除 `QueryRegistry` 条目，而是标记为 `kCancelling` 并等待 KataGo 回传终止响应包（含 `"noResults": true` 或残余 `visits`）或超时后再安全回收，防止 map 泄漏与孤儿日志。
  3. **看门狗、缓存清理与双平台后端**：合理配置 `nnMaxBatchSize` 与 `nnCacheSizePowerOfTwo`，每处理 `N`（如 500）题空闲时发送 `clear_cache` 清理缓存；进程崩溃或心跳超时自动热拉起备用实例；配置层无缝支持 **Linux TensorRT 10（生产）** 与 **macOS Metal / Eigen（本地联调）**。

---

## 五、 任务分解（WBS）与验证准备规划

为支撑敏捷迭代与多模块并行开发，本期项目拆解为 **6 个正交工作包（含前置基准数据集 WP-0）**，总计预估研发周期 **20 ~ 24 个工作日（约 4~5 周，其中 WP-0 与 WP-1 可并行启动）**：

### 5.1 研发任务分解表（WBS）

| 阶段 / 任务编号 | 模块名称 | 核心开发内容 | 前置依赖 | 交付物与接口验收点 | 预估工期 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **WP-0** | **黄金基准题库与数据飞轮 Schema** (`bench/datasets/`) | 整理并交叉校准 500 道分类题库（涵盖做活/杀棋双极性、双活、先/后手劫、缓气劫、倒脱靴、先手与目数优选），冻结 `SolveReport` JSONL 落盘格式 | 无（与 WP-1 并行） | 500 题 Ground-Truth SGF 与 JSON 清单、评测 Schema 规范 | 3 天 |
| **WP-1** | **基础棋盘与 SGF 组件** (`common/`) | $19\times 19$ 盘面状态机（支持提子、打劫、Superko 哈希、`MoveOrPass`、`ProblemGoal`）、零拷贝 SGF 解析与多分支导出器 | 无 | `BoardState`, `SgfCodec` 单元测试通过率 100% | 2~3 天 |
| **WP-2** | **拓扑分析与死活框引擎** (`topology/` & `framing/`) | 攻防极性自动识别、**Benson 净活算法**、**倒脱靴安全静态终局筛**、自适应 ROI（含 `pass`）、双向不变量铁壁、解析动态 Komi、大价值三态劫材模板、先手单官探针 | WP-1 | 任意局部残局 SGF 输出配平后的三态探针盘面；100% 通过正向与反向框不变量校验 | 6~7 天 |
| **WP-3** | **KataGo 异步管道适配器** (`engine/`) | `Boost.Process v2` + `Asio` 守护池、`overrideSettings` / `includeMovesOwnership` / `allowMoves(含 pass)` 序列化、`simdjson` 复用解析、`BLACK` 视角归一化、`stop_callback` 取消回收、macOS Metal / Linux TensorRT 双配置 | WP-1 | 压测并发投递 1000 次查询零泄漏、零死锁，取消回收完整无孤儿包，短路延迟 $< 20\text{ms}$ | 3~4 天 |
| **WP-4** | **协程求解控制与后处理** (`solver/`) | Solver 层 `TsumegoSolverBackend` 契约、`KataGoFramedSolver`、双探针+按需第三探针、`focusMoves` weightless 晋升、预算受控增量 `moves` 子树验证器 + Zobrist TT、五重双活判据、生死>先手>ROI 目数字典序排序、反驳树提炼与飞轮落盘 | WP-2, WP-3 | 端到端求解流水线贯通，准确区分做活/杀棋、先/后手劫与双活，输出 `SolveReport` 与教学 SGF | 6~7 天 |
| **WP-5** | **CLI 工具、基准评测与调优** (`service/` & `bench/`) | 命令行批处理评测器、参数网格调优（`margin`, `wideRootNoise`, `focusProb`, `max_subqueries`, `visits`）、黄金题库回归报告与 Phase 2 难例靶标沉淀 | WP-0, WP-4 | 评测报告、性能火焰图、冻结参数配置及 Phase 2 难例集合 | 3 天 |

---

### 5.2 分级验证体系与验收标准（Verification Plan）

在后续任务验收中，严格执行三级自动化测试门禁：

1. **L1 确定性算子与协议单元测试（Unit Tests - GoogleTest）**：
   * **Benson 与倒脱靴安全终局测试**：构造 60 组用例，涵盖真眼净活、假眼连接、双活（必须返回 `false`）、盘角曲四、以及**倒脱靴/弃子做活（被提空后严禁误判 `ProvenDead`）**，断言准确率 **100%**。
   * **死活框双向不变量检查（Bidirectional Frame Invariant Check）**：对随机抽取的 200 道题执行加框后，断言：① 所有人工铁壁与填充块 100% 满足 Benson 净活；② 原题目标块气数、邻接与眼位结构零畸变；③ 每枚注入劫材价值 $> 2 \times S_{\text{ROI}}$。
   * **KataGo 协议与视角转换测试**：校验 JSON 请求中 `overrideSettings.wideRootNoise`、`allowMoves` 必含 `"pass"`、`includeMovesOwnership: true`、贴目 `0.5` 步长对齐，以及 `BLACK` 视角向做活/杀棋防守方视角转换的符号一致性（100% 通过）。
2. **L2 黄金基准题库回归测试（Golden Benchmark Suite - 共 500 题，覆盖做活与杀棋双极性）**：
   * **基础死活与杀棋集（200 题，15K~1D）**：涵盖点眼、做眼、胀牯牛、**倒脱靴**、金鸡独立（做活与杀棋各半），要求首手与定性准确率 **$\ge 98\%$**。
   * **劫争与双活专项集（100 题）**：包含紧气先手劫、紧气后手劫、缓一/二气劫、先手双活、有眼杀瞎，验证三态探针 + 五重双活 `Ownership` 判据的分类精确度，要求定性准确率 **$\ge 93\%$**。
   * **字典序先手与目数优选集（80 题）**：选取“先手活 vs 后手活”及“净活收 5 目 vs 委屈净活 2 目”的实战死活题，验证 `LexicographicRanker` 剥离劫材干扰后精准选出最优正解，准确率 **$\ge 95\%$**。
   * **高段位盲点手筋集（120 题，2D~6D，源自《死活辞典》与经典名题）**：测试 `focusMoves` 晋升 + `BudgetedSubtreeVerifier` 对低先验妙手的捕获率，要求准确率 **$\ge 90\%$**（失败的极端深层难题连同完整轨迹自动沉淀为 **Phase 2 自研 `RzsDfpnSolver` 的核心攻坚靶标集**）。
3. **L3 性能与稳定性验收门禁（SLA Gates）**：
   * **生产延迟指标**（Linux + 单张 RTX 4070 + KataGo `b18c384` TensorRT FP16 模型）：常规题 P50 耗时 **$< 0.6\text{s}$**，P95 耗时 **$< 2.2\text{s}$**（受 `max_subqueries <= 24` 硬预算保护）。
   * **本地开发基线**（macOS Apple Silicon + KataGo Metal 后端）：验证功能与定性结果与 Linux TensorRT 端一致，单题常规联调耗时满足交互级验证需求。
   * **稳定性指标**：7×24 小时压力批处理连续求解 50,000 题，C++ 主进程 RSS 内存增长 $< 10\text{MB}$，零崩溃、零管道死锁与取消句柄泄漏。
