| 文档属性 | 内容说明 |
| :--- | :--- |
| **项目代号** | `TsumegoCore-MVP`（Phase 1：敏捷验证引擎） |
| **文档版本** | `v1.8`（契约冻结版：修正规则 3c 首选证据镜像边界、限定提前短路与同集合破平的顺序承诺边界，并补齐覆盖全 8 组合的 S1–S9 场景契约表与 L1 断言） |
| **文档权责** | **第一阶段（Phase 1 MVP）唯一工程实施依据**；[《围棋死活题精准求解方案by google carbon》](./围棋死活题精准求解方案by%20google%20carbon.md) 仅作为长期研究路线与 Phase 2 演进参考 |
| **开发语言与标准** | **C++20**（GCC $\ge 12$ / Clang $\ge 15$ / MSVC $\ge 19.34$；macOS 本地开发须校验 `<stop_token>`/`std::jthread` 工具链支持） |
| **核心技术路线** | 边界可验证的自适应铁壁死活框 + 按需三态可控劫材注入（逐盘独立配平） + 局部 ROI（显式含 `pass`）约束 + KataGo `v1.18.2`（`b18c384nbt`）并行分析引擎 + 全流程预算受控显式子树与聚焦验证 |
| **设计目标** | 双人并行 4~5 周（20~24 个工作日，单人 25~29 个工作日，不含发布前 7×24h 稳定性压测）交付高可靠死活求解核心库与服务接口；按题型分组的核心盲测集（380 题）准确率 $\ge 96\%$（全量 500 题 $\ge 95\%$）；在 Solver 领域层预留 Phase 2 自研引擎无缝热插拔接口 |

---

## 一、 设计背景与总体目标

第一阶段（MVP）旨在不从零编写复杂神经网络训练管线的前提下，最大化压榨现有顶尖通用围棋 AI（KataGo）在局部战术上的潜力，通过**严密的工程脚手架修正通用 MCTS 在死活题上的三大原生缺陷**（空白棋盘脱先、劫争状态未定义、深层妙手均值稀释）。

### 本期核心交付指标与统一产品契约
1. **核心三元组契约（题目要求什么 / 某手证明了什么 / 根节点是否已确定最优）**：
   * **题目要求（极性 + 达标模式）**：显式分离**攻防极性**（`ProblemPolarity`：`kAuto` / `kLive` / `kKill`）与**求解目标模式**（`QueryObjectiveMode`：`kFindBestStatus` 求最高生死等级 / `kFindSatisfyingMove` 求一手落入显式 `acceptable_statuses` 集合的达标着），避免用枚举数值猜测题意。
   * **单手证据等级（`EvidenceLevel`，按“证明的是哪个盘面”界定）**：正交交付 **规则已证明（`kRuleProven`）、引擎有限预算估计（`kEngineEstimated`）、未决（`kUnresolved`）** 三类结果。在 Phase 1 中，**只有对原题未加框根盘面，或对原题某合法候选落子后的未加框子盘面，由适用的确定性规则直接完成独立核验**（如无人工墙参与的原盘 Benson 净活、或 `kKeepOriginalChain` 下原棋串在原盘被提空），才可标记 `kRuleProven`；人工死活框中的 Benson 命中、仅在单条 PV 末端出现的成活、以及任何有限预算/ROI 受限搜索结论，证据等级上限一律为 `kEngineEstimated`，并在 Phase 2 训练数据落盘中严格继承隔离。
   * **根节点全局最优性（`root_optimality_confirmed`）**：当存在未决候选（`unresolved_moves`）或因预算截断未能核查的候选（`unchecked_candidates`）且其仍有可能超越当前最优已评估候选时，报告显式标明 **`root_optimality_confirmed = false`**（全局最优性未确认）；同时保留已评估候选各自的真实证据等级（不统一降级丢掉真实证明），并严禁将引擎估计结果称为“数学下界”。
2. **完备的定性分类与明确视角命名**：原生支持做活与杀棋双极性、保原棋串（`kKeepOriginalChain`）与目标区重活（`kLiveInZone`）两种生存语义，精确区分 **净活、净死、打劫（原始状态统一以守方视角命名为“守方有利劫 / 守方不利劫”，对外推荐另按解题方视角展示收益）、双活（Seki）**。
3. **符合人类棋理的解题方视角选点**：隔离未决候选，对通过最低访问门禁的已定性候选按解题方视角执行“生死等级 > 先手性 > ROI 局部目数 > 证据等级与 PV 简洁度”四级字典序优选。
4. **面向 Phase 2 的领域层零抽象税解耦契约**：通过 C++20 `Concepts` 在 **Solver 领域层**定义 `TsumegoSolverBackend`（`TsumegoProblem -> SolveReport`），将 Phase 1 的 `KataGoFramedSolver` 与 Phase 2 自研的 `RzsDfpnSolver`（128-bit Bitboard + RZS-df-pn）彻底隔离。

---

## 二、 程序架构设计

### 2.1 技术栈与引擎基线规范
* **语言特性（C++20）**：
  * **C++20 Coroutines（`boost::asio::awaitable<T>` + `boost::asio::co_spawn`）**：直接使用成熟的 Asio 原生协程编排异步博弈树探测，避免 MVP 期自研 `Task<T>` 协程框架引入悬垂帧（UAF）与取消竞态风险。
  * **`Concepts` & `std::span` & C++20 错误返回封装**：编译期约束 Solver 领域契约，使用轻量 C++20 兼容结果封装 `Expected<T, E>`（如 `tl::expected` 或内部轻量实现，不依赖 C++23 `std::expected`）表达构框失败等显式错误码。
  * **`std::jthread` & `std::stop_token` / `std::stop_callback`**：管理引擎守护线程生命周期，支持协作式短路取消，并在适配器内部自动桥接 KataGo `terminate` 指令。
  * **`<bit>` 标准库**：加速棋盘掩码运算（`std::popcount`, `std::countr_zero`）。
  * **macOS 与 Linux 工具链兼容**：Apple Silicon macOS 本地开发若默认 Apple Clang 对 `std::jthread`/`std::stop_token` 支持不完整，需在 CMake 中强制检出或切换 Homebrew LLVM/GCC $\ge 12$。
* **核心依赖组件**：
  * **构建工具**：CMake ($\ge 3.25$) + Ninja + vcpkg。
  * **JSON 处理**：`simdjson`（每条读协程复用单实例 `simdjson::ondemand::parser` 与带 `SIMDJSON_PADDING` 的缓冲区）+ `nlohmann/json`（构造请求）。
  * **异步 I/O 与子进程管道**：`Boost.Asio` + **`Boost.Process v2`**（使用 `boost::process::v2::process` 搭配 `asio::readable_pipe` / `asio::writable_pipe`，避免 Boost 1.86+ 弃用的 `process::v1::async_pipe`）。
