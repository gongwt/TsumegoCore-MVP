| 文档属性 | 内容说明 |
| :--- | :--- |
| **项目代号** | `TsumegoCore-MVP`（Phase 1：敏捷验证引擎） |
| **文档版本** | `v1.4`（契约冻结版：修正 OR 短路布尔公式、补齐加框探针盘历史重放校验与 `kHistoryFrameConflict`、明确仅劫点保守默认出口） |
| **文档权责** | **第一阶段（Phase 1 MVP）唯一工程实施依据**；[《围棋死活题精准求解方案by google carbon》](./围棋死活题精准求解方案by%20google%20carbon.md) 仅作为长期研究路线与 Phase 2 演进参考 |
| **开发语言与标准** | **C++20**（GCC $\ge 12$ / Clang $\ge 15$ / MSVC $\ge 19.34$；macOS 本地开发须校验 `<stop_token>`/`std::jthread` 工具链支持） |
| **核心技术路线** | 边界可验证的自适应铁壁死活框 + 按需三态可控劫材注入 + 局部 ROI（显式含 `pass`）约束 + KataGo `v1.18.2` 并行分析引擎驱动 + 全流程预算受控显式子树与聚焦验证 |
| **设计目标** | 4~5 周（20~24 个工作日）内交付高可靠死活求解核心库与服务接口；18K~5D 核心盲测集（380 题）准确率 $\ge 96\%$（全量 500 题 $\ge 95\%$）；在 Solver 领域层预留 Phase 2 自研引擎无缝热插拔接口 |

---

## 一、 设计背景与总体目标

第一阶段（MVP）旨在不从零编写复杂神经网络训练管线的前提下，最大化压榨现有顶尖通用围棋 AI（KataGo）在局部战术上的潜力，通过**严密的工程脚手架修正通用 MCTS 在死活题上的三大原生缺陷**（空白棋盘脱先、劫争状态未定义、深层妙手均值稀释）。

### 本期核心交付指标与产品契约
1. **三类证据等级正交交付（关键产品契约）**：
   * 本期明确区分并同时交付 **规则已证明（`kRuleProven`）、引擎有限预算估计（`kEngineEstimated`）、未决（`kUnresolved`）** 三类结果；
   * 只有满足严格数学充分条件的确定性规则判定（如 Benson 无条件净活、满足严密充分条件的静态终局），或完整覆盖对手必要应手的显式证明，才允许标记为 `kRuleProven`；
   * 有限访问次数下的 KataGo 探针与预算受控深化结果统一标记为 `kEngineEstimated`，绝不对外宣称“数学锁定/已证明”，并在 Phase 2 训练数据落盘中严格继承隔离该标记。