* **底层推理引擎、唯一权重与规则基线冻结**：
  * **引擎发布标签冻结**：锁定 KataGo 官方稳定发布 **`v1.18.2`**（已核验支持双边独立 `allowMoves`、最高 `[-400, +400]` 贴目、TensorRT 10、Metal 内存泄漏修复及 `v1.18.0` 双活劫口目数修复）。
  * **协议边界说明**：由于上游 `focusMoves` 截至 `v1.18.2` 尚未合入正式发布（仅存在于未发布 `master` 分支 `efb7450b` 起），**Phase 1 严禁向 `v1.18.2` 二进制发送 `focusMoves` 字段**；启发式急所提权改由 C++ 控制器在统一预算内通过增量显式子查询（`moves = [m]`）实现。
  * **唯一权重与配置 Manifest 两步冻结**：
    * **一期唯一验收权重选型**：锁定 **`b18c384nbt` 卷积网络**（延续既有 RTX 4070 / TensorRT FP16 延迟目标所基于的模型家族，使归属度阈值、准确率与端到端延迟统一对齐至同一套配置）；
    * **第一步（WP-3 前冻结具体权重文件与后端）**：推荐选用官方训练库（[KataGo 官方权重清单](https://katagotraining.org/networks/)）中的 **`kata1-b18c384nbt-s9996604416-d4316597426`**；在 `engine_manifest.json` 中显式记录**完整文件名、下载来源、实际 `.bin.gz` 文件的 SHA-256 校验和，以及 TensorRT 具体版本**；Linux 生产验收（`KataGo v1.18.2` + **TensorRT 10** FP16，备选 CUDA + cuDNN $\ge 9.8$）与 macOS Apple Silicon 本地联调（`KataGo v1.18.2` + **Metal**，回退 Eigen）共用同一份冻结权重与分析配置；
    * **第二步（500 题盲测前冻结判定阈值）**：文中 `0.65 / 0.60 / 0.35` 等归属度阈值与候选最低访问数（`min_candidate_visits`）仅作为**初始值**，须在 200 题调参集上基于已冻结的 `b18c384nbt` 权重完成校准，并将最终阈值参数与权重 SHA-256 写入同一份 `engine_manifest.json` 后，方可用于 500 题盲测及延迟验收；
    * **后续同条件对照说明**：`b10c384` Transformer 留作后续同条件对照实验（不把“TensorRT 10.16 以上才划算”设为硬门槛——按 KataGo `v1.18.2` 发布说明，TensorRT 在传统卷积网络上可能更快，而 Transformer 在部分 GPU 上使用 CUDA + cuDNN 更快；未来是否切换权重须在相同题集与墙钟预算下，以首手与定性联合准确率、未决率及 P95 延迟实测结果为准）；
    * **规则与视角强约束**：`reportAnalysisWinratesAs = BLACK`，全链路规则统一锁定 **`rules: "chinese-ogs"`**（中国数子 `SCORING_AREA` + 位置全局同形禁着 `KO_POSITIONAL` + `TAX_NONE` + `multiStoneSuicideLegal = false`），彻底消除 KataGo `"chinese"`（实为 `KO_SIMPLE`）与本地 Superko 状态机的合法着分歧。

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
│  │  QueryBudgetTracker (全流程统一查询预算账本)   │  │  │  轻量 PCN + 字典序)    │
│  │  TriStateKoProber (三探针+逐候选访问门禁)      │  │  │  零 KataGo DTO 耦合    │
│  │  BudgetedSubtreeVerifier (原盘复验+严格短路)  │  │  └───────────────────────┘
│  │  SekiStructureChecker (PV定型双活结构校验)    │  │
│  │  LexicographicRanker (隔离未决/最优性标记)    │  │
│  │  TreeDistiller (正解/反驳与带证据级飞轮落盘)   │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │     盘面拓扑与死活框构建层 (Topology/Framing)  │  │
│  │  TopologyAnalyzer (极性解析/原盘规则证明)     │  │
│  │  TsumegoFramer (范围检查/三项不变量/逐盘贴目)  │  │
│  │  KoThreatInjector (四步自检+参考态大劫材库)    │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │        KataGo 异步引擎客户端 (Engine Layer)    │  │
│  │  KataGoAnalysisClient (v1.18.2 / b18c384nbt /│  │
│  │  Process v2 / chinese-ogs / 视角归一化)      │  │
│  └─────────────────────────────────────────────┘  │
└───────────────────────────────────────────────────┘
```

### 2.3 核心目录与命名空间规划 (`namespace tsumego::v1`)
```text
src/
├── common/          # 基础类型：Coord, MoveOrPass, Color, ProblemPolarity, QueryObjectiveMode, SurvivalSemantics, HistoryOrigin, BoardState (chinese-ogs PSK), SgfTree
├── topology/        # 连通块分析、气数计算、攻防极性解析（含kAuto歧义检测）、原盘Benson净活、原盘静态判死、局部急所扫描器
├── framing/         # ROI计算、支持范围校验、FramingError、三项构框不变量、逐探针动态Komi计算器、四步自检三态劫材模板库、先手单官探针
├── engine/          # KataGo v1.18.2 异步子进程客户端（Boost.Process v2 + Asio + simdjson）、Manifest校验、协议DTO、视角归一化与取消延迟埋点
├── solver/          # TsumegoSolverBackend Concept、KataGoFramedSolver、全流程预算账本、三态探针与低访问补查、双活结构校验、严格证明短路、解题方视角排序、反驳树裁剪
└── service/         # 对外C++ SDK头文件、CLI/gRPC服务封装及带证据等级的Phase 2轨迹导出器
bench/
└── datasets/        # 物理隔离且同构去重的调参集（200题）与冻结盲测集（500题 = 380核心 + 120扩展）、engine_manifest.json 与回归评测脚本
```

---

## 三、 核心功能点与接口详细设计

### 功能点 F1：盘面拓扑感知、极性解析、统一历史与原盘规则证明 (`TopologyAnalyzer`)
**职责**：在统一 `chinese-ogs` 规则与显式历史起点下解析目标块、守方颜色、解题方角色与极性；仅在**原题未加框盘面**上满足严格数学充分条件时输出 `kRuleProven`。

1. **目标识别、极性解析与生存语义**：
   * **解析顺序**：先通过泛洪填充与包围拓扑度（或显式 `target_coord` / `target_zone`）确定受攻目标块 `target_chains`、目标区 `target_zone`、防守方颜色 `defender_color` 与解题方角色（`to_play` 是否等于 `defender_color`），再解析 `ProblemPolarity`：
     * 若输入为 `kLive` 或 `kKill`，核验其与 `defender_color` / `to_play` 一致后直接采纳并写入 `SolveReport::resolved_polarity`；
     * 若输入为 `kAuto`：仅当目标块与攻守角色**唯一可判定**时自动解析为 `kLive` 或 `kKill` 并写入 `SolveReport::resolved_polarity`；**若目标块归属、对杀双目标或攻守角色存在歧义，严禁臆测，直接返回 `best_status = kUnknown, evidence_level = kUnresolved, stop_reason = StopReason::kAmbiguousGoal`**。
   * **达标门槛与“至少成劫”语义分离**：不再把“至少成劫”混作攻防极性，而是通过 `QueryObjectiveMode::kFindSatisfyingMove` 搭配明确的 `ProblemPolarity` 与显式解题方视角可接受状态集合 `acceptable_statuses`（位掩码）表达。例如“守方至少成劫”预设须显式列明 `kDefenderFavorableKo`、`kSeki`、`kDefenderUnfavorableKo` 各自是否属于达标集合，严禁依赖枚举底层数值做大小比较猜题意。
   * **生存语义（`SurvivalSemantics`）**：显式区分 `kKeepOriginalChain`（必须保住原受攻棋串）与 `kLiveInZone`（允许弃子后在 `target_zone` 内重活，默认用于倒脱靴与弃子做活）。
2. **历史起点三模式（`HistoryOrigin`，严格对齐 KataGo `v1.18.2` 协议能力）**：
   * `kSetupPosition`（纯摆子新起题，无前置劫禁）：从当前摆子盘面建立新的 PSK 历史起点，本地 `BoardState` 与 KataGo `initialStones`（`moves = []`）100% 一致，写入 `history_assumption = HistoryAssumption::kFreshSetup`。
   * `kGameHistory`（携带可重放前序历史 `history_base_board + pre_moves`）：执行两阶段重放核验——① **原盘历史核验**：本地先在原始 `history_base_board` 上按 `chinese-ogs` 规则重放 `pre_moves`，核对所得盘面、行棋方与禁着状态与 `initial_board` / `to_play` 一致（不一致 → `kUnresolved` + `StopReason::kInvalidHistory`）；通过即确立原始历史有效（`history_assumption = HistoryAssumption::kVerifiedHistory`）。② **加框探针盘重放核验**：在 F2 为每个实际探针盘加框后，**必须在每个探针盘的 `framed_history_base_board` 上再次完整重放 `pre_moves`**，核对所得题面（ROI 与原题棋子）、行棋方及相关劫禁/PSK 禁着与原盘一致后方可提交 KataGo；若原始历史有效但加框盘发生冲突（如历史曾落子后被提的点与人工墙重合），须**保留 `history_assumption = HistoryAssumption::kVerifiedHistory`**，返回 `StopReason::kFramingUnsupported` + `FramingError::kHistoryFrameConflict`。
   * `kKoOnlyWithoutHistory`（仅有摆子与 `initial_ko_point`、缺失完整可重放前序历史）：KataGo `v1.18.2` 无独立 `initialKoPoint` 字段，根节点屏蔽首手回提无法恢复完整 PSK 历史。**默认保守规则**：凡输入为 `kKoOnlyWithoutHistory`，只要无法静态确认结论独立于缺失历史，一律直接返回 `best_status = kUnknown, evidence_level = kUnresolved, stop_reason = StopReason::kIncompleteHistory`，并记录 `history_assumption = HistoryAssumption::kIncompleteKoOnly`。
3. **原盘确定性规则证明算子（Phase 1 唯一 `kRuleProven` 来源）**：
   * **盘面归属铁律**：所有产出 `kRuleProven` 的规则校验，**必须在未加框的原题盘面（原题根盘面，或原盘施加一着合法候选后的未加框子盘面）上独立执行**。即便候选着法由搜索引擎在死活框内发现，也必须回到未加框原盘独立复验通过后方可授予 `kRuleProven`；**严禁将人工铁壁参与成活的 Benson 命中、单条 PV 末端的成活、或有限预算 ROI 搜索结果升级为 `kRuleProven`**。
   * **原盘静态净活（`ProvenAlive` / `kRuleProven`）**：在未加框原盘上运行经典 Benson 算法，仅当防守方目标块（或 `kLiveInZone` 下 `target_zone` 内任一防守方活块，含与区外原盘活棋连通成活者）不依赖任何人工墙即满足 Benson 无条件净活时，标记 `kUnconditionalAlive` + `kRuleProven`。
   * **原盘静态净死（`ProvenDead` / `kRuleProven`）**：
     * **仅对 `SurvivalSemantics == kKeepOriginalChain` 启用**：在未加框原盘上，当且仅当原 `target_chains` 全部被提空、不再存在于棋盘时，判定 `kDead` + `kRuleProven`。
     * **对 `SurvivalSemantics == kLiveInZone` 彻底撤销静态 `ProvenDead`（`kRuleProven`）资格**：即使 `target_zone` 内无守方子、空点连通分量 $\le 2$ 且相邻攻方均有 $\ge 2$ 口外气，若空点紧邻区外守方活棋，守方仍可落子一手接回活棋；因此 `kLiveInZone` 局面严禁静态判死，必须保留搜索验证，预算耗尽返回 `kUnresolved`。
4. **局部战术急所启发器（`FocusMoveScanner`）**：
   * 扫描局部对称中心点、扑吃点、一二路虎口急所，生成排序后的 `heuristic_focus_moves` 列表，供 C++ 控制器在统一预算内构造显式增量聚焦子查询。

---

### 功能点 F2：边界可验证的自适应铁壁死活框与逐探针贴目 (`TsumegoFramer`)
**职责**：将支持范围内的局部残局转化为无脱先诱因、气数保真的 $19 \times 19$ 探针盘面集合，并为**每一块实际探针盘独立配平贴目**；对不支持或无法无损构造的局面显式返回错误码。

1. **支持范围与不可构造错误契约（`FramingError`）**：
   * **Phase 1 支持范围**：角部、边部或局部中腹封闭/半开放死活题，要求 $S_{\text{ROI}} \le 64$（可配置上限）且外围剩余盘面足以容纳双层铁壁、背景平衡填充与满足价值下界的劫材模板。**跨全盘远端征子与超大开放中腹全局作战题不在 Phase 1 保证范围内**。
   * 返回 `Expected<FramedProbeSet, FramingError>`，错误码涵盖：`kRoiTooLarge`、`kOpenLadderEscapeRisk`、`kKoBankInfeasible`、`kFrameInvariantFailed`、`kHistoryFrameConflict`。任一失败均向上返回 `StopReason::kFramingUnsupported`（归入 `kUnresolved`，保留已核验的 `history_assumption`）。
2. **动态 ROI 计算与 `pass` 放行硬约束**：
   * 按最小包围盒外扩 `margin`（封闭方向 `2` 路；半开放方向 `3 ~ 4` 路）；`kGameHistory` 下尽量避开 `pre_moves` 涉及的历史落点。
   * **强制规则**：传给 KataGo `v1.18.2` 的黑白双边 `allowMoves` 除 `ROI ∪ 劫材区合法点` 外，**必须显式包含 `"pass"`，且当 `sente_dame_enabled == true` 时须同步包含中性先手测试单官点**。
3. **外围铁壁、三项构框不变量与中性先手测试单官**：
   * **三项自检不变量**：① *正向*：全部人工铁壁与填充块 100% 通过 Benson 净活自检；② *反向*：原题活跃棋块气数、邻接与眼位拓扑 100% 不变；③ *加框历史重放不变量*（仅 `kGameHistory`）：每个实际探针盘均须通过 `framed_history_base_board + pre_moves` 全量重放核验，所得题面、行棋方与相关劫禁/PSK 禁着须与原盘一致，否则返回 `FramingError::kHistoryFrameConflict`。
   * **中性先手测试单官（可选辅助探针）**：在远离 ROI 与劫材区的隔离边界预留 1 处价值约 `2` 目的对称中立官子点。**必须显式记录启用状态（`sente_dame_enabled`）、`allowMoves` 接线与固定计分约定**：未启用时不占位、不加入 `allowMoves`、不计入贴目；启用时**必须将该单官坐标同时加入 `allow_moves_black` 与 `allow_moves_white`**（否则引擎无法走到该测试点），且该对称空点及保护子对外围差值贡献记为 `0`，确保先手方占得时净增对称收益。
4. **逐探针独立动态贴目配平公式（Per-Probe Dynamic Komi Calibration）**：
   * 固定采用 `rules: "chinese-ogs"`。由于严苛（$\mathcal{B}_{\text{strict}}$）、宽松（$\mathcal{B}_{\text{lenient}}$）、均衡（$\mathcal{B}_{\text{equal}}$）三种探针盘的劫材归属与外围子力分布不同，**必须对每块实际探针盘 $p \in \{\text{strict}, \text{lenient}, \text{equal}\}$ 分别独立计算贴目**：
     * 设探针盘 $p$ 中非 ROI 区（含铁壁、背景蜂窝填充，以及**按已验证参考态计价的劫材库**）黑/白合计点数为 $A_B^{(p)}, A_W^{(p)}$；
     * **劫材库参考计价规则**：每个劫材模板必须声明其参考状态；**仅当模板已通过 F3 四步验证确认“发起并被应答”能产生可重复且与 ROI 局部战斗独立的定型结果时，才按该定型参考态计入 $A_B^{(p)}, A_W^{(p)}$ 配平基线**；对手忽略劫材造成的净损益（`ActualThreatSwing`）是探针要探测的核心效应，**严禁在配平中抵消**。
     * 设 ROI 总面积 $S_{\text{ROI}}$、防守方原题子数 $N_D$、ROI 空点数 $E_{\text{ROI}}$，估算防守方存活时在 ROI 内预期子空 $S_{\text{alive}} \approx N_D + \alpha E_{\text{ROI}}$（初值 $\alpha = 0.55$，随调参集微调），死亡时 $S_{\text{dead}} \approx 0$：
       $$\Delta_{\text{target}} = s_D \cdot \bigl(S_{\text{alive}} - S_{\text{ROI}}\bigr), \quad \text{Komi}_{\text{calibrated}}^{(p)} = \operatorname{clamp}_{[-400, +400]}\Bigl(\operatorname{round}_{0.5}\bigl((A_B^{(p)} - A_W^{(p)}) + \Delta_{\text{target}} + \delta_{\text{sente}}^{(p)}\bigr)\Bigr)$$
       其中防守方为黑时 $s_D = +1$、为白时 $s_D = -1$；$\delta_{\text{sente}}^{(p)}$ 为可选中性先手单官的显式修正项（对称模板下为 `0`）。
   * **饱和防御原则**：定性判定以 **`ownership` 空间张量 + ROI 局部 `scoreLead` 阶跃** 为一等判据，胜率仅作协同参考。

---

### 功能点 F3：四步自检三态可控劫材库注入 (`KoThreatInjector`)
**职责**：在支持构框的盘面上构建可验证、独立计价的劫材环境，辅助估计净活、双活、守方有利劫、守方不利劫与净死。

1. **劫材价值下界与模板四步自动验证**：
   * 在远离 ROI 的隔离填充区内嵌入大块接不归 / 大龙生死级单向本身劫材模块，单边默认配置最多 **3 枚阶梯劫材**（覆盖紧气劫、缓一/二气劫）。每类模板显式记录其参考定型点数（供 F2 逐探针贴目配平）与黑白对称变体。
   * **模板四步可执行验证**（每枚实例化劫材必须全部通过，否则返回 `FramingError::kKoBankInfeasible`）：
     1. **发起合法性**：劫材发起点在 `chinese-ogs` 规则下为合法着法；
     2. **合法应答与参考定型封闭性**：对手存在唯一/明确合法应答，应答后该劫材形成可重复、与 ROI 局部战斗完全独立的定型结果，且不改变 ROI 与其他劫材的气数或眼位；
     3. **忽略后的实际损益验证**：若对手脱先忽略，发起方再补一手产生的可计算子空净损益严格满足：
        $$\text{ActualThreatSwing} > 2 \times S_{\text{ROI}}$$
     4. **独立使用次数验证**：同侧多枚劫材物理隔离、互不共气，实测可独立发起与应答次数与配置（`3 vs 0` 或 `2 vs 2`）完全一致。
2. **三态劫材探针变体（均独立计算贴目）**：
   * **$\mathcal{B}_{\text{strict}}$（严苛探针：守方 0 劫材，攻方 3 劫材）**：守方仍呈存活特征 $\implies$ 指向净活或双活倾向（`kEngineEstimated`）。
   * **$\mathcal{B}_{\text{lenient}}$（宽松探针：守方 3 劫材，攻方 0 劫材）**：严苛态死亡、宽松态翻转存活 $\implies$ 判定为打劫倾向（`kEngineEstimated`）。
   * **$\mathcal{B}_{\text{equal}}$（均衡探针：守方 2 劫材，攻方 2 劫材，按需触发）**：仅在双探针出现打劫翻转且预算充足时追发，区分 **`kDefenderFavorableKo`（守方有利劫 / 守方先手劫）** 与 **`kDefenderUnfavorableKo`（守方不利劫 / 守方后手劫）**，并结合 PV 连续消耗劫材枚数标注紧气劫 / 缓气劫倾向。

---

### 功能点 F4：领域层解耦契约、全流程统一预算与严格证明短路 (`SearchController`)
**职责**：在 Solver 领域层与 Phase 2 解耦；在 Phase 1 内部以统一预算账本编排 KataGo `v1.18.2`（`b18c384nbt`）并发探针、逐候选访问门禁补查、原盘规则复验、严格证明短路与回退全扫。

#### 关键 C++20 接口契约定义
```cpp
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
    kDefenderFavorableKo   = 4, // 守方有利劫（守方先手劫；杀棋题中对攻方不利）
    kSeki                  = 3, // 双活
    kDefenderUnfavorableKo = 2, // 守方不利劫（守方后手劫；杀棋题中对攻方有利）
    kDead                  = 1, // 守方净死
    kUnknown               = 0  // 未决（严禁参与极值排序，须单独隔离）
};

using LifeStatusMask = uint8_t; // 显式可接受状态位掩码（杜绝数值猜题意）

constexpr LifeStatusMask ToStatusBit(LifeStatus s) noexcept {
    return static_cast<LifeStatusMask>(1u << static_cast<uint8_t>(s));
}
constexpr LifeStatusMask kValidDefinedStatusMask =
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
    kRuleTerminated       = 0,  // 原盘确定性规则直接终局
    kSearchConverged      = 1,  // 引擎探针与深化已收敛
    kBudgetExhausted      = 2,  // 全局查询预算耗尽
    kTimeout              = 3,  // 墙钟超时
    kCancelled            = 4,  // 外部取消或严格证明命题成立后的短路取消
    kFramingUnsupported   = 5,  // 死活框、劫材库不可无损构造或加框历史重放冲突
    kEngineError          = 6,  // 底层引擎异常
    kIncompleteHistory    = 7,  // 仅有劫点且无法确认结论独立于缺失的 PSK 前序历史
    kInvalidHistory       = 8,  // pre_moves 原盘重放所得盘面/行棋方/禁着与题面声明不一致
    kAmbiguousGoal        = 9,  // kAuto 无法唯一解析目标块、守方颜色或攻防极性
    kInvalidProblemConfig = 10  // kFindSatisfyingMove 下 acceptable_statuses 为空、含 kUnknown 或含未定义高位
};

enum class FramingError : uint8_t {
    kRoiTooLarge          = 1,
    kOpenLadderEscapeRisk = 2,
    kKoBankInfeasible     = 3,
    kFrameInvariantFailed = 4,
    kHistoryFrameConflict = 5  // 原始历史有效，但加框探针盘重放 pre_moves 冲突
};

struct QueryBudgetConfig {
    uint32_t total_query_budget = 32;           // 全流程总查询硬上限（覆盖根探针+聚焦/低访问补查+Tier-2+回退）
    uint32_t max_focus_queries = 4;             // C++ 显式急所聚焦与低访问补查优先额度
    uint32_t max_tier2_queries = 20;            // Tier-2 深化上限
    uint32_t max_fallback_queries = 18;         // 回退全扫上限（仍受 total_query_budget 剩余额度约束）
    uint32_t min_candidate_visits = 30;         // 初始参考值：每 (候选 × 必需探针) 进入 F5 矩阵的最低 visits（200题调参集标定冻结）
    uint32_t timeout_ms = 5000;
};

struct BudgetUsageStats {
    uint32_t root_probe_queries = 0;
    uint32_t focus_and_refill_queries = 0;      // 急所聚焦 + 低访问必需探针补查
    uint32_t tier2_queries = 0;
    uint32_t fallback_queries = 0;
    uint32_t total_wall_ms = 0;
    std::vector<MoveOrPass> unchecked_candidates; // 因预算/超时未能核查或访问数不足的候选点
};

struct TsumegoProblem {
    BoardState initial_board;
    Color to_play;
    ProblemPolarity polarity = ProblemPolarity::kAuto;
    QueryObjectiveMode objective_mode = QueryObjectiveMode::kFindBestStatus;
    LifeStatusMask acceptable_statuses = 0;     // kFindSatisfyingMove 时必填（如“守方至少成劫”显式指定可接受位掩码）
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki;
    bool optimize_sente_and_score = true;       // 是否承诺在最高生死等级内继续完成先手与 ROI 目数优选
    HistoryOrigin history_origin = HistoryOrigin::kSetupPosition;
    std::optional<BoardState> history_base_board;
    std::vector<MoveOrPass> pre_moves;
    std::optional<Coord> initial_ko_point;
    std::optional<Coord> target_coord;
    std::optional<BitMask361> target_zone;
    QueryBudgetConfig budget;
};

struct MoveEvalSummary {
    MoveOrPass move;
    LifeStatus status = LifeStatus::kUnknown;               // 守方视角原始状态
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved; // 该候选自身真实证据等级（不因他手未决而被降级）
    bool satisfies_target = false;                          // 在 kFindSatisfyingMove 下是否落入 acceptable_statuses
    bool is_sente_solver = false;                           // 解题方是否先手定型
    double roi_score_lead_solver = 0.0;                     // 解题方视角 ROI 局部目数期望（越大对解题方越有利）
    std::string solver_facing_label;                        // 解题方视角可读标签（如杀棋题将 kDefenderUnfavorableKo 译为“攻方有利劫”）
    bool is_suboptimal = false;
    std::vector<MoveOrPass> pv;
};

struct SolveReport {
    std::optional<ProblemPolarity> resolved_polarity; // kAuto 唯一解析后的实际极性（kLive/kKill），歧义时为空
    LifeStatus best_status = LifeStatus::kUnknown;    // 主推荐着法 best_moves[0] 的状态（守方视角）
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved; // 主推荐着法 best_moves[0] 自身的真实证据等级
    std::optional<MoveOrPass> goal_proving_move;      // 当且仅当 status_goal_achieved == true 时非空，按 F5 规则指明 kRuleProven 证明着（kFindSatisfyingMove 证明成功时恒等于 best_moves[0].move）
    bool all_candidates_evaluated = false;            // unresolved_moves 与 unchecked_candidates 是否均为空（评估覆盖完整，不等于最优性已证实）
    bool root_optimality_confirmed = false;           // 仅在能严格证明不存在更高等级且满足本次同级优选要求时为 true（达标仅证出非最高档或仅引擎估计全覆盖时均为 false）
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    bool status_goal_achieved = false;                // 是否存在原盘 kRuleProven 候选证明当前查询目标成立（达标模式证出非最高档时此项为 true，但 root_optimality_confirmed 仍可为 false）
    bool tiebreak_optimization_completed = false;     // 同级先手与 ROI 局部目数优选是否已完成
    std::optional<FramingError> framing_error;
    bool is_sente_solver = false;                     // 镜像主推荐着法 best_moves[0].is_sente_solver
    double roi_score_lead_solver = 0.0;               // 镜像主推荐着法 best_moves[0].roi_score_lead_solver
    std::vector<MoveEvalSummary> best_moves;          // 包含原盘 kRuleProven 候选（免受访问门禁限制）及通过访问门禁且已定性的引擎估计候选
    std::vector<MoveEvalSummary> unresolved_moves;    // 单独隔离保存的超时/低访问/未决引擎候选
    BudgetUsageStats budget_stats;
    SgfTree solution_sgf;
    TrajectoryRecord flywheel_record;                 // 显式继承 goal_proving_move、单候选证据级、all_candidates_evaluated、root_optimality_confirmed 与 manifest 哈希
};