2. **完备的定性分类与双极性求解能力**：原生支持**做活题（`kLive`）与杀棋题（`kKill`）**两种题目极性，以及**保原棋串（`kKeepOriginalChain`）与目标区重活（`kLiveInZone`）**两种生存语义，精确区分 **净活、净死、打劫（区分先手劫/有利劫、后手劫/不利劫及缓气劫倾向）、双活（Seki）**。
3. **符合人类棋理的解题方视角选点**：隔离未决候选，在已定性候选内统一按解题方视角执行“生死等级 > 先手性 > ROI 局部目数 > PV 简洁度”四级字典序优选。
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
* **底层推理引擎与规则基线冻结**：
  * **引擎发布标签冻结**：锁定 KataGo 官方稳定发布 **`v1.18.2`**（已核验支持双边独立 `allowMoves`、最高 `[-400, +400]` 贴目、Transformer 架构权重、TensorRT 10、Metal 内存泄漏修复及 `v1.18.0` 双活劫口目数修复）。
  * **协议边界说明**：由于上游 `focusMoves` 截至 `v1.18.2` 尚未合入正式发布（仅存在于未发布 `master` 分支 `efb7450b` 起），**Phase 1 严禁向 `v1.18.2` 二进制发送 `focusMoves` 字段**；启发式急所提权改由 C++ 控制器在统一预算内通过增量显式子查询（`moves = [m]`）实现，待未来升级至包含该特性的正式发布版后再作可选扩展。
  * **权重、配置与构建后端记录（部署 Manifest 冻结）**：
    * 生产环境（Linux）：`KataGo v1.18.2` + **TensorRT 10**（或 CUDA + cuDNN $\ge 9.8$）+ 固定权重文件与 SHA-256（推荐 `b10c384h6nbttflrs.bin.gz` Transformer 权重或 `b18c384nbt` 基准权重，并在配置文件中显式记录）；
    * 本地开发环境（macOS Apple Silicon）：`KataGo v1.18.2` + **Metal**（回退 Eigen）+ 同一权重与同一分析配置文件；
    * 全局分析配置强约束：`reportAnalysisWinratesAs = BLACK`，全链路规则统一锁定 **`rules: "chinese-ogs"`**（中国数子 `SCORING_AREA` + 位置全局同形禁着 `KO_POSITIONAL` + `TAX_NONE` + `multiStoneSuicideLegal = false`），彻底消除 KataGo `"chinese"`（实为 `KO_SIMPLE`）与本地 Superko 状态机的合法着分歧。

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
│  │  TriStateKoProber (严苛/宽松/按需均衡三探器)   │  │  │  零 KataGo DTO 耦合    │
│  │  BudgetedSubtreeVerifier (聚焦+深化+回退+TT)  │  │  └───────────────────────┘
│  │  LexicographicRanker (隔离未决/解题方视角)    │  │
│  │  TreeDistiller (正解/反驳与带证据级飞轮落盘)   │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │     盘面拓扑与死活框构建层 (Topology/Framing)  │  │
│  │  TopologyAnalyzer (极性/生存语义/安全终局)    │  │
│  │  TsumegoFramer (范围检查/双向不变量/失败码)    │  │
│  │  KoThreatInjector (四步自检大价值劫材库)       │  │
│  └──────────────────────┬──────────────────────┘  │
│                         ▼                         │
│  ┌─────────────────────────────────────────────┐  │
│  │        KataGo 异步引擎客户端 (Engine Layer)    │  │
│  │  KataGoAnalysisClient (v1.18.2 / Process v2 /│  │
│  │  chinese-ogs / stop_callback / 视角归一化)   │  │
│  └─────────────────────────────────────────────┘  │
└───────────────────────────────────────────────────┘
```

### 2.3 核心目录与命名空间规划 (`namespace tsumego::v1`)
```text
src/
├── common/          # 基础类型：Coord, MoveOrPass, Color, ProblemGoal, SurvivalSemantics, HistoryOrigin, BoardState (chinese-ogs PSK), SgfTree
├── topology/        # 连通块分析、气数计算、攻防极性识别、Benson无条件净活、严密静态判死、局部急所扫描器
├── framing/         # ROI计算、支持范围校验、FramingError、双向不变量铁壁、解析动态Komi、四步自检三态劫材模板库、先手单官探针
├── engine/          # KataGo v1.18.2 异步子进程客户端（Boost.Process v2 + Asio + simdjson）、协议DTO、视角归一化与取消延迟埋点
├── solver/          # TsumegoSolverBackend Concept、KataGoFramedSolver、全流程预算账本、三态探针、显式聚焦/深化/回退器、解题方视角排序器、反驳树裁剪器
└── service/         # 对外C++ SDK头文件、CLI/gRPC服务封装及带证据等级的Phase 2轨迹导出器
bench/
└── datasets/        # 物理隔离的调参集（200题）与冻结盲测集（500题 = 380核心 + 120扩展）、回归评测脚本与难例沉淀目录
```

---

## 三、 核心功能点与接口详细设计

### 功能点 F1：盘面拓扑感知、统一规则历史与严密静态终局 (`TopologyAnalyzer`)
**职责**：在统一 `chinese-ogs` 规则与显式历史起点下理解残局结构、极性与生存语义，仅在满足数学充分条件时给出 `kRuleProven` 静态终局，绝不误剪深层手筋或弃子重活路径。

1. **题目极性、生存语义与历史起点建模**：
   * **极性与生存语义**：显式携带 `ProblemGoal`（`kLive` 做活 / `kKill` 杀棋 / `kKoOrBetter` / `kAuto`）与 `SurvivalSemantics`（`kKeepOriginalChain` 必须保住原受攻棋串 / `kLiveInZone` 允许弃子后在 `target_zone` 内重新活棋，倒脱靴与弃子做活类默认后者）。
   * **历史起点三模式（`HistoryOrigin`，严格对齐 KataGo `v1.18.2` 协议能力）**：
     * `kSetupPosition`（纯摆子新起题，无前置劫禁）：从当前摆子盘面建立新的 PSK 历史起点，本地 `BoardState` 与 KataGo `initialStones`（`moves = []`）100% 一致，并在 `SolveReport` 中写入 `history_assumption = HistoryAssumption::kFreshSetup`。
     * `kGameHistory`（携带可重放前序历史 `history_base_board + pre_moves`）：执行两阶段重放核验——① **原盘历史核验**：本地先在原始 `history_base_board` 上按 `chinese-ogs` 规则重放 `pre_moves`，强制核对所得盘面、行棋方与禁着状态与题面 `initial_board` / `to_play` 完全一致（不一致则直接返回 `kUnresolved` + `StopReason::kInvalidHistory`）；通过即确立原始历史有效（`history_assumption = HistoryAssumption::kVerifiedHistory`）。② **加框探针盘重放核验**：在 F2 为每个实际下发的探针盘加框后，**必须在每个探针盘的 `framed_history_base_board` 上再次完整重放 `pre_moves`**，核对所得题面（ROI 与原题棋子）、行棋方及相关劫禁/PSK 禁着与原盘重放完全一致后方可提交 KataGo；若原始历史有效、但在加框盘上发生落子/气数/禁着冲突（例如历史中曾落子后被提的点与人工墙重合），须**保留 `history_assumption = HistoryAssumption::kVerifiedHistory`**，归类为构框不支持并返回 `StopReason::kFramingUnsupported` + `FramingError::kHistoryFrameConflict`（不得误报 `kInvalidHistory`）。
     * `kKoOnlyWithoutHistory`（仅有摆子与 `initial_ko_point`、缺失完整可重放前序历史）：KataGo `v1.18.2` Analysis Engine 协议无独立 `initialKoPoint` 字段，即便在根节点临时屏蔽首手立即回提，也无法恢复该劫之前更早的 PSK 位置历史。**默认保守规则**：凡输入为 `kKoOnlyWithoutHistory`，只要无法静态确认结论独立于缺失历史，一律不构造近似查询，直接返回 `best_status = kUnknown, evidence_level = kUnresolved, stop_reason = StopReason::kIncompleteHistory`，并记录 `history_assumption = HistoryAssumption::kIncompleteKoOnly`。
   * **攻防角色识别**：泛洪填充提取棋块（`Chain`）与气集（`Liberties`），结合 `ProblemGoal` 与包围拓扑度锁定防守方 `target_chains`、`target_zone` 及攻方外围墙 `attacker_walls`，明确区分**解题方（OR 节点，即 `to_play`）**与**防守方（Defender）**。
2. **严密静态终局算子（仅满足数学充分条件才标记 `kRuleProven`）**：
   * **静态净活（`ProvenAlive` / `kRuleProven`）**：运行经典 Benson 图论迭代消去算法。仅当防守方目标块（或 `kLiveInZone` 下 `target_zone` 内任一防守方活块，含与区外活棋连通成活者）满足 Benson 无条件净活（拥有 $\ge 2$ 个互不依赖的全封闭真眼核心区）时，直接标记 `kUnconditionalAlive` + `kRuleProven`。
   * **静态净死（`ProvenDead` / `kRuleProven`，严格限定语义边界）**：
     * **仅对 `SurvivalSemantics == kKeepOriginalChain` 启用**：当且仅当原 `target_chains` 全部被提空、不再存在于棋盘（按题目定义已直接丧失原棋串存活目标）时，判定 `kDead` + `kRuleProven`。
     * **对 `SurvivalSemantics == kLiveInZone` 彻底撤销静态 `ProvenDead`（`kRuleProven`）资格**：即使 `target_zone` 内已无守方棋子、无立即反提、剩余空点连通分量大小 $\le 2$ 且相邻攻方棋块均有 $\ge 2$ 口外气，若目标区内空点紧邻区外一块已做成两眼的守方活棋，守方落子即可一手接回活棋从而满足“目标区内重活”；因此 `kLiveInZone` 局面**严禁依据局部空点/外气条件直接给出 `kRuleProven` 判死**，必须保留搜索验证，预算耗尽则返回 `kUnresolved`。
3. **局部战术急所启发器（`FocusMoveScanner`）**：
   * 扫描局部对称中心点、扑吃点（Snapback/Throw-in）、一二路虎口急所，生成排序后的 `heuristic_focus_moves` 列表，**供 C++ 控制器在统一预算内构造显式增量聚焦子查询（不依赖未发布引擎字段）**。

---

### 功能点 F2：边界可验证的自适应铁壁死活框与解析贴目 (`TsumegoFramer`)
**职责**：将支持范围内的局部残局转化为全盘无脱先诱因、气数结构完全保真的 $19 \times 19$ 盘面；**对不支持或无法无损构造的局面显式返回错误码，严禁静默畸变构框**。

1. **支持范围与不可构造错误契约（`FramingError`）**：
   * **Phase 1 明确支持范围**：角部、边部或局部中腹封闭/半开放死活题，要求 $S_{\text{ROI}} \le 64$（可配置上限）且 ROI 外剩余盘面足以容纳双层铁壁、背景平衡填充与满足价值下界的劫材模板。**依赖跨全盘远端征子（超出外扩缓冲范围）或大面积开放中腹全局作战题不在 Phase 1 死活框保证范围内**。
   * 返回 `Expected<FramedProbeSet, FramingError>`，显式区分失败原因：
     * `kRoiTooLarge`：ROI 面积超过安全构框上限；
     * `kOpenLadderEscapeRisk`：静态征子/逃出扫描检测到通往 ROI 边界外的长距离逃出或征子路线，强行加墙会破坏远端战术语义；
     * `kKoBankInfeasible`：剩余空白区无法排布满足价值下界且物理隔离的劫材模板；
     * `kFrameInvariantFailed`：双向不变量自检未通过；
     * `kHistoryFrameConflict`：原始 `kGameHistory` 重放有效，但任一实际加框探针盘重放 `pre_moves` 时与人工墙/填充子发生落点或禁着冲突。
   * 当无法构框（或仅能构造无劫材框而无法安全注入劫材、或加框盘历史重放冲突）时，向上层如实返回 `kFramingUnsupported`（归入 `EvidenceLevel::kUnresolved`），并保留已核验的 `history_assumption`，绝不以畸变盘面掩盖失败。
2. **动态 ROI 计算与 `pass` 放行硬约束**：
   * 计算原题棋子最小包围盒并外扩 `margin`（封闭方向 `2` 路；半开放方向 `3 ~ 4` 路，边缘自然截断）；当 `history_origin == kGameHistory` 时，构框阶段应尽量避开 `pre_moves` 涉及的历史落点。
   * **强制规则**：传给 KataGo `v1.18.2` 的黑白双边 `allowMoves` 列表，除 `ROI ∪ 劫材区合法点` 外，**必须显式包含 `"pass"`**，保障双活与局部终局停一手合法。
3. **外围铁壁、三项构框不变量与中性先手测试单官**：
   * **封锁层与蜂窝活棋填充**：紧贴 ROI 外侧铺设双层攻方铁壁并留足独立真眼；其余空白区一分为二填充黑白蜂窝真眼阵列。
   * **三项自检不变量**：① *正向*：全部人工铁壁与填充块 100% 通过 Benson 净活自检；② *反向*：原题所有活跃棋块（含目标块与外围气紧攻方子）的气数、邻接结构及可成眼拓扑与原题 100% 一致，无意外粘连或借气；③ *加框历史重放不变量*（仅 `kGameHistory`）：每个实际下发的探针盘均须在 `framed_history_base_board` 上重放 `pre_moves`，核对所得题面、行棋方及相关劫禁/PSK 禁着与原盘重放完全一致，否则返回 `FramingError::kHistoryFrameConflict`。
   * **中性先手测试单官（按需启用）**：在远离 ROI 与劫材区的隔离边界预留 1 处价值约 `2` 目的独立中立官子点，辅助放大“先手活/先手杀”与“后手活/后手杀”的估值差异。
4. **精确贴目配平公式（Dynamic Komi Calibration）**：
   * 固定采用 `rules: "chinese-ogs"`（中国数子 + 位置全局同形禁着）。
   * 设非 ROI 区黑/白人工块总点数为 $A_B, A_W$，ROI 总面积 $S_{\text{ROI}}$，防守方原题子数 $N_D$，ROI 空点数 $E_{\text{ROI}}$；估算防守方存活时在 ROI 内预期子空合计 $S_{\text{alive}} \approx N_D + \alpha E_{\text{ROI}}$（默认 $\alpha = 0.55$），死亡时 $S_{\text{dead}} \approx 0$：
     $$\Delta_{\text{target}} = s_D \cdot \bigl(S_{\text{alive}} - S_{\text{ROI}}\bigr), \quad \text{Komi}_{\text{calibrated}} = \operatorname{clamp}_{[-400, +400]}\Bigl(\operatorname{round}_{0.5}\bigl((A_B - A_W) + \Delta_{\text{target}}\bigr)\Bigr)$$
     其中防守方为黑时 $s_D = +1$、为白时 $s_D = -1$，严格满足 KataGo `v1.18.2` 的 `0.5` 步长与 `[-400, +400]` 协议边界。
   * **饱和防御原则**：小角部题/对杀题若静态贴目估偏数目仍可能引发胜率饱和，因此定性判定以 **`ownership` 空间张量 + ROI 局部 `scoreLead` 阶跃** 为一等判据，胜率仅作协同参考。

---

### 功能点 F3：四步自检三态可控劫材库注入 (`KoThreatInjector`)
**职责**：将隐式劫争显式化，在支持构框的盘面上为 KataGo 探针提供可验证的劫材环境，辅助估计净活、双活、先手劫、后手劫与净死。

1. **劫材价值下界与模板四步自动验证**：
   * 在远离 ROI 的隔离填充区内嵌入大块接不归 / 大龙生死级单向本身劫材模块，单边默认配置最多 **3 枚阶梯劫材**（覆盖紧气劫、缓一/二气劫）。
   * **模板四步可执行验证**（每枚实例化劫材必须全部通过，否则返回 `FramingError::kKoBankInfeasible`）：
     1. **发起合法性**：劫材发起点在 `chinese-ogs` 规则下为合法着法；
     2. **合法应答封闭性**：对手存在唯一/明确合法应答，应答后该劫材彻底终结且不改变 ROI 与其他劫材的气数或眼位；
     3. **忽略后的实际损益验证**：若对手脱先忽略，发起方再补一手产生的可计算子空净损益严格满足：
        $$\text{ActualThreatSwing} > 2 \times S_{\text{ROI}}$$
     4. **独立使用次数验证**：同侧多枚劫材在棋盘上物理隔离、互不共气，实测可独立发起与应答的次数与配置（如 `3 vs 0` 或 `2 vs 2`）完全一致。
2. **三态劫材探针变体（常规双并发 + 确认打劫倾向后按需第三探针）**：
   * **$\mathcal{B}_{\text{strict}}$（严苛探针：守方 0 劫材，攻方 3 劫材）**：若守方在此盘面下依然呈现存活特征，则指向无条件净活或双活倾向（`kEngineEstimated`）。
   * **$\mathcal{B}_{\text{lenient}}$（宽松探针：守方 3 劫材，攻方 0 劫材）**：若 $\mathcal{B}_{\text{strict}}$ 呈死亡特征而 $\mathcal{B}_{\text{lenient}}$ 翻转为存活特征，则判定为**打劫倾向（`kEngineEstimated`，非数学证明，需保留预算深化与未检查候选记录）**。
   * **$\mathcal{B}_{\text{equal}}$（均衡探针：守方 2 劫材，攻方 2 劫材，按需触发）**：仅当双探针出现打劫翻转且全局预算允许时追发，用于区分 **`kFavorableKo`（先手劫 / 有利劫）** 与 **`kUnfavorableKo`（后手劫 / 不利劫）**，并结合 PV 连续消耗劫材枚数标注紧气劫 / 缓气劫倾向。

---

### 功能点 F4：领域层解耦契约、全流程统一预算与协程搜索 (`SearchController`)
**职责**：在 Solver 领域层与 Phase 2 解耦；在 Phase 1 内部以统一预算账本编排 KataGo `v1.18.2` 并发探针、C++ 显式急所聚焦、预算受控子树验证与回退全扫。

#### 关键 C++20 接口契约定义
```cpp
namespace tsumego::v1 {

enum class ProblemGoal : uint8_t {
    kAuto       = 0, // 自动推断
    kLive       = 1, // 做活题（解题方 = 防守方）
    kKill       = 2, // 杀棋题（解题方 = 进攻方）
    kKoOrBetter = 3  // 至少成劫
};

enum class SurvivalSemantics : uint8_t {
    kLiveInZone        = 0, // 允许弃子后在 target_zone 内重活（默认，兼容倒脱靴）
    kKeepOriginalChain = 1  // 必须保住原 target_chains 存活
};

enum class LifePreferenceOrder : uint8_t {
    kFavorableKoOverSeki = 0, // 默认：净活 > 有利劫 > 双活 > 不利劫 > 净死
    kSekiOverKo          = 1  // 可选覆写：净活 > 双活 > 有利劫 > 不利劫 > 净死
};

enum class HistoryOrigin : uint8_t {
    kSetupPosition        = 0, // 纯摆子新起题（以当前盘面建立新的 PSK 历史起点）
    kGameHistory          = 1, // 延续实战历史（须提供 history_base_board + pre_moves 并核验重放一致）
    kKoOnlyWithoutHistory = 2  // 仅有摆子与 initial_ko_point、缺失完整可重放前序历史
};

enum class HistoryAssumption : uint8_t {
    kFreshSetup       = 0, // 以当前摆子态作为唯一历史起点
    kVerifiedHistory  = 1, // 已重放并核验前序历史、盘面、行棋方与禁着一致
    kIncompleteKoOnly = 2  // 仅有劫点且缺失完整 PSK 历史（不冒充本地与引擎合法着一致）
};

enum class LifeStatus : uint8_t {
    kUnconditionalAlive = 5, // 净活
    kFavorableKo        = 4, // 有利劫 / 先手劫
    kSeki               = 3, // 双活
    kUnfavorableKo      = 2, // 不利劫 / 后手劫
    kDead               = 1, // 净死
    kUnknown            = 0  // 未决（严禁参与极值排序，须单独隔离）
};

enum class EvidenceLevel : uint8_t {
    kUnresolved      = 0, // 未决（超时/预算耗尽/构框不支持/历史缺失/结果冲突）
    kEngineEstimated = 1, // 引擎有限预算估计（探针/深化结论）
    kRuleProven      = 2  // 规则或覆盖必要应手的严格证明
};

enum class StopReason : uint8_t {
    kRuleTerminated     = 0, // 确定性规则直接终局
    kSearchConverged    = 1, // 引擎探针与深化已收敛
    kBudgetExhausted    = 2, // 全局查询预算耗尽
    kTimeout            = 3, // 墙钟超时
    kCancelled          = 4, // 外部或满足命题条件的短路取消
    kFramingUnsupported = 5, // 死活框或劫材库不可无损构造
    kEngineError        = 6, // 底层引擎异常
    kIncompleteHistory  = 7, // 仅有劫点且答案依赖缺失的 PSK 前序历史
    kInvalidHistory     = 8  // pre_moves 重放所得盘面/行棋方/禁着与题面声明不一致
};

enum class FramingError : uint8_t {
    kRoiTooLarge          = 1,
    kOpenLadderEscapeRisk = 2,
    kKoBankInfeasible     = 3,
    kFrameInvariantFailed = 4,
    kHistoryFrameConflict = 5  // 原始历史有效，但加框探针盘重放 pre_moves 冲突
};

struct QueryBudgetConfig {
    uint32_t total_query_budget = 32;           // 全流程总查询硬上限（覆盖根探针+聚焦+Tier-2+回退）
    uint32_t max_focus_queries = 4;             // C++ 显式急所聚焦子查询上限
    uint32_t max_tier2_queries = 20;            // Tier-2 深化上限
    uint32_t max_fallback_queries = 18;         // 回退全扫上限（仍受 total_query_budget 剩余额度约束）
    uint32_t timeout_ms = 5000;
};

struct BudgetUsageStats {
    uint32_t root_probe_queries = 0;
    uint32_t focus_queries = 0;
    uint32_t tier2_queries = 0;
    uint32_t fallback_queries = 0;
    uint32_t total_wall_ms = 0;
    std::vector<MoveOrPass> unchecked_candidates; // 因预算/超时未能核查的候选点
};

struct TsumegoProblem {
    BoardState initial_board;
    Color to_play;
    ProblemGoal goal = ProblemGoal::kAuto;
    SurvivalSemantics survival_semantics = SurvivalSemantics::kLiveInZone;
    LifePreferenceOrder preference_order = LifePreferenceOrder::kFavorableKoOverSeki;
    bool optimize_sente_and_score = true;       // 是否承诺在最高生死等级内继续完成先手与 ROI 目数优选
    HistoryOrigin history_origin = HistoryOrigin::kSetupPosition;
    std::optional<BoardState> history_base_board; // kGameHistory 下 pre_moves 的起始盘面
    std::vector<MoveOrPass> pre_moves;            // kGameHistory 下的可重放前序走子历史
    std::optional<Coord> initial_ko_point;        // 仅用于 kKoOnlyWithoutHistory 声明缺失历史时的初始劫点
    std::optional<Coord> target_coord;
    std::optional<BitMask361> target_zone;
    QueryBudgetConfig budget;
};

struct MoveEvalSummary {
    MoveOrPass move;
    LifeStatus status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    bool is_sente_solver = false;               // 解题方是否先手定型
    double roi_score_lead_solver = 0.0;         // 解题方视角 ROI 局部目数期望（越大对解题方越有利）
    bool is_suboptimal = false;                 // 同生死等级下因失先手或亏目被降级标记
    std::vector<MoveOrPass> pv;
};

struct SolveReport {
    LifeStatus best_status = LifeStatus::kUnknown;
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved;
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    bool status_goal_achieved = false;             // 生死目标等级是否已达成
    bool tiebreak_optimization_completed = false;  // 同级先手与 ROI 局部目数优选是否已完成
    std::optional<FramingError> framing_error;
    bool is_sente_solver = false;
    double roi_score_lead_solver = 0.0;
    std::vector<MoveEvalSummary> best_moves;       // 仅包含已定性且按解题方视角排序的候选
    std::vector<MoveEvalSummary> unresolved_moves; // 单独隔离保存的超时/未决候选
    BudgetUsageStats budget_stats;
    SgfTree solution_sgf;
    TrajectoryRecord flywheel_record;              // 显式继承 status / evidence_level / stop_reason / history_assumption
};

// Phase 1 与 Phase 2 领域层解耦的核心 C++20 Concept（零 KataGo DTO 泄露）
template <typename S>
concept TsumegoSolverBackend = requires(
    S& solver, const TsumegoProblem& problem, std::stop_token st) {
    { solver.async_solve(problem, st) } -> std::same_as<boost::asio::awaitable<SolveReport>>;
};

// ---------------- 以下为 Phase 1 内部 KataGo v1.18.2 客户端契约 ----------------

struct KataGoOverrideSettings {
    double wide_root_noise = 0.08;              // JSON: "overrideSettings": {"wideRootNoise": ...}
};

struct KataGoQuery {
    std::string query_id;
    std::string rules = "chinese-ogs";          // 锁定 AREA + KO_POSITIONAL，与本地状态机对齐
    BoardState initial_framed_board;            // 固定初始死活框盘面（kGameHistory 时为已通过加框重放核验的 framed_history_base_board）
    std::vector<MoveOrPass> moves;              // 仅用于 kSetupPosition(展开路径) 或通过原盘+加框盘双重核验的 kGameHistory(pre_moves + 展开路径)；v1.18.2 无 initialKoPoint 字段
    Color initial_player;
    float calibrated_komi;                      // 0.5 步长对齐，范围 [-400, +400]
    uint32_t max_visits = 800;
    bool include_ownership = true;
    bool include_moves_ownership = true;
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> allow_moves_black;  // ROI ∪ 黑劫材点 ∪ {"pass"}（v1.18.2 原生支持双边）
    std::vector<MoveOrPass> allow_moves_white;  // ROI ∪ 白劫材点 ∪ {"pass"}
    uint32_t allow_until_depth = 30;
    // 注：不发送未发布的 focusMoves 字段；急所聚焦由 C++ 侧显式构造增量 moves 子查询完成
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
    double root_winrate_defender = 0.0;
    double root_score_lead_defender = 0.0;
    std::array<float, 361> root_ownership_defender{};
    std::vector<MoveEvalInfo> move_infos;
};

// 取消契约内聚：Adapter 内部通过 std::stop_callback 发送 terminate 并等待终止回包后安全回收
class IKataGoClient {
public:
    virtual ~IKataGoClient() = default;
    virtual boost::asio::awaitable<KataGoResult> async_analyze(
        const KataGoQuery& query, std::stop_token st) = 0;
};

} // namespace tsumego::v1
```

#### 全流程统一预算与协同搜索流程
1. **全局预算账本（`QueryBudgetTracker`）**：
   * 每道题创建统一的 `QueryBudgetTracker`，强制控制 `root_probe_queries + focus_queries + tier2_queries + fallback_queries <= total_query_budget`（常规默认 `32`，高段模式 `64`），任何阶段耗尽预算立即停止发起新查询，汇总已完成结果并把剩余未查候选记入 `unchecked_candidates`。
2. **Tier-1 根节点并发双探 + 按需第三探针 + C++ 显式急所聚焦**：
   * 并发投递 $\mathcal{B}_{\text{strict}}$（0 vs 3）与 $\mathcal{B}_{\text{lenient}}$（3 vs 0）（`rules: "chinese-ogs"`、`includeOwnership: true`、`includeMovesOwnership: true`、双边 `allowMoves` 必含 `"pass"`、`overrideSettings.wideRootNoise`）；
   * 若双探针翻转呈打劫倾向且预算充足，追发 $\mathcal{B}_{\text{equal}}$（2 vs 2）区分先/后手劫；
   * **C++ 侧显式急所聚焦（替代未发布的 `focusMoves`）**：若 `FocusMoveScanner` 扫描出的高优先级战术急所（最多 `max_focus_queries = 4` 个）在根节点 `moveInfos` 中访问次数过低（如 `< 20` visits），直接从预算池划拨额度并发下发增量单步子查询（`moves = pre_moves + [m]`、`visits = 300`）进行强制核验，既完全兼容 `v1.18.2` 稳定二进制，又彻底规避 weightless visits 权重失真。
3. **Tier-2 预算受控显式子树验证（`BudgetedSubtreeVerifier`）**：
   * **触发条件**：关键候选处于模糊区间（`0.20 < winrate < 0.85`）、显式聚焦发现潜在反超手、PV 末端剧烈跳变、或高段难题模式。
   * **历史保真与防误复用置换表**：始终固定初始死活框 `initialStones` 并增量传递 `moves`（若为 `kGameHistory` 则前置 `pre_moves`）；内存级 Zobrist 置换表键必须混入**棋盘状态 + 行棋方 + 简单劫禁点 + Superko 路径位置哈希**，杜绝“同盘面不同劫禁/历史”误复用。
   * **Best-First 窄分支展开与命题绑定短路（严禁败着取消正解）**：
     * **OR 节点（解题方回合）**：短路条件严格绑定到“证明当前节点解题命题成立”，**单手证败绝不得取消兄弟查询**！做活题（`kLive`）中某候选证出 `kDead`（即便为 `kRuleProven`）仅排除该单一候选并继续检查其余兄弟候选；杀棋题（`kKill`）中某候选证出 `kUnconditionalAlive` 亦仅排除该候选。
     * **两阶段目标状态分离与精确短路公式**：控制器始终记录 **`status_goal_achieved`**（已证出当前极性的最高可达生死等级，如做活证出 `kUnconditionalAlive` 或杀棋证出 `kDead`）与 **`tiebreak_optimization_completed`**（所有潜在同级候选已完成先手与 ROI 目数评估）。`status_goal_achieved` 达成后，仅可剪除明确无法达到该生死等级的分支；**因求解成功而触发 `std::stop_source::request_stop()` 短路取消剩余兄弟查询的唯一合法条件为**：
       `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`
       （即无论是否开启先手与目数优选，`status_goal_achieved == true` 均为短路必要前提；关闭优选时生死目标达成即可短路，开启优选时须同时完成同级优选）。
     * **AND 节点（对手回合，对称规则）**：仅当对手证出一手**推翻解题方目标等级的反驳着法**（如做活题对手证出 `kDead + kRuleProven`、杀棋题对手证出 `kUnconditionalAlive + kRuleProven`）时，才可短路取消对手的其余应手；对手某步弱应手让解题方成活/杀棋绝不得取消对手的其他抵抗着法。
4. **回退全扫（Fallback Sweep）的预算截断规则**：
   * 仅当题目预期有解但常规搜索失败时触发，且严格受 `remaining = total_query_budget - used` 与 `max_fallback_queries` 较小值约束；
   * 若剩余预算（例如 `5` 次）少于 ROI 待扫合法空点数（例如 `18` 个），按 `FocusMoveScanner` 启发分与根原始 Policy 降序**仅探测前 `remaining` 个最高优先级点**，其余点写入 `unchecked_candidates`，并将 `stop_reason` 标记为 `kBudgetExhausted`。

---

### 功能点 F5：多维定性矩阵、解题方视角字典序与变化图提炼
**职责**：明确区分规则证明与引擎估计，消除未决项污染与杀棋方向反转，输出结构化解答。

1. **多维联合定性判定矩阵（产出 `LifeStatus` + `EvidenceLevel`）**：
   * 规则终局优先：凡 F1 确定性规则命中 `ProvenAlive` / `ProvenDead`，直接输出 `kUnconditionalAlive` / `kDead` + **`EvidenceLevel::kRuleProven`**。
   * 引擎估计判定（统一标记为 **`EvidenceLevel::kEngineEstimated`**，以防守方视角归一化 `ownership`）：提取目标块棋子平均归属度 $\overline{O}_{\text{target}}$、攻方内圈包围子平均归属度 $\overline{O}_{\text{attacker\_inner}}$、相邻公气空点 $|O_{\text{dame}}|$：

   | $\mathcal{B}_{\text{strict}}$ (0 vs 3) | $\mathcal{B}_{\text{lenient}}$ (3 vs 0) | $\mathcal{B}_{\text{equal}}$ (2 vs 2，按需) | 空间归属度与拓扑联合条件（防守方视角） | 定性结果与默认证据级 |
   | :--- | :--- | :--- | :--- | :--- |
   | 目标存活 | 目标存活 | — | $\overline{O}_{\text{target}} \ge +0.65$，且不存在双活公气特征 | `kUnconditionalAlive` (`kEngineEstimated`) |
   | 稳定无跃变 | 与严苛态 ROI 归属/目数差 $< 0.1$ | — | **五重双活判据**：① $\overline{O}_{\text{target}} \ge +0.60$；② $\overline{O}_{\text{attacker\_inner}} \le -0.60$；③ 存在公气空点满足 $|O_{\text{dame}}| < 0.35$；④ 非 Benson 两眼净活；⑤ 双探针稳定 | `kSeki` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **守方存活 / 首提占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态守方占优 | `kFavorableKo` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **守方死亡 / 攻方占优** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态攻方占优 | `kUnfavorableKo` (`kEngineEstimated`) |
   | 目标死亡 | 目标死亡 | — | $\overline{O}_{\text{target}} \le -0.65$ | `kDead` (`kEngineEstimated`) |
   | 其余模糊/冲突/预算耗尽/构框失败 | — | — | 不满足任一置信条件 | `kUnknown` (**`kUnresolved`**) |

2. **隔离未决与解题方视角四级字典序优选（`LexicographicRanker`）**：
   * **第 0 步：未决候选彻底隔离**
     * 将所有 `status == kUnknown || evidence_level == kUnresolved` 的候选着法移入 `SolveReport::unresolved_moves`，**严禁参与最优等级比较**（彻底杜绝 `kUnknown = 0` 在杀棋题中击败 `kDead = 1` 的致命错误）。
     * 若全部候选均未决，直接返回 `best_status = kUnknown, evidence_level = kUnresolved`。
   * **解题方视角统一评分**：
     * 显式函数 `StatusRank(status, goal, preference_order)` 仅接受已定性状态，返回越大越优的秩值：
       * 做活题（`kLive`）默认（`kFavorableKoOverSeki`）：`kUnconditionalAlive(5) > kFavorableKo(4) > kSeki(3) > kUnfavorableKo(2) > kDead(1)`；若单题配置 `kSekiOverKo`，则交换 `kSeki(4) > kFavorableKo(3)`；
       * 杀棋题（`kKill`）取严格逆序：`kDead(5) > kUnfavorableKo(4) > kSeki(3) > kFavorableKo(2) > kUnconditionalAlive(1)`（或随 `kSekiOverKo` 对称映射）。
     * **ROI 局部目数统一转换至解题方视角**：
       $$\text{roi\_score\_lead\_solver} = \begin{cases} +\text{roi\_score\_lead\_defender}, & \text{做活题（解题方 = 防守方）} \\ -\text{roi\_score\_lead\_defender}, & \text{杀棋题（解题方 = 进攻方）} \end{cases}$$
       其中 `roi_score_lead_defender` 仅在 ROI 掩码内对 `ownership` 期望积分计算（彻底剥离外部劫材区与填充区干扰）。
   * **四级字典序（无论做活还是杀棋，统一取最大）**：
     1. `StatusRank(status, goal, preference_order)` 最大（筛选出最高等级集合 $M^*$）；
     2. `is_sente_solver` 优先（解题方先手定型 > 后手定型，结合定型 PV 末手应答与可选中性先手单官归属）；
     3. `roi_score_lead_solver` 最大（同级中落后最优者超过 `0.6` 目则标记 `is_suboptimal = true`）；
     4. 证据等级更高（`kRuleProven > kEngineEstimated`）且搜索收敛最快 / PV 最简明。
3. **教学反驳树提炼与带证据级轨迹落盘（`TreeDistiller`）**：
   * 提炼正解主线与 Top-3 诱错反驳分支（过滤劫材区、先手测试点与无意义单官），输出标准多分支 SGF；
   * `TrajectoryRecord`（JSONL）强制写入 `status`、`evidence_level`、`stop_reason`、`history_origin`、`history_assumption`、`status_goal_achieved`、`tiebreak_optimization_completed` 与 `budget_stats`，确保 Phase 2 训练管线严格隔离“规则已证明黄金样本”与“有限搜索估计伪标签”。

---

## 四、 本期项目实现重点与技术难点攻关

### 难点 1：死活框围墙“借气畸变”与不可构造场景防线
* **问题描述**：外围填充墙过近会给原题攻方外围子或守方目标块错误借气；而在大 ROI 或远端征子题中，强行构框要么截断远端逃出路线，要么在 19 路盘上根本放不下多枚价值 $> 2 \times S_{\text{ROI}}$ 的独立劫材。
* **攻关方案**：
  1. **支持范围前置拦截 + 双向不变量校验**：先执行 `S_ROI <= 64` 与远端征子/开放逃出检测，不满足立即返回对应 `FramingError`；构框后强制验证所有人工块 100% Benson 净活且原题活跃棋块气数/眼位 100% 不变。
  2. **劫材模板四步可执行自检**：每枚注入劫材逐一验证发起合法性、应答封闭性、脱先实际损益 $> 2 \times S_{\text{ROI}}$ 与独立次数，不满足则明确降级或返回 `kKoBankInfeasible`，绝不强行构造失效劫材。

### 难点 2：古典死活“盲点妙手”的极低先验概率漏算（兼容 `v1.18.2`）
* **问题描述**：部分名题正解第一手（送吃、一路愚形、倒脱靴弃子）的神经网络原始 Policy 极低，PUCT 容易将其饿死；且正式发布版 KataGo `v1.18.2` 不支持 `focusMoves`。
* **攻关方案**：
  1. **根节点噪声 + C++ 显式急所聚焦查询**：在 `overrideSettings` 中设置 `wideRootNoise = 0.08 ~ 0.12`；对 `FocusMoveScanner` 选出的未充分探索急所，在统一预算内直接以增量 `moves` 下发显式单步子查询（`max_focus_queries <= 4`），零引擎版本风险且结果直接可比。
  2. **预算受控回退全扫**：常规搜索未找到可行解时，在剩余 `total_query_budget` 额度内按启发分+先验降序探测 ROI 空点，超额未查点如实记录进 `unchecked_candidates`。

### 难点 3：中国数子位置全局同形规则（`chinese-ogs`）下的双活、劫争与历史一致性
* **问题描述**：① 中国规则下双活棋块实子本身归属各自活子，不可按“棋子归属度接近 0”判双活；② KataGo `"chinese"` 为简单劫，与本地 Superko 状态机直接冲突；③ SGF 摆子前若存在历史劫禁，静态摆子无法还原。
* **攻关方案**：
  * **五重双活判据**：守方棋子 $\ge +0.60$、攻方内圈 $\le -0.60$、公气空点 $|O_{\text{dame}}| < 0.35$、非 Benson 两眼净活、双探针稳定，并统一标为 `kEngineEstimated`。
  * **全链路锁定 `chinese-ogs` + 三类历史输入契约**：本地、引擎与标注共用 `AREA + KO_POSITIONAL`；新起摆子题从当前盘建立历史（`kFreshSetup`），可重放历史题强校验 `history_base_board + pre_moves` 后同步传给引擎（`kVerifiedHistory`），仅有劫点且依赖缺失 PSK 历史的题直接返回 `kUnresolved`（`kIncompleteHistory` / `kIncompleteKoOnly`），并通过 TT 历史键隔离防止缓存误复用。

### 难点 4：长驻子进程高并发管道通信、两阶段取消延迟与跨平台后端管理
* **问题描述**：高并发下 JSON 拆包粘包、`terminate` 晚到残余包泄漏、跨线程 resume 协程竞态、以及取消派发与引擎实际停算延迟混淆。
* **攻关方案**：
  1. **Asio + Boost.Process v2 异步帧驱动**：独立读写协程管理 `readable_pipe`/`writable_pipe`，读协程复用单实例 `simdjson::ondemand::parser`（带 `SIMDJSON_PADDING`），经 `asio::post` 切回安全 executor 唤醒协程。
  2. **取消闭环与双阶段延迟埋点**：`std::stop_callback` 发送 `terminate` 后将 `QueryRegistry` 条目标记为 `kCancelling`，等待 KataGo 回传终止响应包或超时后再安全回收；分别统计**取消派发延迟（`< 5ms`）**与**引擎停止确认延迟（P95 `< 50ms`）**。
  3. **看门狗、缓存清理与双平台后端**：定期空闲发送 `clear_cache`，异常热重启；配置层统一管理 **Linux TensorRT 10 / CUDA** 与 **macOS Metal** 后端及权重校验哈希。

---

## 五、 任务分解（WBS）与验证准备规划

本期拆解为 **6 个正交工作包**，总研发周期 **20 ~ 24 个工作日（约 4~5 周，WP-0 与 WP-1 并行启动）**：

### 5.1 研发任务分解表（WBS）

| 阶段 / 任务编号 | 模块名称 | 核心开发内容 | 前置依赖 | 交付物与接口验收点 | 预估工期 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **WP-0** | **双拆分基准题库与数据飞轮 Schema** (`bench/datasets/`) | 建设物理隔离的**调参集（200 题）**与**冻结盲测验收集（500 题 = 380 核心 + 120 扩展）**，补全 `accepted_first_moves`、`ProblemGoal`、`SurvivalSemantics`、`HistoryOrigin` 标注及带 `EvidenceLevel` 的落盘 Schema | 无（与 WP-1 并行） | 调参集/盲测集 SGF 与 JSON 清单、评测口径冻结文档 | 4~5 天 |
| **WP-1** | **基础棋盘与 SGF 组件** (`common/`) | `chinese-ogs`（`AREA + KO_POSITIONAL`）$19\times 19$ 盘面状态机、三类 `HistoryOrigin` 与 `pre_moves` 重放核验、带历史键的 Zobrist 哈希、零拷贝 SGF 解析与导出 | 无 | `BoardState`、`SgfCodec` 及可重放历史/仅劫点未决用例 100% 通过 | 2~3 天 |
| **WP-2** | **拓扑分析与边界可验证死活框** (`topology/` & `framing/`) | 极性/生存语义识别、Benson 算法、静态判死（仅 `kKeepOriginalChain` 启用，`kLiveInZone` 禁止静态判死）、支持范围校验与 `FramingError`、三项构框不变量（含加框盘 `pre_moves` 重放核验）、解析动态 Komi、四步自检三态劫材库、先手单官 | WP-1 | 支持范围内 100% 通过三项不变量与劫材四步自检；“区内一手接回区外活棋”不误判死；远端征子/大开放逃出/大 ROI 放不下模板/**历史落点与人工墙重合**四类反例正确返回失败码 | 6~7 天 |
| **WP-3** | **KataGo `v1.18.2` 异步管道适配器** (`engine/`) | `Boost.Process v2` + `Asio` 守护池、`v1.18.2` 协议序列化（`chinese-ogs`、双边 `allowMoves`+`pass`、`±400` 贴目、`overrideSettings`、`includeMovesOwnership`）、`simdjson` 复用、`BLACK` 视角归一化、`stop_callback` 取消回收与双阶段延迟埋点 | WP-1 | 真实 `v1.18.2` 二进制集成测试通过双边限制/`pass`/贴目边界；1000 并发压测零泄漏，派发延迟 `< 5ms`、停算确认 P95 `< 50ms` | 3~4 天 |
| **WP-4** | **协程求解控制与后处理** (`solver/`) | `TsumegoSolverBackend` 契约、`QueryBudgetTracker` 全流程账本、三态探针、C++ 显式聚焦子查询、命题绑定短路与两阶段目标追踪、预算受控深化+TT+回退截断、三类证据等级输出、隔离未决的解题方视角字典序排序、反驳树与轨迹落盘 | WP-2, WP-3 | 端到端贯通，完整输出 `LifeStatus`+`EvidenceLevel`+`StopReason`+`HistoryAssumption`+两阶段状态；开启与关闭优选下的败着先返回测试及杀棋/超时/未决回归用例 100% 通过 | 6~7 天 |
| **WP-5** | **CLI 工具、调参隔离与盲测验收** (`service/` & `bench/`) | 批处理评测 CLI、仅在 **200 题调参集**上网格调优参数并冻结、在 **500 题盲测集**上单次运行生成最终验收报告、火焰图与 Phase 2 难例靶标沉淀 | WP-0, WP-4 | 盲测验收报告、参数冻结 manifest、难例数据集 | 3 天 |

---

### 5.2 分级验证体系与统一验收口径（Verification Plan）

严格执行三级自动化测试门禁：

1. **L1 确定性算子、排序与协议单元测试（GoogleTest）**：
   * **规则与三类历史一致性**：
     1. `kSetupPosition`：从摆子盘面建立新历史，报告 `history_assumption = kFreshSetup`；
     2. `kGameHistory`：构造“同一终局盘面、不同可重放 `pre_moves` 导致不同简单劫禁/PSK 禁着”成对用例，核验**原盘及每个实际加框探针盘**的重放盘面、行棋方与禁着一致性，断言本地 `BoardState`、KataGo `v1.18.2`（`chinese-ogs`）合法着及 Zobrist TT 隔离 100% 一致（验证原始错误历史返回 `kInvalidHistory`）；另构造**“原始历史有效，但历史曾落子后被提的点与人工墙重合导致加框盘重放冲突”反例**，断言保留 `history_assumption = kVerifiedHistory` 并返回 `kUnknown` + `kUnresolved` + `StopReason::kFramingUnsupported` + `FramingError::kHistoryFrameConflict`（绝不误报 `kInvalidHistory`）；
     3. `kKoOnlyWithoutHistory`：仅有 `initial_ko_point` 且无法静态确认结论独立于缺失前序历史时，断言默认返回 `kUnknown` + `kUnresolved` + `StopReason::kIncompleteHistory` + `history_assumption = kIncompleteKoOnly`。
   * **Benson 与静态终局边界测试**：60 组用例覆盖真眼净活、双活（返回 `false`）、盘角曲四、倒脱靴/弃子做活、**“目标区内仅余 1 个空点但紧邻区外守方两眼活棋（守方落子即可接回活棋）”**以及“ROI 一侧攻方净活但另一侧仍可重活”反例——断言 `kLiveInZone` 下上述用例**100% 不触发静态 `ProvenDead`（`kRuleProven`）**；仅 `kKeepOriginalChain` 在原棋串被提空时触发 `ProvenDead`（`kRuleProven`）。
   * **OR/AND 命题短路顺序不变性回归**：在异步并发单测中构造做活题（候选 A 证死、候选 B 证活）与杀棋题（候选 A 证活失败、候选 B 证死杀净），**分别在 `optimize_sente_and_score = true` 和 `optimize_sente_and_score = false` 两种模式下**显式测试“败着先返回、胜着后返回”与相反顺序，断言两次均须保留胜着且最终输出完全一致（校验精确公式 `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`）；同时验证开启优选且存在两手同级最优时，`status_goal_achieved` 不会在 `tiebreak_optimization_completed` 之前提前取消可能更优先手/目数的兄弟候选。
   * **排序与极性防错回归（必测三类用例）**：
     1. 杀棋题中“一手杀净（`kDead`）与一手超时（`kUnknown`）并存” → 必须选杀净，未决手进入 `unresolved_moves`；
     2. 杀棋题中“两手均杀净但攻方 ROI 所得不同” → 必须选 `roi_score_lead_solver` 更高（即守方失血更多）的一手；
     3. “所有候选均未知” → 必须返回 `kUnknown` + `kUnresolved`，禁止随意选点。
   * **构框正向与反例测试**：支持范围内 200 题 100% 通过三项不变量与劫材四步自检；**远端征子、超大开放逃出、大 ROI 放不下劫材模板、历史落点与人工墙重合**四类反例 100% 返回明确 `FramingError` / `kFramingUnsupported`。
   * **真实 `v1.18.2` 二进制协议冒烟**：实测双边 `allowMoves`、`"pass"`、`±400.0` 贴目边界、`chinese-ogs` 规则与 `terminate` 残余包回收。
2. **L2 黄金基准题库盲测验收（严格区分调参集 200 题 vs 冻结盲测集 500 题）**：
   * **单题评判冻结规则**：① 要求**首手命中 `accepted_first_moves` 且 `LifeStatus` 定性同时正确**才计通过；② 任何 `kUnresolved`（含超时、预算耗尽、构框不支持）一律计入分母且**按未通过（0 分）计**；③ 同步汇报“全量通过率”、“已定性子集精确率”与“未决率”，防止通过提高拒答率刷高准确率。
   * **18K~5D 核心验收集（380 题，对应总体 $\ge 96\%$ 目标）**：
     * 基础死活与杀棋子集（200 题，15K~1D，做活/杀棋各半，含倒脱靴）：**$\ge 98\%$**（$\ge 196/200$）；
     * 劫争与双活子集（100 题，含紧气先/后手劫、缓气劫、双活、有眼杀瞎）：**$\ge 93\%$**（$\ge 93/100$）；
     * 字典序先手与目数优选子集（80 题，含先手/后手活杀与目数对比）：**$\ge 95\%$**（$\ge 76/80$）；
     * **核心集总门槛**：三组各自达线且核心集总体 **$\ge 365/380$（$96.05\% \ge 96\%$）**，与总体目标口径 100% 自洽。
   * **2D~6D 高段盲点手筋扩展集（120 题）**：单列考核 **$\ge 90\%$**（$\ge 108/120$）；同时对**全量 500 题盲测集设定总底线 $\ge 475/500$（$\ge 95.0\%$）**；失败难题连同 `EvidenceLevel` 与完整轨迹自动沉淀至 Phase 2 攻坚靶标集。
3. **L3 性能、预算与稳定性验收门禁（SLA Gates）**：
   * **生产延迟指标**（Linux + RTX 4070 + KataGo `v1.18.2` TensorRT 10 FP16 + 锁定权重）：常规题 P50 **$< 0.6\text{s}$**，P95 **$< 2.2\text{s}$**（全流程受 `total_query_budget <= 32` 硬保护）；
   * **取消延迟拆解指标**：取消派发延迟（`request_stop` 至写入 `stdin`）**$< 5\text{ms}$**；引擎停止确认延迟（发 `terminate` 至收到终止回包）**P95 $< 50\text{ms}$**；
   * **本地开发基线**（macOS Apple Silicon + KataGo `v1.18.2` Metal 后端）：功能、规则与定性输出与生产一致；
   * **稳定性指标**：7×24 小时压力批处理连续求解 50,000 题，C++ 主进程 RSS 内存增长 $< 10\text{MB}$，零崩溃、零死锁与取消句柄泄漏。