// Phase 1 与 Phase 2 领域层解耦的核心 C++20 Concept（零 KataGo DTO 泄露）
template <typename S>
concept TsumegoSolverBackend = requires(
    S& solver, const TsumegoProblem& problem, std::stop_token st) {
    { solver.async_solve(problem, st) } -> std::same_as<boost::asio::awaitable<SolveReport>>;
};

// ---------------- 以下为 Phase 1 内部 KataGo v1.18.2 客户端契约 ----------------

struct KataGoOverrideSettings {
    double wide_root_noise = 0.08;
};

struct KataGoQuery {
    std::string query_id;
    std::string rules = "chinese-ogs";          // 锁定 AREA + KO_POSITIONAL
    BoardState initial_framed_board;            // 固定初始死活框盘面（kGameHistory 时为通过加框重放核验的 framed_history_base_board）
    std::vector<MoveOrPass> moves;              // 仅用于 kSetupPosition(展开路径) 或双重核验通过的 kGameHistory(pre_moves + 展开路径)；v1.18.2 无 initialKoPoint 字段
    Color initial_player;
    float calibrated_komi;                      // 针对本探针盘独立计算，0.5 步长对齐，范围 [-400, +400]
    uint32_t max_visits = 800;
    bool include_ownership = true;
    bool include_moves_ownership = true;
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> allow_moves_black;  // ROI ∪ 黑劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    std::vector<MoveOrPass> allow_moves_white;  // ROI ∪ 白劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    uint32_t allow_until_depth = 30;
};

struct MoveEvalInfo {
    MoveOrPass move;
    uint32_t visits = 0;
    double winrate_defender = 0.0;              // Adapter 基于 BLACK 视角归一化为防守方视角
    double score_lead_defender = 0.0;
    double policy_prior = 0.0;
    std::vector<MoveOrPass> pv;
    std::optional<std::array<float, 361>> ownership_defender;
};

struct KataGoResult {
    uint32_t root_visits = 0;                   // 来自 KataGo rootInfo.visits（补查单步子查询时直接绑定为该候选 m 在探针 p 上的实际 visits）
    double root_winrate_defender = 0.0;
    double root_score_lead_defender = 0.0;
    std::optional<std::array<float, 361>> root_ownership_defender; // 来自顶层 ownership；提前终止或缺失时为 nullopt
    std::vector<MoveEvalInfo> move_infos;
};

class IKataGoClient {
public:
    virtual ~IKataGoClient() = default;
    virtual boost::asio::awaitable<KataGoResult> async_analyze(
        const KataGoQuery& query, std::stop_token st) = 0;
};

} // namespace tsumego::v1
```

#### 全流程统一预算、访问门禁与严格证明短路流程
1. **全局预算账本（`QueryBudgetTracker`）**：
   * 强制控制 `root_probe_queries + focus_and_refill_queries + tier2_queries + fallback_queries <= total_query_budget`（常规默认 `32`，高段模式 `64`），任何阶段耗尽预算立即停止发起新查询，并把未核查候选记入 `unchecked_candidates`。
2. **Tier-1 根节点并发双探 + 按需第三探针 + 低访问补查门禁**：
   * 并发投递 $\mathcal{B}_{\text{strict}}$（0 vs 3，使用 $\text{Komi}_{\text{calibrated}}^{(\text{strict})}$）与 $\mathcal{B}_{\text{lenient}}$（3 vs 0，使用 $\text{Komi}_{\text{calibrated}}^{(\text{lenient})}$）；若呈现打劫翻转且预算充足，追发 $\mathcal{B}_{\text{equal}}$（2 vs 2，使用 $\text{Komi}_{\text{calibrated}}^{(\text{equal})}$）。
   * **原盘规则独立复验（免受访问门禁限制）**：对根合法候选（含搜索发现的候选着法），在未加框原盘执行该步落子后调用 F1 确定性算子；一旦原盘独立复验通过，**该候选直接获得 `kRuleProven` 并直接进入 `best_moves` 候选集，不受 KataGo 访问数门禁限制**（例如原盘已证杀，即便引擎仅访问 1 次且无补查预算，也必须保留该证杀候选）。
   * **逐 `(候选着法 × 必需探针)` 访问数与归属度门禁（仅作用于引擎估计路径）**：
     * 对未获原盘 `kRuleProven` 的候选着法 $m$，进入 F5 引擎定性矩阵前必须检查其在**所有必需探针**（基础判别需 $\mathcal{B}_{\text{strict}}$ 与 $\mathcal{B}_{\text{lenient}}$，打劫细分还需 $\mathcal{B}_{\text{equal}}$）上的记录是否同时满足：`visits(m, p) >= min_candidate_visits` 且 `ownership_defender.has_value()`。
     * 若任一必需探针不足：预算允许时发增量单步子查询（`moves = pre_moves + [m]`）补查；**由于补查回包的 `move_infos` 描述的是对手应手，适配器必须读取新根的 `KataGoResult::root_visits`（`rootInfo.visits`）与顶层 `KataGoResult::root_ownership_defender`（是否非空）并绑定至 `(m, p)`**！若预算不足，或补查因超时/取消提前结束导致实际 `root_visits < min_candidate_visits` 或 `!root_ownership_defender.has_value()`，该候选仍进入 `unresolved_moves`（`kUnknown` + `kUnresolved`），严禁强行定性。
3. **Tier-2 预算受控显式子树验证与严格证明短路**：
   * **历史保真与防误复用置换表**：始终固定通过加框重放核验的 `framed_history_base_board` 并增量传递 `moves`；Zobrist 置换表键混入棋盘状态 + 行棋方 + 简单劫禁点 + PSK 路径位置哈希。
   * **严格证明绑定的 OR / AND 协作式短路取消**：
     * **OR 节点（解题方回合）**：单手证败（如做活证死、杀棋证活）仅排除该单一候选，绝不取消兄弟查询。
     * **`status_goal_achieved` 与 `goal_proving_move` 的严格定义（仅 `kRuleProven` 可置真）**：
       * 入口前置校验：若 `objective_mode == kFindSatisfyingMove`，须先校验 `acceptable_statuses != 0` 且 `(acceptable_statuses & ~kValidDefinedStatusMask) == 0`（禁止空集合、禁止包含 `kUnknown` 或未定义高位）；不满足则立即返回 `kUnknown` + `kUnresolved` + `StopReason::kInvalidProblemConfig`；
       * 若 `objective_mode == kFindSatisfyingMove`：存在候选 $m^*$ 获得 **`kRuleProven`** 且 `(acceptable_statuses & ToStatusBit(status(m^*))) != 0` 时，置 `status_goal_achieved = true`，并按 F5 确定性排序在已证达标着中定格 **`goal_proving_move`**（恒等于 `best_moves[0].move`）；
       * 若 `objective_mode == kFindBestStatus`：存在候选 $m^*$ 获得 **`kRuleProven`** 达到当前极性的**理论最高档**（`kLive` 为 `kUnconditionalAlive`、`kKill` 为 `kDead`），或已通过严格规则证明排除全部更高档位并证出当前最高可达档时，置 `status_goal_achieved = true`，并按 F5 确定性排序在已证最高档候选中定格 **`goal_proving_move`**；
       * **仅有 `kEngineEstimated` 结论时，绝不置 `status_goal_achieved = true`，绝不触发基于“已证成功”的兄弟取消**，而是按收敛（`kSearchConverged`）或预算/超时自然结束并保留 `kEngineEstimated`。（注：`kLiveInZone` 杀棋题因无静态规则判死，较少触发证明短路，属于确保严谨性的合理代价。）
     * **唯一合法短路公式**：
       `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`
       （无论是否开启先手与目数优选，`status_goal_achieved == true` 均为必要前提；关闭优选时达成严格证明目标即可短路，开启优选时须同时完成同级优选。注意：`kFindSatisfyingMove` 证出非理论最高档时允许按本公式结束达标查询，但绝不因此将 `root_optimality_confirmed` 置 `true`，详见 F5。）
     * **AND 节点（对手回合，对称规则）**：仅当对手在原盘独立复验下证出一手推翻解题方目标等级的 `kRuleProven` 反驳着法时，才可短路取消对手的其余应手。
4. **回退全扫（Fallback Sweep）的预算截断规则**：
   * 仅在常规搜索未找到可行解时按剩余预算与 `max_fallback_queries` 较小值触发，按启发分与先验降序探测前 `remaining` 个合法空点，余者记入 `unchecked_candidates` 并标 `kBudgetExhausted`。

---

### 功能点 F5：统一结构校验的双活/定性矩阵、最优性分离排序与变化图提炼
**职责**：消除“两眼/可独立活 + 外侧公气”误判双活，明确区分单手证据与全局最优性，输出解题方视角的可读解答。

1. **共享双活结构校验（`CheckSekiStructure`）与多维定性判定矩阵**：
   * **原盘规则证明优先（直通候选集）**：凡 F1 在未加框原盘命中 `ProvenAlive` / `ProvenDead`，直接输出 `kUnconditionalAlive` / `kDead` + **`EvidenceLevel::kRuleProven`** 并直接进入 `best_moves`（免受引擎访问数门禁限制）。
   * **引擎估计低访问门禁**：仅针对未获原盘证明的引擎估计候选；未通过 `(候选 × 必需探针)` 最低访问数（根 `move_infos[m].visits` 或补查 `root_visits`）与归属度存在性检查者，直接标 `kUnknown` + `kUnresolved`，不进入下表。
   * **共享结构校验 `CheckSekiStructure`（`kUnconditionalAlive` 行与 `kSeki` 行共用同一实现，所有搜索结论上限均为 `kEngineEstimated`）**：
     * 公气中立特征（守方棋子 $\overline{O}_{\text{target}} \ge \theta_{\text{alive}}$、攻方内圈 $\overline{O}_{\text{attacker\_inner}} \le -\theta_{\text{alive}}$、相邻公气空点存在 $|O_{\text{dame}}| < \theta_{\text{dame}}$，初值 `0.60 / 0.35`，200 题调参集标定冻结）**仅作为触发 `CheckSekiStructure` 的初筛信号，绝不直接判双活**！
     * 触发后，针对一期支持的典型棋形，在**已定型的主变化（PV）终点局面**上识别具体的防守方目标块与紧邻攻方内圈块，执行三步校验：
       1. 检查守方目标块在定型终点是否已独立形成两只真眼或原盘 Benson 净活（若是 → 返回 **`kNotSeki`**，消除“首手尚无两眼但后续可独立做活、外侧有公气”误判）；
       2. 检查双方是否共同依赖共享公气维持生存，并逐一模拟任一方填入共享公气后的合法应手与提子结果（**严禁仅凭“填气后单手自打吃”或一条未定型的截断 PV 判双活**，需排除自打吃为有效破眼/倒扑手筋的情况）；
       3. 返回三值结果：**`kNotSeki`**（可独立活）、**`kLikelySeki`**（双活相互依存成立，证据级上限 `kEngineEstimated`）或 **`kIndeterminate`**（PV 截断或手筋未判清 → 落入 `kUnknown` + `kUnresolved`）。

   | $\mathcal{B}_{\text{strict}}$ (0 vs 3) | $\mathcal{B}_{\text{lenient}}$ (3 vs 0) | $\mathcal{B}_{\text{equal}}$ (2 vs 2，按需) | 空间归属度（阈值初值，随 `b18c384nbt` 标定冻结）与共享结构校验 | 定性结果（守方视角）与证据级上限 |
   | :--- | :--- | :--- | :--- | :--- |
   | 目标存活 | 目标存活 | — | $\overline{O}_{\text{target}} \ge 0.65$，且（无公气中立触发 **或** `CheckSekiStructure == kNotSeki`） | `kUnconditionalAlive` (`kEngineEstimated`) |
   | 稳定无跃变 | 与严苛态 ROI 归属/目数差 $< 0.1$ | — | 公气中立触发（$\overline{O}_{\text{target}} \ge 0.60$、$\overline{O}_{\text{attacker\_inner}} \le -0.60$、$|O_{\text{dame}}| < 0.35$）**且** `CheckSekiStructure == kLikelySeki` | `kSeki` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **守方存活 / 首提占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态守方占优 | `kDefenderFavorableKo` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **守方死亡 / 攻方占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态攻方占优 | `kDefenderUnfavorableKo` (`kEngineEstimated`) |
   | 目标死亡 | 目标死亡 | — | $\overline{O}_{\text{target}} \le -0.65$ | `kDead` (`kEngineEstimated`) |
   | 其余模糊/冲突/低访问/`kIndeterminate`/构框失败 | — | — | 不满足置信条件或双活结构未判清 | `kUnknown` (**`kUnresolved`**) |

2. **隔离未决、全局最优性严格真值表与全分支主推荐排序（`LexicographicRanker`）**：
   * **第 0 步：未决候选隔离、`all_candidates_evaluated` 与 `root_optimality_confirmed` 精确真值表**
     * 所有 `status == kUnknown || evidence_level == kUnresolved` 的候选移入 `SolveReport::unresolved_moves`，严禁参与极值排序；若全部候选未决，直接返回 `best_status = kUnknown, evidence_level = kUnresolved, goal_proving_move = std::nullopt, status_goal_achieved = false, all_candidates_evaluated = false, root_optimality_confirmed = false`。
     * 正交设置两个根级状态标志：
       1. **`all_candidates_evaluated`**：当且仅当 `unresolved_moves.empty() && budget_stats.unchecked_candidates.empty()` 时为 `true`（仅表示评估覆盖完整，不代表最优性已获证明）。
       2. **`root_optimality_confirmed`**：**仅在“`status_goal_achieved == true`、能严格证明不存在更高 `LifeStatus` 档位、且已满足本次同级优选要求”同时成立时置 `true`**，严格采用以下真值表（与下方 S1–S9 及 L1 断言一一对应）：
          * **情况 A（置 `true`）**：同时满足三项前提——① `status_goal_achieved == true`（主推荐已证明满足当前查询目标）；② 存在严格规则证明排除“任何其他合法根着可达到更高 `LifeStatus` 档位”的可能（即 `best_moves[0]` 自身为 `kRuleProven` 且达到当前 `resolved_polarity` 的**理论最高档** `kUnconditionalAlive` / `kDead`，或已通过 `kRuleProven` 严格排除全部更高档位并证出可证最高档）；③ 已满足本次查询的同级优选要求：
            * 若 `optimize_sente_and_score == false`：无需同级优选，即已满足（此时即便另有候选因合法短路未查或超时，也不可能超越理论最高档，如 S2a、S2b、S5a）；
            * 若 `optimize_sente_and_score == true`：须同时满足 `tiebreak_optimization_completed == true`、`all_candidates_evaluated == true`，且不存在任何未被严格排除的候选能在同级先手/目数上超越 `best_moves[0]`（若同级先手/目数仅靠引擎估计比较，或 `best_moves[0]` 本身为 `kEngineEstimated`，仍不得置 `true`）。
          * **情况 B（置 `false`）**：存在以下任一情形即置 `false`，同时**保留各已评估候选自身真实的 `evidence_level`（严禁降级）**：
            * **B1（达标查询未达成最高档证明）**：① `kFindSatisfyingMove` 允许多个生死等级，A 仅以 `kRuleProven` 证出其中**非理论最高档**（如允许 `{净活, 双活}` 时 A 证出 `kSeki`）且仍有未查/未决/未严格排除达更高档的候选 B → 允许返回 A、置 `status_goal_achieved = true`、`goal_proving_move = A` 并结束达标查询，但 **`root_optimality_confirmed = false`**（如 S3）；② `kFindSatisfyingMove` 下唯一已定性候选 A 虽获 `kRuleProven` 但未落入 `acceptable_statuses`（如仅接受双活而 A 证出净活、B 超时）→ 保留 A 的 `kRuleProven` 与 `satisfies_target = false`，且 `status_goal_achieved = false`、`goal_proving_move = std::nullopt`、**`root_optimality_confirmed = false`**（如 S7b）；
            * **B2（同级优选未获严格证实）**：A 虽证出理论最高档，但 `optimize_sente_and_score == true` 且存在未查/超时候选（S5b），或同级先手/目数仍依赖引擎估计（S1、S4）→ **`root_optimality_confirmed = false`**。
          * **情况 C（置 `false`）**：全部候选均已查完（`all_candidates_evaluated == true`），但所有候选最高仅为 `kEngineEstimated` → 评估覆盖完整，但 `status_goal_achieved = false`、`goal_proving_move = std::nullopt`、**`root_optimality_confirmed = false`**（如 S6、S7a、S8、S9）。
   * **解题方视角统一评分与可读展示**：
     * 显式函数 `StatusRank(status, resolved_polarity, preference_order)` 仅接受已定性状态，**杀棋题严格反转“应用本题 `preference_order` 之后的守方排序序列”**：
       * `kFavorableKoOverSeki`（默认）：
         * `kLive`：`kUnconditionalAlive(5) > kDefenderFavorableKo(4) > kSeki(3) > kDefenderUnfavorableKo(2) > kDead(1)`；
         * `kKill`：`kDead(5) > kDefenderUnfavorableKo(4) > kSeki(3) > kDefenderFavorableKo(2) > kUnconditionalAlive(1)`；
       * `kSekiOverKo`（单题覆写）：
         * `kLive`：`kUnconditionalAlive(5) > kSeki(4) > kDefenderFavorableKo(3) > kDefenderUnfavorableKo(2) > kDead(1)`；
         * `kKill`：**`kDead(5) > kDefenderUnfavorableKo(4) > kDefenderFavorableKo(3) > kSeki(2) > kUnconditionalAlive(1)`**（明确守方有利劫排在双活之前，因对攻方而言逼成有利劫优于让守方稳定双活）。
       * `kFindSatisfyingMove` 下使用类型安全的 `satisfies_target = (acceptable_statuses & ToStatusBit(status)) != 0` 判定达标，优先检查 `satisfies_target` 再按上述秩次排序。
     * **解题方展示翻译**：`MoveEvalSummary::solver_facing_label` 与 SGF 注解明确将守方视角劫翻译为解题方收益（例如杀棋题中 `kDefenderUnfavorableKo` 标注为“守方不利劫（对攻方有利）”）。
     * **ROI 局部目数统一转换至解题方视角**：
       $$\text{roi\_score\_lead\_solver} = \begin{cases} +\text{roi\_score\_lead\_defender}, & \text{resolved\_polarity == kLive} \\ -\text{roi\_score\_lead\_defender}, & \text{resolved\_polarity == kKill} \end{cases}$$
   * **全分支主推荐选择规则与确定性破平（完整覆盖 `(objective_mode, status_goal_achieved, optimize_sente_and_score)` 全部 8 种组合）**：
     * **顶层字段镜像不变量与确定性破平边界**：
       * `SolveReport::best_status`、`SolveReport::evidence_level`、`SolveReport::is_sente_solver`、`SolveReport::roi_score_lead_solver` **在全部规则下始终如实镜像主推荐着法 `best_moves[0]`**（绝不因 `status_goal_achieved == false` 而把已证首选的 `kRuleProven` 降级为 `kEngineEstimated`）。
       * **顺序不变性与提前短路边界**：当**参与排序的候选集合及其评估结果相同**时，所有规则均以**固定棋盘坐标序（`MoveOrPass` 规范索引升序，即 `(row, col)` 升序、`pass` 置末）**作为最终破平键，保证异步回包顺序不改变首选坐标；若在 `optimize_sente_and_score == false` 且存在多个可证成功着法时触发合法提前短路取消其余兄弟查询（改变了实际入围排序的候选集合），允许返回率先完成证明的着法，仍须严格满足 `best_moves[0].move == goal_proving_move` 与 `kRuleProven` 契约（见 S2b）。
     * **规则 1（达标查询以证明成功结束：`objective_mode == kFindSatisfyingMove && status_goal_achieved == true`，无论 `optimize_sente_and_score` 开关）**：
       * **主推荐必须具有达标证明**：将全部**已证达标着**（`evidence_level == kRuleProven && satisfies_target == true`）置于 `best_moves` 最前，并强制保持 `SolveReport::goal_proving_move == best_moves[0].move`、`SolveReport::evidence_level == kRuleProven`；
       * 当 **`optimize_sente_and_score == true`** 时：在**已证达标着之间**按完整四级字典序（`StatusRank` 降序 → `is_sente_solver` 优先 → `roi_score_lead_solver` 降序 → PV 最简明 → 固定棋盘坐标序升序）排定 `best_moves[0]`；未获证明的候选（即便 `kEngineEstimated` 预计多得 1 目）仍可排在已证达标着之后作为参考（保持其真实 `kEngineEstimated`），**绝不得取代 `best_moves[0]`**；
       * 当 **`optimize_sente_and_score == false`** 时：若首个已证达标着率先返回并合法短路取消其余候选，则直接推荐该率先完成的已证达标着（被取消候选按实际回包记入 `unresolved_moves` 或 `unchecked_candidates`）；若多个已证达标着均已返回参与排序，则按 `StatusRank` 降序 → 固定棋盘坐标序升序选定唯一 `best_moves[0]`。
     * **规则 2（开启同级优选的其余模式：`optimize_sente_and_score == true` 且不属规则 1，即 `kFindBestStatus` 全部场景及 `kFindSatisfyingMove && !status_goal_achieved`）**：
       * 对全部已定性候选按以下四级字典序排定 `best_moves`（统一取最大，最后以固定棋盘坐标序升序破平）：
         1. 达标标记（仅 `kFindSatisfyingMove`：`satisfies_target == true` 优先）及 `StatusRank` 降序；
         2. `is_sente_solver` 优先（先手 > 后手）；
         3. `roi_score_lead_solver` 降序（同级落后超过 `0.6` 目则标 `is_suboptimal = true`）；
         4. `evidence_level` 降序（`kRuleProven > kEngineEstimated`）→ PV 最简明（步数更少）→ 固定棋盘坐标序升序。
       * **双字段防混淆契约**：在 `kFindBestStatus && status_goal_achieved == true && optimize_sente_and_score == true` 下，若同级估计收益更高的候选 B（`kEngineEstimated`，如预计多得 1 目）排在已证候选 A（`kRuleProven`）之前成为 `best_moves[0]`，则允许推荐 B，同时 `SolveReport::evidence_level` 必须如实填写 **`best_moves[0]` 自身的 `kEngineEstimated`**，而 **`SolveReport::goal_proving_move` 明确指向最优已证着法 A**（A 在 `best_moves` 中保持 `kRuleProven`），彻底杜绝调用方将 B 误读为已证明着法；当 `status_goal_achieved == false` 时（S8、S9），`SolveReport::evidence_level = best_moves[0].evidence_level`、`goal_proving_move = std::nullopt`、`root_optimality_confirmed = false`。
     * **规则 3（关闭同级优选的其余模式：`optimize_sente_and_score == false` 且不属规则 1，补齐一期常规引擎估计路径）**：
       * **3a（`kFindBestStatus && status_goal_achieved == true`）**：以达到最高可证档的 `kRuleProven` 候选置顶（触发合法短路时返回率先证出最高档者；多手均已返回排序时按固定棋盘坐标序升序破平），`best_moves[0].move == goal_proving_move`、`SolveReport::evidence_level = kRuleProven`；
       * **3b（`kFindBestStatus && status_goal_achieved == false`，一期正常引擎估计路径）**：不比较先手与目数，严格按 **`StatusRank` 降序 → `evidence_level` 降序 → 固定棋盘坐标序升序** 选定 `best_moves[0]`；报告如实镜像 `SolveReport::evidence_level = best_moves[0].evidence_level`（全估计时为 `kEngineEstimated`），且 `status_goal_achieved = false`、`goal_proving_move = std::nullopt`、`root_optimality_confirmed = false`；
       * **3c（`kFindSatisfyingMove && status_goal_achieved == false`，尚无已证达标着）**：先检查 `acceptable_statuses`（`satisfies_target == true` 优先），再按 **`StatusRank` 降序 → `evidence_level` 降序 → 固定棋盘坐标序升序** 选定 `best_moves[0]`；报告如实镜像 **`SolveReport::evidence_level = best_moves[0].evidence_level`**（全估计时为 `kEngineEstimated`；若首选本身为未落入 `acceptable_statuses` 的 `kRuleProven` 候选，如 S7b，则保留 `kRuleProven` 与 `satisfies_target == false`，绝不降级），同时 `status_goal_achieved = false`、`goal_proving_move = std::nullopt`、`root_optimality_confirmed = false`。
   * **F5 与 L1 共享的全 8 组合输入—预期契约表（S1–S9，完整覆盖 `(objective_mode, status_goal_achieved, optimize_sente_and_score)` 全部 8 种组合；以 `resolved_polarity = kLive`、默认 `kFavorableKoOverSeki` 为例，`kKill` 对称）**：

     | 场景编号 | 模式与优选开关（所属规则） | 输入候选与回包情景（均为合法根候选） | `best_moves[0]` | `SolveReport::evidence_level` | `goal_proving_move` | `status_goal_achieved` | `root_optimality_confirmed` | 顺序边界与附加契约说明 |
     | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
     | **S1** | `kFindSatisfyingMove` + `optimize = true`（规则 1） | `acceptable = {净活, 双活}`；A=`kRuleProven(净活)`，B=`kEngineEstimated(净活, +1目)`，全部查完（交换 A/B 回包顺序） | **`A`** | `kRuleProven` | **`A`** | `true` | **`false`** | 达标证明优先，B 排在 A 后保留 `kEngineEstimated`；若另有多手已证达标着（如 A1 与多 1 目的 A2），则在已证达标着间选 A2，未证 B 仍不得取代 `best_moves[0]` |
     | **S2a** | `kFindSatisfyingMove` + `optimize = false`（规则 1） | `acceptable = {净活, 双活}`；单已证着 A=`kRuleProven(净活)`（理论最高档），B=`kEngineEstimated(净活, +1目)`（交换 A/B 回包顺序） | **`A`** | `kRuleProven` | **`A`** | `true` | **`true`** | **A 先返回**并合法取消 B 时仅断言 A 的证明与推荐，B 按实际取消回包记录；**B 先返回**时不得短路，待 A 返回后仍选 A 且 B 保留 `kEngineEstimated` |
     | **S2b** | `kFindSatisfyingMove` + `optimize = false`（规则 1） | `acceptable = {净活, 双活}`；**双已证达标着** A=`kRuleProven(净活)`、B=`kRuleProven(净活)`（交换 A/B 回包顺序） | 短路时：**先返者**<br>双返时：**坐标序更小者** | `kRuleProven` | 恒等于 **`best_moves[0]`** | `true` | **`true`** | 区分提前短路与同集合破平：发生合法短路时，两次均须返回已证达标着且 `goal_proving_move == best_moves[0].move`（不强求坐标相同）；两手均已返回参与排序时，按固定坐标序破平结果完全一致 |
     | **S3** | `kFindSatisfyingMove` + `optimize = false`（或 `true`）（规则 1） | `acceptable = {净活, 双活}`；A=`kRuleProven(双活)`（非理论最高档），另有候选 B 未查/超时 | **`A`** | `kRuleProven` | **`A`** | **`true`** | **`false`** | 可结束达标查询并返回已证达标着 A，但尚无证据排除 B 达 `净活`，故 `root_optimality_confirmed` 必为 `false`（Phase 1 L1 用规则单测桩验证该领域契约） |
     | **S4** | `kFindBestStatus` + `optimize = true`（规则 2） | A=`kRuleProven(净活)`，B=`kEngineEstimated(净活, +1目)`，全部查完（交换 A/B 回包顺序） | **`B`** | **`kEngineEstimated`** | **`A`** | `true` | **`false`** | 求最佳等级且开启优选允许推荐收益更高的 B，`SolveReport::evidence_level` 如实填 B 的 `kEngineEstimated`，`goal_proving_move` 明确指向 A 且 A 保留 `kRuleProven` |
     | **S5a / S5b** | `kFindBestStatus` + `optimize = false`（规则 3a）/ `true`（规则 2） | A=`kRuleProven(净活)`（理论最高档），B 超时未决 | **`A`** | `kRuleProven` | **`A`** | `true` | **S5a: `true`**<br>**S5b: `false`** | 两例均 `all_candidates_evaluated == false` 且保留 A 的 `kRuleProven`；S5a 关闭优选不可能被超越，S5b 开启优选未完成同级核查故为 `false` |
     | **S6** | `kFindBestStatus` + `optimize = false`（规则 3b） | 纯引擎估计（无规则证明）：① A 估 `净活`、B 估 `双活`；② A、B 同估 `净活`（分别交换回包顺序） | ① **`A`**<br>② **坐标序更小者** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 参与排序候选集相同：按 `StatusRank > evidence_level > 固定棋盘坐标序` 选定唯一首选，交换顺序结果不变；全查完时 `all_candidates_evaluated == true` 但最优性仍为 `false` |
     | **S7a** | `kFindSatisfyingMove` + `optimize = false`（规则 3c） | 纯引擎估计（无规则证明），`acceptable = {净活, 双活}`：① A 估 `双活`（达标）、B 估 `守方有利劫`（不达标但默认秩次更高）；② A、B 同估 `双活`（分别交换回包顺序） | ① **`A`**<br>② **坐标序更小者** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 规则 3c：先检 `acceptable_statuses`（达标双活优先于不达标有利劫）再按 `StatusRank > evidence_level > 固定棋盘坐标序` 破平，同候选集下交换顺序结果不变 |
     | **S7b** | `kFindSatisfyingMove` + `optimize = false`（规则 3c 证据镜像边界） | `acceptable = {双活}`（仅接受双活）；A=`kRuleProven(净活)`（不达标），B 超时未决 | **`A`** | **`kRuleProven`** | **`nullopt`** | **`false`** | **`false`** | A 是唯一已定性候选成为首选，但 `best_moves[0].satisfies_target == false`；顶层严格镜像 A 的 `kRuleProven`（不降级为估计），同时向调用方明确“已证净活但目标双活尚未找到” |
     | **S8** | `kFindBestStatus` + `optimize = true`（规则 2 无证明路径） | 纯引擎估计（无规则证明）：A=`kEngineEstimated(净活, 后手, 0目)`，B=`kEngineEstimated(净活, 先手, +1目)`，全部查完（交换 A/B 回包顺序） | **`B`** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 补齐“求最佳等级 + 开启优选 + 无规则证明”组合：同候选集按四级字典序选出先手高目数 B，交换顺序结果不变；`all_candidates_evaluated == true` 但 `root_optimality_confirmed == false` |
     | **S9** | `kFindSatisfyingMove` + `optimize = true`（规则 2 无证明达标路径） | 纯引擎估计（无规则证明），`acceptable = {净活, 双活}`：A=`kEngineEstimated(双活, 先手, +1目)`（达标）、B=`kEngineEstimated(双活, 后手, 0目)`（达标）、C=`kEngineEstimated(守方有利劫, 先手, +3目)`（不达标），全部查完（交换回包顺序） | **`A`** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 补齐“达标查询 + 开启优选 + 无达标证明”组合：先按 `satisfies_target` 排除不达标 C，再在达标估计着 A/B 间按四级字典序选先手高目数 A，同候选集交换顺序结果不变 |
3. **教学反驳树提炼与带证据级轨迹落盘（`TreeDistiller`）**：
   * 提炼正解主线与 Top-3 诱错反驳分支（过滤劫材区、先手单官与无意义单官），输出带守方视角原始状态与解题方视角解说的多分支 SGF；
   * `TrajectoryRecord`（JSONL）强制写入 `goal_proving_move`、单候选 `evidence_level`、根 `all_candidates_evaluated` 与 `root_optimality_confirmed`、`resolved_polarity`、`stop_reason`、`history_assumption`、`budget_stats` 与 `engine_manifest` 哈希，供 Phase 2 严格隔离训练标签。

---

## 四、 本期项目实现重点与技术难点攻关

### 难点 1：死活框围墙“借气畸变”、逐探针贴目漂移与不可构造防线
* **问题描述**：外围墙过近会错误借气；不同劫材库探针盘若共用同一贴目，会因外围子力差异引起基线漂移进而把非劫题误判成打劫；大 ROI 或历史落点与人工墙重合会导致构框失效。
* **攻关方案**：
  1. **支持范围前置拦截 + 三项构框不变量校验**：检查 `S_ROI <= 64` 与远端征子风险，构框后校验人工块 100% Benson 净活、原题活跃块气数不变、以及每个加框探针盘 `pre_moves` 重放无冲突（冲突归 `kHistoryFrameConflict` 且保留 `kVerifiedHistory`）。
  2. **逐探针独立配平 + 四步自检劫材库**：每枚劫材验证发起、应答定型独立性、脱先损益 $> 2 \times S_{\text{ROI}}$ 与独立次数；每块探针盘独立按验证后的参考定型态配平贴目，彻底杜绝切换劫材库引发的外围基线漂移。

### 难点 2：古典死活“盲点妙手”与低访问候选噪声隔离（兼容 `v1.18.2`）
* **问题描述**：极低先验妙手易被 PUCT 饿死；同时根节点 `includeMovesOwnership` 对低访问数（如 1~5 visits）候选的归属度噪声极大，直接套用定性矩阵会造成大量假劫/假活误判。
* **攻关方案**：
  1. **根节点噪声 + C++ 显式聚焦与低访问补查门禁**：在 `overrideSettings` 设置 `wideRootNoise = 0.08 ~ 0.12`；所有候选进入 F5 矩阵前须通过 `(候选 × 必需探针)` 的 `min_candidate_visits` 门禁，不足则在预算内补发增量单步查询，余额不足则记未决。
  2. **预算受控回退全扫**：常规搜索无可行解时，在剩余 `total_query_budget` 内按启发分与先验降序探测 ROI 空点，超额未查点写入 `unchecked_candidates` 并置 `root_optimality_confirmed = false`。

### 难点 3：中国数子位置全局同形规则（`chinese-ogs`）下的双活结构辨析与历史一致性
* **问题描述**：① 仅凭公气中立归属度会把“首手尚无两眼、外侧有公气但后续可独立做活”误判为双活；② 单手自打吃可能是有效手筋，不能仅凭自打吃或截断 PV 判双活；③ `kGameHistory` 加框可能覆盖历史落点，仅有劫点输入缺 PSK 历史。
* **攻关方案**：
  * **公气初筛 + 共享 `CheckSekiStructure`**：在已定型 PV 终点上核对具体两方棋块、是否已成两眼、及填公气后的合法应手与提子结果；无法判清则输出 `kIndeterminate -> kUnresolved`，搜索结论上限固定为 `kEngineEstimated`。
  * **全链路锁定 `chinese-ogs` + 三类历史输入契约**：新起摆子建新历史（`kFreshSetup`），可重放历史经原盘与加框盘双重校验（`kVerifiedHistory` / `kHistoryFrameConflict`），仅劫点无法确认独立于缺失历史时默认返回 `kIncompleteHistory`。

### 难点 4：长驻子进程高并发管道通信、两阶段取消延迟与跨平台后端管理
* **问题描述**：异步全双工管道 JSON 拆包粘包、`terminate` 晚到残余包泄漏、跨线程 resume 协程竞态、以及取消派发与引擎实际停算延迟混淆。
* **攻关方案**：
  1. **Asio + Boost.Process v2 异步帧驱动**：独立读写协程管理 `readable_pipe`/`writable_pipe`，读协程复用单实例 `simdjson::ondemand::parser`（带 `SIMDJSON_PADDING`），经 `asio::post` 切回安全 executor 唤醒协程。
  2. **取消闭环与双阶段延迟埋点**：`std::stop_callback` 发送 `terminate` 后标记 `kCancelling`，等待终止回包或超时后再回收；分别统计**取消派发延迟（`< 5ms`）**与**引擎停止确认延迟（P95 `< 50ms`）**。
  3. **Manifest 校验与看门狗**：启动时校验冻结的 `b18c384nbt` 权重 SHA-256 与 KataGo `v1.18.2` 版本号，定期空闲发送 `clear_cache`，异常热重启；兼容 **Linux TensorRT 10** 与 **macOS Metal** 双后端。

---

## 五、 任务分解（WBS）与验证准备规划

### 5.1 研发任务分解表（WBS）与人力排期假设
* **工期与人力核算说明**：
  * 6 个工作包串行累计工作量为 **24 ~ 29 个工作日**；在依赖允许充分并行下，关键路径 `WP-1 -> WP-2 -> WP-4 -> WP-5` 为 **17 ~ 20 个工作日**。
  * **计划工期 20 ~ 24 个工作日（约 4~5 周）基于 2 名工程师并行分工**：
    * **工程师 A（核心算法主线）**：`WP-1 -> WP-2 -> WP-4`（棋盘状态机、拓扑与构框引擎、协程求解与双活结构校验）；
    * **工程师 B（数据、引擎与评测线）**：并行负责 `WP-0`（题库与标注冻结）→ `WP-3`（KataGo `v1.18.2` 异步适配器与 `b18c384nbt` Manifest）→ `WP-5`（CLI、调参标定与盲测验收）；
    * 若由 **1 名工程师单人串行**承担，整体计划工期按 **25 ~ 29 个工作日**安排。
  * **7×24 小时稳定性压测边界**：安排在 **WP-5 盲测验收通过之后的发布前稳定性门禁窗口（Release Hardening Soak，连续 7 个自然日）**执行，**不计入上述 20~24 个工作日核心开发工期内**。

| 阶段 / 任务编号 | 模块名称 | 核心开发内容 | 前置依赖 | 建议分工 | 交付物与接口验收点 | 预估工期 |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **WP-0** | **双拆分基准题库与数据飞轮 Schema** (`bench/datasets/`) | 按题型分组、同构去重建设**调参集（200 题）**与**冻结盲测集（500 题 = 380 核心 + 120 扩展）**，冻结每题分组理由/段位/出处、`accepted_first_moves`、极性、生存语义、历史起点与落盘 Schema | 无（与 WP-1 并行） | 工程师 B | 同构互斥的调参/盲测集、各段位题数分布表、评测口径冻结文档 | 4~5 天 |
| **WP-1** | **基础棋盘与 SGF 组件** (`common/`) | `chinese-ogs`（`AREA + KO_POSITIONAL`）$19\times 19$ 盘面状态机、三类 `HistoryOrigin` 与 `pre_moves` 原盘重放核验、带历史键的 Zobrist 哈希、零拷贝 SGF 解析与导出 | 无 | 工程师 A | `BoardState`、`SgfCodec` 及可重放历史/仅劫点未决用例 100% 通过 | 2~3 天 |
| **WP-2** | **拓扑分析与边界可验证死活框** (`topology/` & `framing/`) | 目标块与 `kAuto` 极性解析（歧义返回 `kAmbiguousGoal`）、原盘 Benson 与 `kKeepOriginalChain` 静态判死、三项构框不变量（含加框盘重放）、**逐探针独立动态 Komi**、四步自检+参考态大劫材库、先手单官 | WP-1 | 工程师 A | 通过三项不变量与四步劫材自检；黑白互换贴目与非劫控制题无漂移；四类构框反例与“区内一手接回区外活棋”100% 达标 | 6~7 天 |
| **WP-3** | **KataGo `v1.18.2` 异步管道适配器** (`engine/`) | 启动前完成第一步冻结：记录具体 `b18c384nbt` 权重完整文件名（如 `kata1-b18c384nbt-s9996604416-d4316597426`）、下载来源、`.bin.gz` SHA-256 与 TensorRT 精确版本至 `engine_manifest.json`；`Boost.Process v2` + `Asio` 守护池、`v1.18.2` 协议序列化、`simdjson` 复用、`BLACK` 视角归一化、`stop_callback` 取消回收与双阶段延迟埋点 | WP-1 | 工程师 B | 真实 `v1.18.2` + 冻结权重集成测试通过双边限制/`pass`/贴目边界；1000 并发零泄漏，派发 `< 5ms`、停算确认 P95 `< 50ms` | 3~4 天 |
| **WP-4** | **协程求解控制与后处理** (`solver/`) | `TsumegoSolverBackend` 契约、`QueryBudgetTracker`、逐 `(候选 × 必需探针)` 访问门禁与补查、原盘规则复验、共享 `CheckSekiStructure`、仅 `kRuleProven` 触发的严格证明短路、`root_optimality_confirmed` 标记、守方/解题方双视角展示与轨迹落盘 | WP-2, WP-3 | 工程师 A | 端到端贯通，L1 全部双活/低访问/严格短路/杀棋展示/最优性未确认回归用例 100% 通过 | 6~7 天 |
| **WP-5** | **CLI 工具、阈值标定与盲测验收** (`service/` & `bench/`) | 批处理评测 CLI、仅在 **200 题调参集**上基于 `b18c384nbt` 标定归属度阈值与 `min_candidate_visits` 并冻结进 Manifest；在 **500 题盲测集**上单次运行输出总通过率、分段位统计与难例靶标 | WP-0, WP-4 | 工程师 B（A 协同） | 冻结 `engine_manifest.json`、500 题盲测报告（含分段位分布）、延迟实测与难例数据集 | 3 天 |

---

### 5.2 分级验证体系与统一验收口径（Verification Plan）

严格执行三级自动化测试门禁：

1. **L1 确定性算子、契约与协议单元测试（GoogleTest）**：
   * **规则与三类历史一致性**：
     1. `kSetupPosition`：从摆子建立新历史，`history_assumption = kFreshSetup`；
     2. `kGameHistory`：同终局盘面、不同可重放 `pre_moves` 成对用例，核验原盘及每个实际加框探针盘的合法着与 Zobrist TT 隔离 100% 一致（原始错误历史返回 `kInvalidHistory`）；“历史落点与人工墙重合”反例保留 `kVerifiedHistory` 并返回 `kFramingUnsupported` + `kHistoryFrameConflict`；
     3. `kKoOnlyWithoutHistory`：无法静态确认独立于缺失历史时，默认返回 `kUnknown` + `kUnresolved` + `kIncompleteHistory` + `kIncompleteKoOnly`。
   * **极性解析、达标门槛、杀棋偏好与展示**：
     1. 同一棋形分别按 `kLive`（`kFindBestStatus`）、`kKill`（`kFindBestStatus`）与“至少成劫”（`kFindSatisfyingMove` + `ToStatusBit` 显式掩码）测试，核验 `resolved_polarity` 与 `satisfies_target`；`kAuto` 歧义返回 `kAmbiguousGoal`；
     2. **`kKill + kSekiOverKo` 用例**：断言排序严格反转守方覆写序列，`kDefenderFavorableKo` 排在 `kSeki` 之前；
     3. **`kFindSatisfyingMove` 非法掩码用例**：空集合（`0`）、含 `ToStatusBit(kUnknown)` 或含未定义高位比特均返回 `StopReason::kInvalidProblemConfig`；
     4. 杀棋题结果为 `kDefenderUnfavorableKo` 时，断言 `solver_facing_label` 明确显示为对攻方（解题方）有利。
   * **原盘 `kRuleProven` 范围、免门禁直通与反例**：
     1. 原盘 Benson 净活与 `kKeepOriginalChain` 原盘提空判死可获 `kRuleProven`；
     2. **原盘证杀免访问门禁用例**：`kKeepOriginalChain` 下原盘已证提空目标串、但 KataGo 仅给 1 visit 且无补查预算 → 断言必须保留 `kDead` + `kRuleProven` 进入 `best_moves`；
     3. `kLiveInZone` 下“目标区 1 空点紧邻区外守方两眼活棋”与“一侧攻方净活”反例绝不触发静态 `ProvenDead`；
     4. **“人工墙参与成活”**与**“仅一条 PV 应对线成活”**两条反例断言绝不得升级为 `kRuleProven`，且 `TrajectoryRecord::evidence_level` 同步记录为 `kEngineEstimated`。
   * **双活结构校验三项必测用例**：
     1. 已有两眼、外侧有公气 → 判 `kUnconditionalAlive`；
     2. **首手落子后尚无两眼、外侧有中立公气，但后续守方能独立做活** → 断言绝不得仅凭公气判 `kSeki`；
     3. 标准相互依存双活 → 正常预算下识别为 `kSeki`（`kEngineEstimated`）。
   * **低访问数门禁与补查回包必测用例**：
     1. “严苛探针访问充分、宽松探针仅 1 次访问、剩余预算为 0” → 断言绝不得据此判劫，该候选必须进入 `unresolved_moves`（`kUnknown` + `kUnresolved`）；
     2. **“补查单步子查询提前结束，返回 `root_visits < min_candidate_visits`（或 `root_ownership_defender == nullopt`）”** → 断言该候选仍须保持 `kUnknown` + `kUnresolved`。
   * **严格证明短路、主推荐选择与 `root_optimality_confirmed` 回归（与 F5 全 8 组合契约表 S1–S9 一一对应）**：
     1. **短路公式与证死前提回归**：分别在 `optimize_sente_and_score = true/false` 下测试“败着先返回、胜着后返回”与相反顺序，两次均须保留胜着（校验公式 `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`）；并区分“引擎估计净死（`kEngineEstimated`，绝不触发证明短路）”与“原盘规则已证净死（`kKeepOriginalChain` 下 `kRuleProven`，满足短路前提）”；
     2. **S1（`kFindSatisfyingMove` + `optimize = true`，达标证明优先）**：A 原盘证净活、B 估计净活多 1 目，交换 A/B 返回顺序均断言 `best_moves[0].move == A`、`SolveReport::evidence_level == kRuleProven`、`goal_proving_move == A`、`status_goal_achieved == true`、`root_optimality_confirmed == false`（B 排在 A 后保留 `kEngineEstimated`）；另加测双已证达标着 A1/A2（A2 多 1 目）+ 未证 B（多 3 目），断言 `best_moves[0].move == A2`、`goal_proving_move == A2`；
     3. **S2a / S2b（`kFindSatisfyingMove` + `optimize = false`，单/双已证达标着短路与同集合破平）**：
        * **S2a（单已证 + 估计高目）**：A 原盘证净活、B 估计净活多 1 目，交换返回顺序：A 先返回合法取消 B 时仅断言 `best_moves[0].move == A`、`goal_proving_move == A`、`status_goal_achieved == true`、`root_optimality_confirmed == true`、`A.evidence_level == kRuleProven`，B 按实际取消回包记录；B 先返回时不得短路，待 A 返回后仍推荐 A 且 B 保留 `kEngineEstimated`；
        * **S2b（双已证达标着、交换返回顺序）**：A、B 均原盘证净活，关闭优选并交换返回顺序：① 若发生合法短路取消，断言两次均返回有证明的达标着且 `goal_proving_move == best_moves[0].move`、`SolveReport::evidence_level == kRuleProven`、`status_goal_achieved == true`、`root_optimality_confirmed == true`（不要求短路场景下两次首选坐标一致）；② 若两手均已返回进入同一排序候选集，则断言两次均按固定棋盘坐标序升序选出同一首选坐标；
     4. **S3（`kFindSatisfyingMove` 证出非理论最高档 + 另有未查候选）**：`acceptable = {净活, 双活}`，通过单测规则桩注入 A=`kRuleProven(双活)` 且 B 未查/超时，断言 `best_moves[0].move == A`、`SolveReport::evidence_level == kRuleProven`、`goal_proving_move == A`、`status_goal_achieved == true`，且 **`root_optimality_confirmed == false`**；
     5. **S4（`kFindBestStatus` + `optimize = true`，允许推荐估计更高收益着法并明确证明归属）**：A 原盘证净活、B 估计净活多 1 目，交换 A/B 返回顺序均断言 `best_moves[0].move == B`、`SolveReport::evidence_level == kEngineEstimated`、`goal_proving_move == A`、`status_goal_achieved == true`、`root_optimality_confirmed == false`（且 `best_moves` 中 A 保持 `kRuleProven`）；
     6. **S5a / S5b（`kFindBestStatus` 证出最高档 + B 超时对照）**：A 原盘证净活、B 超时未决，均断言 `best_moves[0].move == A`、`goal_proving_move == A`、`status_goal_achieved == true`、`all_candidates_evaluated == false` 且 A 保留 `kRuleProven`；关闭优选（S5a）断言 **`root_optimality_confirmed == true`**，开启优选（S5b）断言 **`root_optimality_confirmed == false`**；
     7. **S6 / S7a / S7b（关闭优选且无达标证明的排序与证据镜像回归）**：`optimize_sente_and_score = false`：① **S6（`kFindBestStatus`）**分别测“A 估净活 vs B 估双活”与“A/B 同估净活”；② **S7a（`kFindSatisfyingMove`，`acceptable = {净活, 双活}`）**分别测“A 估双活（达标）vs B 估守方有利劫（不达标）”与“A/B 同估双活”；均**交换 A/B 返回顺序**（同候选集）断言 `best_moves[0]` 严格不变（分别为 A 与固定棋盘坐标序更小者），且 `SolveReport::evidence_level == kEngineEstimated`、`goal_proving_move == std::nullopt`、`status_goal_achieved == false`、`all_candidates_evaluated == true`、`root_optimality_confirmed == false`；③ **S7b（规则 3c 证据镜像边界）**：`acceptable = {双活}`（仅接受双活）、A=`kRuleProven(净活)`、B 超时未决 → 断言 `best_moves[0].move == A`、**`SolveReport::evidence_level == kRuleProven`**、`best_moves[0].satisfies_target == false`、`status_goal_achieved == false`、`goal_proving_move == std::nullopt`、`root_optimality_confirmed == false`；
     8. **S8 / S9（开启优选且无达标证明的全 8 组合补齐回归）**：`optimize_sente_and_score = true`、无规则证明：① **S8（`kFindBestStatus`）**：A=`kEngineEstimated(净活, 后手, 0目)`、B=`kEngineEstimated(净活, 先手, +1目)`，交换返回顺序断言 `best_moves[0].move == B`；② **S9（`kFindSatisfyingMove`，`acceptable = {净活, 双活}`）**：A=`kEngineEstimated(双活, 先手, +1目)`（达标）、B=`kEngineEstimated(双活, 后手, 0目)`（达标）、C=`kEngineEstimated(守方有利劫, 先手, +3目)`（不达标），交换返回顺序断言 `best_moves[0].move == A`；两例均断言 `SolveReport::evidence_level == kEngineEstimated`、`goal_proving_move == std::nullopt`、`status_goal_achieved == false`、`all_candidates_evaluated == true`、`root_optimality_confirmed == false`。
   * **排序极性回归（必测三类）**：杀净与超时并存选杀净；两手均杀净选 `roi_score_lead_solver` 更高者；全未知返回 `kUnknown` + `kUnresolved`。
   * **构框、逐探针贴目与协议测试**：支持范围内 200 题通过三项不变量与劫材四步自检；**一对黑白互换劫材模板**检验贴目符号严格翻转；**无需打劫的控制题**验证切换劫材库不因外围基线漂移翻转死活；四类构框反例返回对应 `FramingError`；真实 `v1.18.2` + `b18c384nbt` 二进制冒烟通过双边 `allowMoves` + `"pass"` + **启用时的中性先手单官点**、`±400.0` 贴目、`chinese-ogs` 与 `terminate` 回收。
2. **L2 黄金基准题库盲测验收（按题型主分组、按段位附统计，同构去重严格隔离）**：
   * **数据集隔离规则**：200 题调参集（仅用于 WP-5 标定）与 500 题冻结盲测集物理隔离，**每道原题及其全部 D4/黑白翻转同构变体仅归入唯一一个集合**；WP-0 冻结每题分组理由、段位标签与来源，盲测报告须公布**各段位实际题数与分段位准确率**。
   * **单题评判冻结规则**：① 首手命中 `accepted_first_moves` 且 `LifeStatus` 定性同时正确才计通过；② 任何 `kUnresolved`（超时/预算耗尽/低访问未补查/构框不支持）计入分母且按 0 分计；③ 报告分列“全量通过率”、“已定性子集精确率”、“未决率”、“单候选证据级分布”、“`all_candidates_evaluated` 占比”及“`root_optimality_confirmed` 占比”。
   * **核心题型验收集（380 题，覆盖常规死活与杀棋主力题型）**：
     * 基础死活与杀棋组（200 题，做活/杀棋各半，含倒脱靴）：**$\ge 98\%$**（$\ge 196/200$）；
     * 劫争与双活组（100 题，含紧气守方有利/不利劫、缓气劫、双活、有眼杀瞎）：**$\ge 93\%$**（$\ge 93/100$）；
     * 字典序先手与目数优选组（80 题，含先/后手活杀与目数对比）：**$\ge 95\%$**（$\ge 76/80$）；
     * **核心集总门槛**：三组各自达线且核心集总体 **$\ge 365/380$（$96.05\% \ge 96\%$）**。
   * **高段盲点手筋扩展集（120 题）**：单列考核 **$\ge 90\%$**（$\ge 108/120$）；同时对**全量 500 题盲测集设定总底线 $\ge 475/500$（$\ge 95.0\%$）**；失败难题连同单候选/根证据级与完整轨迹沉淀至 Phase 2 攻坚靶标集。
3. **L3 性能、预算与稳定性验收门禁（SLA Gates）**：
   * **生产延迟待实测目标**（Linux + RTX 4070 + KataGo `v1.18.2` + 冻结 `b18c384nbt` + TensorRT 10 FP16 + 冻结标定配置）：常规题目标 P50 **$< 0.6\text{s}$**，P95 **$< 2.2\text{s}$**（以冻结 Manifest 下 WP-5 实测报告验收）；
   * **取消延迟拆解指标**：取消派发延迟（`request_stop` 至写入 `stdin`）**$< 5\text{ms}$**；引擎停止确认延迟（发 `terminate` 至收到终止回包）**P95 $< 50\text{ms}$**；
   * **本地开发基线**（macOS Apple Silicon + KataGo `v1.18.2` + 同一冻结 `b18c384nbt` Metal 后端）：功能、规则与定性输出与生产一致；
   * **发布前稳定性门禁（Post-WP-5 Release Hardening Soak，不计入 20~24 日开发工期）**：7×24 小时连续批处理求解 50,000 题，C++ 主进程 RSS 内存增长 $< 10\text{MB}$，零崩溃、零死锁与取消句柄泄漏。
