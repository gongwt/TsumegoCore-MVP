| 文档属性 | 内容说明 |
| :--- | :--- |
| **项目代号** | `TsumegoCore-MVP`（Phase 1：敏捷验证引擎） |
| **文档版本** | v1.14 M0 冻结与复核尾项闭环版（2026-12-02）。对齐 v1.13 复核尾项：统一 `ISolveProgressSink` 在 `sink != nullptr` 时正常完成或取消排空结束后、`co_return SolveReport` 前**恰好回调 1 次**终态 `SolveStage::kCompleted`（事件须在同步回调内完成按值复制再交显示线程、返回后零回调，D3）；同步精确描述与写盘顺序一致的两类可达强停恢复点（D2）。运行结果待实现验证。 |
| **文档权责** | **第一阶段（Phase 1 MVP）架构、契约与验收唯一依据**；研发任务拆解、分工与排期唯一事实来源见 [task.md](../task.md)；[《围棋死活题精准求解方案by google carbon》](./围棋死活题精准求解方案by%20google%20carbon.md) 仅作为长期研究路线与 Phase 2 演进参考 |
| **开发语言与标准** | **C++20**（Linux GCC $\ge 12$ / Clang $\ge 15$、Windows MSVC $\ge 19.34$ [VS 2022 v143 + `/utf-8` `/Zc:__cplusplus` `/permissive-`]、macOS Homebrew LLVM/GCC $\ge 12$，均须校验 `<stop_token>`/`std::jthread`） |
| **核心技术路线** | 边界可验证的自适应铁壁死活框 + 按需三态可控劫材注入（逐盘独立配平） + 局部 ROI（显式含 `pass`）约束 + KataGo `v1.18.2`（`b18c384nbt`）并行分析引擎 + 全流程预算受控显式子树与聚焦验证 |
| **设计目标** | 交付高可靠死活求解核心库与批处理 CLI（详细排期与角色分工见 [task.md](../task.md)）；先在 macOS Apple Silicon 本地联调贯通，再于 Windows/Linux GPU 环境完成标定与盲测验收；核心盲测集（380 题）准确率 $\ge 96\%$（全量 500 题 $\ge 95\%$）；提供供二期替换后端的 C++20 Concept |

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
  * **`Concepts` & `std::span` & C++20 错误返回封装**：编译期约束 Solver 领域契约，统一锁定 vcpkg **`tl-expected`** 封装为别名 `tsumego::v1::Expected<T, E>`（对齐 C++23 `std::expected`，不依赖 C++23 标准库），用于表达构框失败、引擎异常等显式错误码。
  * **`std::jthread` & `std::stop_token` / `std::stop_callback`**：管理引擎守护线程生命周期，支持协作式短路取消，并在适配器内部自动桥接 KataGo `terminate` 指令。
  * **`<bit>` 标准库**：加速棋盘掩码运算（`std::popcount`, `std::countr_zero`）。
  * **Linux / Windows / macOS 三平台工具链兼容**：
    * **Windows x64（开发与生产部署）**：Visual Studio 2022（`MSVC >= 19.34` / Toolset `v143`），CMake 强制注入 `/utf-8`（统一源码与执行字符集为 UTF-8）、`/Zc:__cplusplus`、`/permissive-`、`NOMINMAX` 与 `WIN32_LEAN_AND_MEAN`；文件 I/O 统一经 `std::filesystem::path`（UTF-8 / Wide API 转换或应用程序 UTF-8 Manifest ActiveCodePage），确保含中文路径与题名在非 UTF-8 系统代码页下不乱码、不失配；
    * **Linux x64（开发与生产部署）**：GCC $\ge 12$ 或 Clang $\ge 15$；
    * **macOS Apple Silicon（本地开发）**：若默认 Apple Clang 对 `std::jthread`/`std::stop_token` 支持不完整，需在 CMake 中强制检出或切换 Homebrew LLVM/GCC $\ge 12$。
* **核心依赖组件**：
  * **构建工具**：CMake ($\ge 3.25$) + Ninja + vcpkg（明确维护 `x64-windows`、`x64-linux`、`arm64-osx` 三类 triplet 锁定基线）。
  * **JSON 处理**：`simdjson`（每条读协程复用单实例 `simdjson::ondemand::parser` 与带 `SIMDJSON_PADDING` 的缓冲区）+ `nlohmann/json`（构造请求）。
  * **异步 I/O 与子进程管道**：`Boost.Asio` + **`Boost.Process v2`**（使用 `boost::process::v2::process` 搭配 `asio::readable_pipe` / `asio::writable_pipe`，避免 Boost 1.86+ 弃用的 `process::v1::async_pipe`）；**Windows 专项要求**：管道按二进制帧读写并兼容 `\r\n`（CRLF）行尾，子进程启动附加 `CREATE_NO_WINDOW` 避免弹窗，且通过 **Windows Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）** 绑定 `katago.exe` 子进程树，防止主进程异常退出后残留孤儿进程占用显存。
  * **基础支撑库与工具链锁定**：
    * 错误返回：`tl-expected`（vcpkg）；
    * 校验哈希：内置轻量单头文件 RFC 6234 SHA-256（如 `picosha2`），避免在 Windows 额外打包 OpenSSL DLL；
    * CLI 参数解析：`CLI11`（vcpkg，纯头文件，原生支持子命令与 UTF-8）；
    * 结构化日志：`spdlog`（vcpkg，强制仅写 `stderr` 或日志文件，严禁污染 `stdout` JSONL）；
    * 单元测试：`GoogleTest`（vcpkg）；
    * 验证后置静态战报（WP-6b `tools/report_viewer/`）：**Python 3.10+ 零第三方依赖标准库脚本**（跨三平台免编译，只读消费 `out_dir/`）。
* **底层推理引擎、唯一权重与规则基线冻结**：
  * 锁定 [KataGo v1.18.2](https://github.com/lightvector/KataGo/releases/tag/v1.18.2) 的分析协议。v1.18.0 对日式地域计分的修复依赖网络训练，使用旧 b18 权重与中国数子规则的一期不计该收益。[上游修复说明](https://github.com/lightvector/KataGo/releases/tag/v1.18.0)
  * **协议边界说明**：由于上游 `focusMoves` 截至 `v1.18.2` 尚未合入正式发布（仅存在于未发布 `master` 分支 `efb7450b` 起），**Phase 1 严禁向 `v1.18.2` 二进制发送 `focusMoves` 字段**；启发式急所提权改由 C++ 控制器在统一预算内通过增量显式子查询（保留历史后追加 m）实现。
  * **唯一权重与配置 Manifest 两步冻结**：
    * **一期唯一验收权重选型**：锁定 **`b18c384nbt` 卷积网络**（延续既有 RTX 4070 / TensorRT FP16 延迟目标所基于的模型家族，使归属度阈值、准确率与端到端延迟统一对齐至同一套配置）；
    * **第一步（WP-3 前冻结具体权重文件与多平台后端）**：推荐选用官方训练库（[KataGo 官方权重清单](https://katagotraining.org/networks/)）中的 **`kata1-b18c384nbt-s9996604416-d4316597426`**；在各目标平台的独立 `engine_manifest.json` 中显式记录**完整文件名、下载来源、实际 `.bin.gz` 文件的 SHA-256 校验和，以及对应后端精确版本（TensorRT / CUDA+cuDNN / Metal / OpenCL 与 Windows 随附运行时 DLL 版本）**；**Linux x64 与 Windows x64 生产部署**（`KataGo v1.18.2` + **TensorRT 10** FP16，或官方 `v1.18.2` **CUDA + cuDNN $\ge 9.8$**；Windows 无 N 卡开发机可回退 OpenCL/Eigen）与 **macOS Apple Silicon 本地联调**（`KataGo v1.18.2` + **Metal**，回退 Eigen）共用同一份冻结权重与分析配置；
    * Linux TensorRT、Windows TensorRT 与 macOS Metal（及 Windows OpenCL/Eigen）均计划从同一 `v1.18.2` 标签源码构建；`v1.18.2` 官方发布直接提供 **Linux x64 与 Windows x64 的 CUDA + cuDNN $\ge 9.8$ 预编译包**（如 `katago-v1.18.2-cuda12.8-cudnn9.8.0-windows-x64.zip`），但 `v1.18.2` 的 TensorRT 预编译指引指向 `v1.18.1`，后者**绝不得**登记为 `v1.18.2`。WP-3 按平台分别记录实际源码提交或预编译包来源、构建选项、运行时依赖版本与可执行文件（ELF / `.exe`）SHA-256，并在各自生产平台独立实测性能（不把 Linux 实测值直接外推为 Windows 值）。
    * **第二步（500 题盲测前冻结判定阈值）**：文中 `0.65 / 0.60 / 0.35` 等归属度阈值与候选最低访问数（`min_candidate_visits`）仅作为**初始值**，须在 200 题调参集上基于已冻结的 `b18c384nbt` 权重完成校准，并将最终阈值参数与权重 SHA-256 写入同一份 `engine_manifest.json` 后，方可用于 500 题盲测及延迟验收；
    * **后续同条件对照说明（[上游 b10 每访问棋力说明](https://github.com/lightvector/KataGo/releases/tag/v1.17.1)）**：`b10c384` Transformer 留作后续同条件对照实验（不把“TensorRT 10.16 以上才划算”设为硬门槛——按 KataGo `v1.18.2` 发布说明，TensorRT 在传统卷积网络上可能更快，而 Transformer 在部分 GPU 上使用 CUDA + cuDNN 更快；未来是否切换权重须在相同题集与墙钟预算下，以首手与定性联合准确率、未决率及 P95 延迟实测结果为准）；
    * **规则与视角强约束**：`reportAnalysisWinratesAs = BLACK`，全链路规则统一锁定 **`rules: "chinese-ogs"`**（中国数子 `SCORING_AREA` + 位置全局同形禁着 `KO_POSITIONAL` + `TAX_NONE` + `multiStoneSuicideLegal = false`），彻底消除 KataGo `"chinese"`（实为 `KO_SIMPLE`）与本地 Superko 状态机的合法着分歧。

### 2.2 系统分层架构图

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│                        接入与服务编排层 (Facade & API Layer)                    │
│   SgfCodec (零拷贝解析/导出)  │  TsumegoSolverService (协程生命周期/超时/落盘)   │
│   预留只读观测通道: ISolveProgressSink (WP-4 预留，WP-6 人机 CLI / HTML / 二期 GUI 消费) │
└───────────────────────────────────────┬──────────────────────────────────────┘
                                        ▼ (C++20 Concept: TsumegoSolverBackend)
                                        │  Input: TsumegoProblem (+ 可选 ISolveProgressSink*) -> Output: SolveReport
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
├── solver/          # TsumegoSolverBackend Concept、ISolveProgressSink 预留回调、KataGoFramedSolver、全流程预算账本、三态探针与低访问补查、双活结构校验、严格证明短路、解题方视角排序、反驳树裁剪
└── service/         # 对外C++ SDK头文件、JSONL 评测批处理 CLI（WP-5 优先），以及验证后置的单题/目录批量 CLI 与终端展示层（WP-6a；HTTP/SSE/gRPC 留作 Phase 2 扩展）
tools/
└── report_viewer/   # （WP-6b 验证后置，独立解耦）只读消费输出目录生成离线单文件交互棋盘战报 report.html
bench/
└── datasets/        # 物理隔离且同构去重的调参集（200题）与冻结盲测集（500题 = 380核心 + 120扩展）、engine_manifest.json 与回归评测脚本
tests/               # 规划中的单元测试、协议回包样例、SGF 回放与引擎集成测试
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
   * 题目须能从原盘目标串或显式目标区唯一识别受攻对象。**联合校验规则**：`target_coord` 指向空点（无棋子），或同时传入 `target_coord` 与 `target_zone` 但 `target_coord` 所在棋串与 `target_zone` 不相交时，直接返回 `StopReason::kInvalidProblemConfig`（附 `ErrorDetail`）；仅传 `target_zone` 且区内包含多个互不相干对象导致守方不明时返回 `kAmbiguousGoal`。区域重活允许目标串延续、目标在区内重新落子成活或一手接回区外活棋。根盘已有而与目标无关的活块不充当证明见证。记录目标原串坐标、区域掩码和实际见证块。保原串按原有棋子的身份追踪，提尽后倒扑落回原坐标仍属新串。
2. **历史起点三模式（`HistoryOrigin`，严格对齐 KataGo `v1.18.2` 协议能力）**：
   * `kSetupPosition`（纯摆子新起题，无前置劫禁）：从当前摆子盘面建立新的 PSK 历史起点，本地 `BoardState` 与 KataGo `initialStones`（`moves = []`）100% 一致，写入 `history_assumption = HistoryAssumption::kFreshSetup`。
   * `kGameHistory`（携带可重放前序历史 `history_base_board + pre_moves`）：执行两阶段重放核验——① **原盘历史核验**：本地先在原始 `history_base_board` 上按 `chinese-ogs` 规则重放 `pre_moves`，核对所得盘面、行棋方与禁着状态与 `initial_board` / `to_play` 一致（不一致 → `kUnresolved` + `StopReason::kInvalidHistory`）；通过即确立原始历史有效（`history_assumption = HistoryAssumption::kVerifiedHistory`）。② **加框探针盘重放核验**：在 F2 为每个实际探针盘加框后，**必须在每个探针盘的 `framed_history_base_board` 上再次完整重放 `pre_moves`**，核对所得题面（ROI 与原题棋子）、行棋方及相关劫禁/PSK 禁着与原盘一致后方可提交 KataGo；若原始历史有效但加框盘发生冲突（如历史曾落子后被提的点与人工墙重合），须**保留 `history_assumption = HistoryAssumption::kVerifiedHistory`**，返回 `StopReason::kFramingUnsupported` + `FramingError::kHistoryFrameConflict`。
   * `kKoOnlyWithoutHistory`（仅有摆子与 `initial_ko_point`、缺失完整可重放前序历史）：KataGo `v1.18.2` 无独立 `initialKoPoint` 字段，根节点屏蔽首手回提无法恢复完整 PSK 历史。**默认保守规则**：凡输入为 `kKoOnlyWithoutHistory`，只要无法静态确认结论独立于缺失历史，一律直接返回 `best_status = kUnknown, evidence_level = kUnresolved, stop_reason = StopReason::kIncompleteHistory`，并记录 `history_assumption = HistoryAssumption::kIncompleteKoOnly`。
3. **原盘确定性规则证明算子（Phase 1 唯一 `kRuleProven` 来源）**：
   * **盘面归属铁律**：所有产出 `kRuleProven` 的规则校验，**必须在未加框的原题盘面（原题根盘面，或原盘施加一着合法候选后的未加框子盘面）上独立执行**。即便候选着法由搜索引擎在死活框内发现，也必须回到未加框原盘独立复验通过后方可授予 `kRuleProven`；**严禁将人工铁壁参与成活的 Benson 命中、单条 PV 末端的成活、或有限预算 ROI 搜索结果升级为 `kRuleProven`**。
   * **原盘静态净活（`ProvenAlive` / `kRuleProven`）**：在未加框原盘上运行经典 Benson 算法，仅当防守方目标块（或 `kLiveInZone` 下 `target_zone` 内可归属于题目目标的防守方见证块，含与区外原盘活棋连通成活者）不依赖任何人工墙即满足 Benson 无条件净活时，标记 `kUnconditionalAlive` + `kRuleProven`。
   * **原盘静态净死（`ProvenDead` / `kRuleProven`）**：
     * **仅对 `SurvivalSemantics == kKeepOriginalChain` 启用**：在未加框原盘上，当且仅当原 `target_chains` 全部被提空、不再存在于棋盘时，判定 `kDead` + `kRuleProven`。
     * **对 `SurvivalSemantics == kLiveInZone` 彻底撤销静态 `ProvenDead`（`kRuleProven`）资格**：即使 `target_zone` 内无守方子、空点连通分量 $\le 2$ 且相邻攻方均有 $\ge 2$ 口外气，若空点紧邻区外守方活棋，守方仍可落子一手接回活棋；因此 `kLiveInZone` 局面严禁静态判死，必须保留搜索验证，预算耗尽返回 `kUnresolved`。
   * 若任务在根盘已经终结，无需寻找一手（如目标本已无条件净活），返回 kRuleTerminated 与盘面状态、kRuleProven，best_moves 为空，goal_proving_move 为空，候选达标、同级优选与根最优标志均为 false。该结果回答当前盘面，不能伪造一手 pass。其余无推荐的退出返回 kUnknown / kUnresolved。
4. **局部战术急所启发器（`FocusMoveScanner`）**：
   * 扫描局部对称中心点、扑吃点、一二路虎口急所，生成排序后的 `heuristic_focus_moves` 列表，供 C++ 控制器在统一预算内构造显式增量聚焦子查询。

---

### 功能点 F2：边界可验证的自适应铁壁死活框与逐探针贴目 (`TsumegoFramer`)
**职责**：将支持范围内的局部残局转化为无脱先诱因、气数保真的 $19 \times 19$ 探针盘面集合，并为**每一块实际探针盘独立配平贴目**；对不支持或无法无损构造的局面显式返回错误码。

1. **支持范围与不可构造错误契约（`FramingError`）**：
   * **Phase 1 支持范围**：角部、边部或局部中腹封闭/半开放死活题，要求 $S_{\text{ROI}} \le 64$（可配置上限）且外围剩余盘面足以容纳双层铁壁、背景平衡填充与满足价值下界的劫材模板。**跨全盘远端征子与超大开放中腹全局作战题不在 Phase 1 保证范围内**。
   * 返回 `Expected<FramedProbeSet, FramingError>`，错误码涵盖：`kRoiTooLarge`、`kOpenLadderEscapeRisk`、`kKoBankInfeasible`、`kFrameInvariantFailed`、`kHistoryFrameConflict`。**执行边界**：构框前仅执行 F1 根盘终局检查（根盘已终局直接返回 `kRuleTerminated`）；若根盘未终局且构框失败，直接返回 `StopReason::kFramingUnsupported`（保留 `history_assumption`，不额外执行隐式 1-ply 全盘规则扫描，`all_candidates_evaluated = false`、`root_optimality_confirmed = false`）。
2. **动态 ROI 计算与 `pass` 放行硬约束**：
   * 按最小包围盒外扩 `margin`（封闭方向 `2` 路；半开放方向 `3 ~ 4` 路）；`kGameHistory` 下尽量避开 `pre_moves` 涉及的历史落点。
   * 在每个方向沿目标相关块、相邻待定块及其外气扩展到棋盘边或原盘独立活边界。依赖均在边界内可核对时算封闭；有外气出口时按半开放方向扩展并复验。若追逃、连接或征子应手仍跨拟建边界，或无法排除上述影响，返回 kOpenLadderEscapeRisk。ROI 默认上限 64，随构框配置入 manifest。
   * 分别为黑白序列化一项 allowMoves，包括 ROI 各点、F3 模板给该方的全部发起／兑现／应答坐标、显式 "pass"，以及启用时的先手测试点。原盘与探针盘分别校验落子合法性。所有子查询沿用该探针的边界。
3. **外围铁壁、三项构框不变量与中性先手测试单官**：
   * **三项自检不变量**：① *正向*：用作固定边界的铁壁与背景填充块（可交换的劫材模块按 F3 单独验收） 100% 通过 Benson 净活自检；② *反向*：原题活跃棋块气数、邻接与眼位拓扑 100% 不变；③ *加框历史重放不变量*（仅 `kGameHistory`）：每个实际探针盘均须通过 `framed_history_base_board + pre_moves` 全量重放核验，所得题面、行棋方与相关劫禁/PSK 禁着须与原盘一致，否则返回 `FramingError::kHistoryFrameConflict`。
   * **中性先手测试单官（可选辅助探针）**：在远离 ROI 与劫材区的隔离边界预留 1 处对称中立官子点。**必须显式记录启用状态（`sente_dame_enabled`）、`allowMoves` 接线与固定计分约定**：未启用时不占位、不加入 `allowMoves`、不计入贴目；启用时**必须将该单官坐标同时加入 `allow_moves_black` 与 `allow_moves_white`**（否则引擎无法走到该测试点），且该对称空点及保护子对外围差值贡献记为 `0`，确保先手方占得时净增对称收益。
   * 数子算例：从黑方看，中立一点由黑占得为 +1，白占得为 −1。两种终局相距 2 目，占点一手相对中立只增 1 目。抢得该点本身不足以判先手。
4. **逐探针独立动态贴目配平公式（Per-Probe Dynamic Komi Calibration）**：
   * 固定采用 `rules: "chinese-ogs"`。由于严苛（$\mathcal{B}_{\text{strict}}$）、宽松（$\mathcal{B}_{\text{lenient}}$）、均衡（$\mathcal{B}_{\text{equal}}$）三种探针盘的劫材归属与外围子力分布不同，**必须对每块实际探针盘 $p \in \{\text{strict}, \text{lenient}, \text{equal}\}$ 分别独立计算贴目**：
     * 设探针盘 $p$ 中非 ROI 区（含铁壁、背景蜂窝填充，以及**按已验证参考态计价的劫材库**）黑/白合计点数为 $A_B^{(p)}, A_W^{(p)}$；
     * **劫材库参考计价规则**：每个劫材模板必须声明其参考状态；**仅当模板已通过 F3 四步验证确认“发起并被应答”能产生可重复且与 ROI 局部战斗独立的定型结果时，才按该定型参考态计入 $A_B^{(p)}, A_W^{(p)}$ 配平基线**；对手忽略劫材造成的净损益（`ActualThreatSwing`）是探针要探测的核心效应，**严禁在配平中抵消**。
     * 设 ROI 总面积 $S_{\text{ROI}}$、防守方原题子数 $N_D$、ROI 空点数 $E_{\text{ROI}}$，估算防守方存活时在 ROI 内预期子空 $S_{\text{alive}} \approx N_D + \alpha E_{\text{ROI}}$（初值 $\alpha = 0.55$，随调参集微调），死亡时 $S_{\text{dead}} \approx 0$：
       $$\Delta_{\text{target}} = s_D \cdot \bigl(S_{\text{alive}} - S_{\text{ROI}}\bigr), \quad \text{Komi}_{\text{calibrated}}^{(p)} = \operatorname{clamp}_{[-400, +400]}\Bigl(\operatorname{round}_{0.5}\bigl((A_B^{(p)} - A_W^{(p)}) + \Delta_{\text{target}} + \delta_{\text{sente}}^{(p)}\bigr)\Bigr)$$
       其中防守方为黑时 $s_D = +1$、为白时 $s_D = -1$；$\delta_{\text{sente}}^{(p)}$ 为可选中性先手单官的显式修正项（对称模板下为 `0`）。
   * 推导：若 ROI 全部分配，守方占 x 点时黑方局部差为 s_D(2x − S_ROI)。活、死两种终局的黑方差中点为 s_D(S_alive + S_dead − S_ROI)，取 S_dead≈0 即得上式。白贴目从黑方总差中扣除一次；已含贴目的全盘 scoreLead 不再扣贴目。遇公气按两端实际黑白面积差取中点，中立点贡献 0，pass 无坐标贡献。保存参考态、原始值、半目取整值及钳制值。
   * 在调参集变动 α、ROI 边界和劫材模板，检查无劫控制题与黑白对换。参考态无法计价、钳制改变基线或同一控制题随模板翻转时，停用该配置的探针定性。单题的必要探针不可信则返回未决；独立原盘规则见证仍有效。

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
   * 每枚模板登记 owner、发起点、忽略后兑现点、应答方及其应答点。对最终双边白名单重放以上四步，额外从尚未发起的状态枚举对方在模板内可抢占的点；若能提前破坏使用次数、劫材方向或损益下界，拒绝该模板。白名单按方静态开放，不能表达“发起后才可应答”。
2. **三态劫材探针变体（均独立计算贴目）**：
   * **$\mathcal{B}_{\text{strict}}$（严苛探针：守方 0 劫材，攻方 3 劫材）**：守方仍呈存活特征 $\implies$ 指向净活或双活倾向（`kEngineEstimated`）。
   * **$\mathcal{B}_{\text{lenient}}$（宽松探针：守方 3 劫材，攻方 0 劫材）**：严苛态死亡、宽松态翻转存活 $\implies$ 判定为打劫倾向（`kEngineEstimated`）。
   * 均衡探针（守方 2 枚、攻方 2 枚）仅细分有合法单劫交换见证的翻转候选。记录首提方、先找劫材方、缓气额外手数及已应答／忽略的劫材损益。在冻结模板和参考交换下，均衡态支持守方保住目标或攻方杀净时，分别估为守方有利或不利劫。首提本身不决定有利方。无可重放见证、方向冲突、探针未齐、多劫、长生或 PSK 历史无法核对均返回未决。

---

### 功能点 F4：领域层解耦契约、全流程统一预算与严格证明短路 (`SearchController`)
**职责**：在 Solver 领域层与 Phase 2 解耦；在 Phase 1 内部以统一预算账本编排 KataGo `v1.18.2`（`b18c384nbt`）并发探针、逐候选访问门禁补查、原盘规则复验、严格证明短路与回退全扫。

#### 关键 C++20 接口契约定义
```cpp
namespace tsumego::v1 {

template <typename T, typename E>
using Expected = tl::expected<T, E>; // 锁定 vcpkg tl-expected，零异常跨层传错

enum class Color : uint8_t { kEmpty = 0, kBlack = 1, kWhite = 2 };

struct Coord {
    uint8_t row = 0; // 0..18，第 1 路起或从左上角 (0,0) 起，全仓统一固定映射至 SGF aa..ss
    uint8_t col = 0;
};

struct MoveOrPass {
    uint16_t index = 361; // 0..360 为 row * 19 + col；361 表示 pass；固定坐标序即 index 升序
    constexpr bool is_pass() const noexcept { return index == 361; }
    auto operator<=>(const MoveOrPass&) const = default;
};

struct ColoredMove {
    Color color = Color::kBlack;
    MoveOrPass move;
};

struct BitMask361 {
    std::array<uint64_t, 6> words{}; // 覆盖 361 个交叉点（<bit> std::popcount / std::countr_zero）
};

struct BoardState {
    uint8_t board_size = 19; // 默认且一期仅支持 19；非 19 触发 StopReason::kInvalidProblemConfig
    BitMask361 black_stones;
    BitMask361 white_stones;
    std::optional<Coord> simple_ko_point;
    uint64_t position_hash = 0; // 含黑白子与行棋/历史关键域，chinese-ogs PSK 由 BoardHistory 维护
};

struct ErrorDetail {
    std::string field;                        // 触发问题的字段或阶段（如 "board_size" / "acceptable_statuses" / "rules"）
    std::string reason;                       // 结构化可读错误说明
    std::optional<std::string> query_id;      // 引擎报错时关联的 KataGo query_id
    std::optional<std::string> actual_rules;  // KataGo 替换规则警告返回时的实际 rules 字符串
};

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
    uint32_t tier2_max_plies = 4;               // 显式验证的初始深度（从候选子盘算起），入 manifest
    uint32_t timeout_ms = 5000;
};

struct BudgetUsageStats {
    uint32_t root_probe_queries = 0;
    uint32_t focus_and_refill_queries = 0;      // 急所聚焦 + 低访问必需探针补查
    uint32_t tier2_queries = 0;
    uint32_t fallback_queries = 0;
    uint32_t total_wall_ms = 0;
    std::vector<MoveOrPass> unchecked_candidates; // 已完整枚举但尚未尝试定性的原盘合法着，含仅因 ROI 限制而未查者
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
    std::vector<ColoredMove> pre_moves;         // kGameHistory 必填带颜色前序着法序列（与 KataGo moves 协议对齐）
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
    std::optional<bool> is_sente_solver;                           // 解题方是否先手定型
    std::optional<double> roi_score_lead_solver;                     // 解题方视角 ROI 局部目数期望（越大对解题方越有利）
    std::string solver_facing_label;                        // 解题方视角可读标签（如杀棋题将 kDefenderUnfavorableKo 译为“攻方有利劫”）
    bool is_suboptimal = false;
    std::vector<MoveOrPass> pv;
};

struct SolveReport {
    std::optional<ProblemPolarity> resolved_polarity; // kAuto 唯一解析后的实际极性（kLive/kKill），歧义时为空
    LifeStatus best_status = LifeStatus::kUnknown;    // 有主推荐时镜像其状态；根盘已证时为根盘状态（守方视角）
    EvidenceLevel evidence_level = EvidenceLevel::kUnresolved; // 镜像主推荐；根盘已证时为该盘面证据
    std::optional<MoveOrPass> goal_proving_move;      // 当且仅当 status_goal_achieved == true 时非空，按 F5 规则指明 kRuleProven 证明着（kFindSatisfyingMove 证明成功时恒等于 best_moves[0].move）
    bool all_candidates_evaluated = false;            // 原盘全集已建立、非空且每手均获定性
    bool root_optimality_confirmed = false;           // 仅在能严格证明不存在更高等级且满足本次同级优选要求时为 true（达标仅证出非最高档或仅引擎估计全覆盖时均为 false）
    StopReason stop_reason = StopReason::kBudgetExhausted;
    HistoryAssumption history_assumption = HistoryAssumption::kFreshSetup;
    bool status_goal_achieved = false;                // 是否存在原盘 kRuleProven 候选证明当前查询目标成立（达标模式证出非最高档时此项为 true，但 root_optimality_confirmed 仍可为 false）
    bool tiebreak_optimization_completed = false;     // 本次排序所需比较已完成；可含引擎估计
    std::optional<FramingError> framing_error;
    std::optional<ErrorDetail> error_detail;          // 非空用于 kInvalidProblemConfig / kInvalidHistory / kEngineError 等结构化排障
    std::optional<bool> is_sente_solver;                     // 镜像主推荐着法 best_moves[0].is_sente_solver
    std::optional<double> roi_score_lead_solver;               // 镜像主推荐着法 best_moves[0].roi_score_lead_solver
    std::vector<MoveEvalSummary> best_moves;          // 包含原盘 kRuleProven 候选（免受访问门禁限制）及通过访问门禁且已定性的引擎估计候选
    std::vector<MoveEvalSummary> unresolved_moves;    // 单独隔离保存的超时/低访问/未决引擎候选
    BudgetUsageStats budget_stats;
    SgfTree solution_sgf;
    TrajectoryRecord flywheel_record;                 // 显式继承 goal_proving_move、单候选证据级、all_candidates_evaluated、root_optimality_confirmed 与 manifest 哈希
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

// ---------------- 以下为 Phase 1 内部 KataGo v1.18.2 客户端契约 ----------------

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
    Color initial_player = Color::kBlack;
    Color defender_color = Color::kBlack;       // 供适配器将 BLACK 视角归一化为防守方视角（杀棋题中与 initial_player 相反）
    float calibrated_komi = 0.0f;               // 针对本探针盘独立计算，0.5 步长对齐，范围 [-400, +400]
    uint32_t max_visits = 800;
    bool include_ownership = true;
    bool include_moves_ownership = true;
    KataGoOverrideSettings override_settings;
    std::vector<MoveOrPass> allow_moves_black;  // ROI ∪ 黑方发起／兑现及应答白方劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    std::vector<MoveOrPass> allow_moves_white;  // ROI ∪ 白方发起／兑现及应答黑方劫材点 ∪ (启用时的中性先手单官点) ∪ {"pass"}
    uint32_t allow_until_depth = 1000000000;    // v1.18.2 协议上限，每次查询均设置，覆盖探针整个搜索深度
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

struct KataGoResult {
    uint32_t root_visits = 0;                   // 来自 KataGo rootInfo.visits（补查单步子查询时直接绑定为该候选 m 在探针 p 上的实际 visits）
    double root_winrate_defender = 0.0;
    double root_score_lead_defender = 0.0;
    std::optional<std::array<float, 361>> root_ownership_defender; // 来自顶层 ownership；提前终止或缺失时为 nullopt
    std::vector<MoveEvalInfo> move_infos;
    bool no_results = false;                    // KataGo 返回 noResults=true（含合法取消提前终止）
    bool was_cancelled = false;                 // 本次查询由 std::stop_token 取消并以终包收尾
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
};

class IKataGoClient {
public:
    virtual ~IKataGoClient() = default;
    virtual boost::asio::awaitable<Expected<KataGoResult, EngineError>> async_analyze(
        const KataGoQuery& query, std::stop_token st) = 0;
};

} // namespace tsumego::v1
```

#### 全流程统一预算、访问门禁与严格证明短路流程
1. **全局预算账本（`QueryBudgetTracker`）**：
   * 强制控制 `root_probe_queries + focus_and_refill_queries + tier2_queries + fallback_queries <= total_query_budget`（常规默认 `32`，高段模式 `64`），阶段额度用尽停止本阶段派发，全局额度用尽停止所有新查询，把未核查候选记入 `unchecked_candidates`。
   * 先按未加框原盘、行棋方与已确定的历史枚举全部合法根着 U（含合法 pass）。每手初始登记为 unchecked，ROI 限定探针可搜索的局部范围，moveInfos 提供抽样结果，两者都不缩小 U。原盘有规则见证或引擎通过门禁并得到状态后移入 best_moves；实际尝试但无结论移入 unresolved_moves；从未尝试的点（含零访问且未补查或区外未查）留在 unchecked_candidates。三组互斥，去重后的并集必须等于 U。探针人工动作不作原题推荐。合法短路只更新已经返回的结果。
   * 额度按基础双探、已出现翻转所需的均衡探针、急所与低访问补查、Tier-2、回退顺序分配；每发一个 analysis 查询占一份，全局和阶段额度同时预占，已派发的取消不退款。同阶段同优先级按急所分、两基础根探针报告的最大先验降序、固定坐标序排列，无先验按 0。普通与高段预设写同一个 total_query_budget 字段。历史、构框、规则配置失败或无法建立 U 时，覆盖与最优标志均为 false。
2. **Tier-1 根节点并发双探 + 按需第三探针 + 低访问补查门禁**：
   * 并发投递 $\mathcal{B}_{\text{strict}}$（0 vs 3，使用 $\text{Komi}_{\text{calibrated}}^{(\text{strict})}$）与 $\mathcal{B}_{\text{lenient}}$（3 vs 0，使用 $\text{Komi}_{\text{calibrated}}^{(\text{lenient})}$）；若呈现打劫翻转且预算充足，追发 $\mathcal{B}_{\text{equal}}$（2 vs 2，使用 $\text{Komi}_{\text{calibrated}}^{(\text{equal})}$）。
   * **原盘规则独立复验（免受访问门禁限制）**：对已选中核查的原盘合法根着（含搜索发现的候选着法），在未加框原盘执行该步落子后调用 F1 确定性算子；一旦原盘独立复验通过，**该候选直接获得 `kRuleProven` 并直接进入 `best_moves` 候选集，不受 KataGo 访问数门禁限制**（例如原盘已证杀，即便引擎仅访问 1 次且无补查预算，也必须保留该证杀候选）。
   * **逐 `(候选着法 × 必需探针)` 访问数与归属度门禁（仅作用于引擎估计路径）**：
     * 对未获原盘 `kRuleProven` 的候选着法 $m$，进入 F5 引擎定性矩阵前必须检查其在**所有必需探针**（基础判别需 $\mathcal{B}_{\text{strict}}$ 与 $\mathcal{B}_{\text{lenient}}$，打劫细分还需 $\mathcal{B}_{\text{equal}}$）上的记录是否同时满足：`visits(m, p) >= min_candidate_visits` 且 `ownership_defender.has_value()`。
     * 对已选入核查的候选，若任一必需探针不足：预算允许时发增量单步子查询（`moves = pre_moves + [m]`）补查；**由于补查回包的 `move_infos` 描述的是对手应手，适配器必须读取新根的 `KataGoResult::root_visits`（`rootInfo.visits`）与顶层 `KataGoResult::root_ownership_defender`（是否非空）并绑定至 `(m, p)`**！若预算不足，或补查因超时/取消提前结束导致实际 `root_visits < min_candidate_visits` 或 `!root_ownership_defender.has_value()`，该候选仍进入 `unresolved_moves`（`kUnknown` + `kUnresolved`），严禁强行定性。
3. **Tier-2 预算受控显式子树验证与严格证明短路**：
   * **历史保真与防误复用置换表**：始终固定通过加框重放核验的 `framed_history_base_board` 并增量传递 `moves`；Zobrist 置换表键混入棋盘状态 + 行棋方 + 简单劫禁点 + PSK 路径位置哈希。
   * 对可能成为主推荐且存在探针冲突、关键公气或待核验抵抗的候选，按当前目标排序，依次核查 PV 首应、能提目标／破眼／提劫的合法应手，再核查引擎所列其余应手（同优先级按坐标）。每个子查询绑定候选、探针及完整历史路径，使用该探针冻结的 max_visits（初值 800），实际 visits 和 ownership 仍须过门禁。最多展开 tier2_max_plies 层，达到定型、反驳、深度或预算边界即回传。定型检测使用 F5 的有界关键应手检查，每次追加一手消耗深度；到界即返回未判清，不递归重启验证预算。
   * 仅在各必要探针和指定关键应手均获得可比较状态时，按解题方 StatusRank 在己方层取最大、对手层取最小。有限应手集的回传最多给根候选 kEngineEstimated。出现合法反驳则撤回被推翻的候选定性，能定较低档时按较低档重新进入 F5，否则记未决。到限仍有能改变结论的待查应手也记未决。深层规则见证不升级原题根着的证据。缓存复用须核对完整历史、探针、目标、配置及路径语义。
   * **严格证明绑定的 OR / AND 协作式短路取消**：
     * **OR 节点（解题方回合）**：单手证败（如做活证死、杀棋证活）仅排除该单一候选，绝不取消兄弟查询。
     * **`status_goal_achieved` 与 `goal_proving_move` 的严格定义（仅 `kRuleProven` 可置真）**：
       * 入口前置校验：若 `objective_mode == kFindSatisfyingMove`，须先校验 `acceptable_statuses != 0` 且 `(acceptable_statuses & ~kValidDefinedStatusMask) == 0`（禁止空集合、禁止包含 `kUnknown` 或未定义高位）；不满足则立即返回 `kUnknown` + `kUnresolved` + `StopReason::kInvalidProblemConfig`；
       * 若 `objective_mode == kFindSatisfyingMove`：存在候选 $m^*$ 获得 **`kRuleProven`** 且 `(acceptable_statuses & ToStatusBit(status(m^*))) != 0` 时，置 `status_goal_achieved = true`，并按 F5 确定性排序在已证达标着中定格 **`goal_proving_move`**（恒等于 `best_moves[0].move`）；
       * 若 `objective_mode == kFindBestStatus`：存在候选 $m^*$ 获得 **`kRuleProven`** 达到当前极性的**理论最高档**（`kLive` 为 `kUnconditionalAlive`、`kKill` 为 `kDead`），或已通过严格规则证明排除全部更高档位并证出当前最高可达档时，置 `status_goal_achieved = true`，并按 F5 确定性排序在已证最高档候选中定格 **`goal_proving_move`**；
       * **仅有 `kEngineEstimated` 结论时，绝不置 `status_goal_achieved = true`，绝不触发基于“已证成功”的兄弟取消**，而是按收敛（`kSearchConverged`）或预算/超时自然结束并保留 `kEngineEstimated`。（注：`kLiveInZone` 杀棋题因无静态规则判死，在求最高档时无法证明净死，属于确保严谨性的合理代价。）
     * **唯一合法短路公式**：
       `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`
       （无论是否开启先手与目数优选，`status_goal_achieved == true` 均为必要前提；关闭优选时达成严格证明目标即可短路，开启优选时须同时完成同级优选，时间或额度耗尽可按相应原因自然退出。注意：`kFindSatisfyingMove` 证出非理论最高档时允许按本公式结束达标查询，但绝不因此将 `root_optimality_confirmed` 置 `true`，详见 F5。）
     * **AND 节点（对手回合，作用于当前分支）**：仅当对手在原盘独立复验下证出一手推翻当前分支命题的规则反驳着法时（仅剪该层兄弟，深层见证不授予根候选 kRuleProven），才可短路取消对手的其余应手。
4. **回退全扫（Fallback Sweep）的预算截断规则**：
   * 达标模式在没有任何已定性且满足 acceptable_statuses 的候选时触发；求最佳模式在没有已定性候选，或已有候选均为解题方排序最低档时触发。回退核查尚缺证据的 ROI 内原盘合法着及 pass，按 F4 优先序补齐必要探针，复用同一候选／探针／历史已有的合格结果。每个请求占一份余额，不按候选个数计费。例如余额为 2 且三份证据均缺时先查严苛、宽松，若出现翻转且均衡探针无额度，该手记未决；未派发的其他候选仍登记为未查。
   * 需要的队列全部处理或已按上述条件无需启动回退，且没有因超时或额度截断必需工作时，可返回 kSearchConverged（有限搜索自然结束）。有必需工作因限额未做时返回 kBudgetExhausted，先到墙钟期限则 kTimeout。保留可用候选及其证据。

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
   * “定型”要求在可合法重放的局面中识别目标块与邻接攻方块，关键公气、提子、倒扑和破眼应手已在 Tier-2 限额内核查，所有相关应手给出一致的生存结构。保留完整加框 PV 与双方历史；从原题逐手核验相关块、轮次、提子与 PSK。映射需依赖人工手或删除手数导致行棋方、禁着改变时，不使用该变化作原盘双活依据。截断或分支翻转返回 kIndeterminate。
   * 目标均值采用守方正号。保原串取原目标棋子坐标掩码；区域重活取同一候选合法重放中与题意关联的区内见证块坐标（含区内接回部分）。采用两基础探针识别的见证坐标并集，在每份 ownership 上对同一非空掩码求算术平均。若均无存活见证，使用原题已标注的非空目标区域核验死亡倾向；掩码不明、混入无关活块或结果依赖见证选择则未决。

   | $\mathcal{B}_{\text{strict}}$ (0 vs 3) | $\mathcal{B}_{\text{lenient}}$ (3 vs 0) | $\mathcal{B}_{\text{equal}}$ (2 vs 2，按需) | 空间归属度（阈值初值，随 `b18c384nbt` 标定冻结）与共享结构校验 | 定性结果（守方视角）与证据级上限 |
   | :--- | :--- | :--- | :--- | :--- |
   | 目标存活 | 目标存活 | — | $\overline{O}_{\text{target}} \ge 0.65$，且（无公气中立触发 **或** `CheckSekiStructure == kNotSeki`） | `kUnconditionalAlive` (`kEngineEstimated`) |
   | 目标存活 | 目标存活，两个探针的目标归属均值差绝对值 < 0.1 | — | 公气中立触发（$\overline{O}_{\text{target}} \ge 0.60$、$\overline{O}_{\text{attacker\_inner}} \le -0.60$、$\lvert O_{\text{dame}}\rvert < 0.35$）**且** `CheckSekiStructure == kLikelySeki` | `kSeki` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **合法单劫交换后守方保住目标** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态守方占优 | `kDefenderFavorableKo` (`kEngineEstimated`) |
   | 目标死亡（$\le -0.60$） | 目标存活（$\ge +0.60$） | **合法单劫交换后攻方杀净目标** | $\overline{O}_{\text{target}}$ 随劫材反转，均衡态攻方占优 | `kDefenderUnfavorableKo` (`kEngineEstimated`) |
   | 目标死亡 | 目标死亡 | — | $\overline{O}_{\text{target}} \le -0.65$ | `kDead` (`kEngineEstimated`) |
   | 其余模糊/冲突/低访问/`kIndeterminate`/构框失败 | — | — | 不满足置信条件或双活结构未判清 | `kUnknown` (**`kUnresolved`**) |
   两探针同活但目标归属均值差绝对值达到稳定性阈值（初值 0.1）时先深化，仍有冲突则未决。两者均落在 [0.60, 0.65) 且无双活结构见证时属于灰区。归属均值无量纲，局部目差以目计，两者阈值分别标定。

2. **隔离未决、全局最优性严格真值表与全分支主推荐排序（`LexicographicRanker`）**：
   * **第 0 步：未决候选隔离、`all_candidates_evaluated` 与 `root_optimality_confirmed` 精确真值表**
     * 所有 `status == kUnknown || evidence_level == kUnresolved` 的候选移入 `SolveReport::unresolved_moves`，严禁参与极值排序；若已建立 U 且 best_moves 为空（所有着法未查或未决），返回 `best_status = kUnknown, evidence_level = kUnresolved, goal_proving_move = std::nullopt, status_goal_achieved = false, all_candidates_evaluated = false, root_optimality_confirmed = false`。
     * 正交设置两个根级状态标志：
       1. **all_candidates_evaluated** 为真当且仅当 U 已完整建立且非空，已定性着法集合与 U 相等，未决与未查均为空。输入失败、构框失败、根盘直接终局均返回 false。
       2. **`root_optimality_confirmed`**：**仅在“`status_goal_achieved == true`、能严格证明不存在更高 `LifeStatus` 档位、且已满足本次同级优选要求”同时成立时置 `true`**，严格采用以下真值表（与下方 S1–S9 及 L1 断言一一对应）：
          * **情况 A（置 `true`）**：同时满足三项前提——① `status_goal_achieved == true`（存在证明着满足查询目标，主推荐的证据另行检查）；② 存在严格规则证明排除“任何其他合法根着可达到更高 `LifeStatus` 档位”的可能（即 `best_moves[0]` 自身为 `kRuleProven` 且达到当前 `resolved_polarity` 的**理论最高档** `kUnconditionalAlive` / `kDead`，或已通过 `kRuleProven` 严格排除全部更高档位并证出可证最高档）；③ 已满足本次查询的同级优选要求：
            * 若 `optimize_sente_and_score == false`：无需同级优选，即已满足（此时即便另有候选因合法短路未查或超时，也不可能超越理论最高档，如 S2a、S2b、S5a）；
            * 若 `optimize_sente_and_score == true`：须同时满足 `tiebreak_optimization_completed == true`、`all_candidates_evaluated == true`，且不存在任何未被严格排除的候选能在同级先手/目数上超越 `best_moves[0]`（若同级先手/目数仅靠引擎估计比较，或 `best_moves[0]` 本身为 `kEngineEstimated`，仍不得置 `true`）。
            * 开启优选时，只有同级竞争者均已核查或严格排除，并且所有可能改变主推荐的同级比较均有结果，且未查／未决候选均已严格排除改变主推荐的可能，才置 tiebreak_optimization_completed。估计比较可以完成排序；根最优置真仍需严格排除超越。若唯一合法候选已证理论最高档，则无需两手间的先手、目数比较。关闭优选时完成标志保持 false。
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
         * `kKill`：**`kDead(5) > kDefenderUnfavorableKo(4) > kDefenderFavorableKo(3) > kSeki(2) > kUnconditionalAlive(1)`**（明确守方有利劫排在双活之前，这是反转本题守方偏好后的攻方排序，“有利”始终指守方）。
       * `kFindSatisfyingMove` 下使用类型安全的 `satisfies_target = (acceptable_statuses & ToStatusBit(status)) != 0` 判定达标，优先检查 `satisfies_target` 再按上述秩次排序。
     * **解题方展示翻译**：`MoveEvalSummary::solver_facing_label` 与 SGF 注解明确将守方视角劫翻译为解题方收益（例如杀棋题中 `kDefenderUnfavorableKo` 标注为“守方不利劫（对攻方有利）”）。
     * **ROI 局部目数统一转换至解题方视角**：
       $$\text{roi\_score\_lead\_solver} = \begin{cases} +\text{roi\_score\_lead\_defender}, & \text{resolved\_polarity == kLive} \\ -\text{roi\_score\_lead\_defender}, & \text{resolved\_polarity == kKill} \end{cases}$$
     * 固定 M 为该题原盘 ROI 的非人工点，在严苛与宽松探针上分别求守方归属度之和，按上式转换到解题方视角，以两值算术平均作为待验证的排序基线。若同组候选在严苛与宽松探针中的目差次序相反，按 WP-4／WP-5 专项验证确定的策略处理。全盘 scoreLead、贴目、测试单官与劫材损益均不加入 M。缺少任一必要张量则值为空。例：黑方守，两探针在 M 上分别合计 +3、+5，做活排序值 +4，同一盘面对攻方为 −4。
     * 先手是定型后解题方能先脱先的估计。启用单官测试时，在合法定型变化中验证解题方先脱先取测试点后，关键局部反驳不能降低既得档位；反向只能由对手先脱先时记后手。未启用、两探针不一致或无法核查反驳时记 null。按同一达标、档位的整组比较，若任一候选缺少先手值则整组跳过该键；比较局部目数的同一并列组也采用同样规则。结果仍可展示，缺项可能改变首选时优选完成标志为 false。
   * **全分支主推荐选择规则与确定性破平（完整覆盖 `(objective_mode, status_goal_achieved, optimize_sente_and_score)` 全部 8 种组合）**：
     * **顶层字段镜像不变量与确定性破平边界**：
       * `SolveReport::best_status`、`SolveReport::evidence_level`、`SolveReport::is_sente_solver`、`SolveReport::roi_score_lead_solver` **在存在主推荐时始终如实镜像主推荐着法 `best_moves[0]`**（绝不因 `status_goal_achieved == false` 而把已证首选的 `kRuleProven` 降级为 `kEngineEstimated`）。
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
     | **S3** | `kFindSatisfyingMove` + `optimize = false`（规则 1） | `acceptable = {净活, 双活}`；A=`kRuleProven(双活)`（非理论最高档），另有候选 B 未查/超时 | **`A`** | `kRuleProven` | **`A`** | **`true`** | **`false`** | 可结束达标查询并返回已证达标着 A，但尚无证据排除 B 达 `净活`，故 `root_optimality_confirmed` 必为 `false`（一期 L1 以合成规则桩注入已证双活；开启优选且 B 仍可能改变排序时只可按预算／超时退出，不触发成功短路） |
     | **S4** | `kFindBestStatus` + `optimize = true`（规则 2） | A=`kRuleProven(净活)`，B=`kEngineEstimated(净活, +1目)`，全部查完（交换 A/B 回包顺序） | **`B`** | **`kEngineEstimated`** | **`A`** | `true` | **`false`** | 求最佳等级且开启优选允许推荐收益更高的 B，`SolveReport::evidence_level` 如实填 B 的 `kEngineEstimated`，`goal_proving_move` 明确指向 A 且 A 保留 `kRuleProven` |
     | **S5a / S5b** | `kFindBestStatus` + `optimize = false`（规则 3a）/ `true`（规则 2） | A=`kRuleProven(净活)`（理论最高档），B 超时未决 | **`A`** | `kRuleProven` | **`A`** | `true` | **S5a: `true`**<br>**S5b: `false`** | 两例均 `all_candidates_evaluated == false` 且保留 A 的 `kRuleProven`；S5a 关闭优选不可能被超越，S5b 开启优选未完成同级核查故为 `false` |
     | **S6** | `kFindBestStatus` + `optimize = false`（规则 3b） | 纯引擎估计（无规则证明）：① A 估 `净活`、B 估 `双活`；② A、B 同估 `净活`（分别交换回包顺序） | ① **`A`**<br>② **坐标序更小者** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 参与排序候选集相同：按 `StatusRank > evidence_level > 固定棋盘坐标序` 选定唯一首选，交换顺序结果不变；全查完时 `all_candidates_evaluated == true` 但最优性仍为 `false` |
     | **S7a** | `kFindSatisfyingMove` + `optimize = false`（规则 3c） | 纯引擎估计（无规则证明），`acceptable = {净活, 双活}`：① A 估 `双活`（达标）、B 估 `守方有利劫`（不达标但默认秩次更高）；② A、B 同估 `双活`（分别交换回包顺序） | ① **`A`**<br>② **坐标序更小者** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 规则 3c：先检 `acceptable_statuses`（达标双活优先于不达标有利劫）再按 `StatusRank > evidence_level > 固定棋盘坐标序` 破平，同候选集下交换顺序结果不变 |
     | **S7b** | `kFindSatisfyingMove` + `optimize = false`（规则 3c 证据镜像边界） | `acceptable = {双活}`（仅接受双活）；A=`kRuleProven(净活)`（不达标），B 超时未决 | **`A`** | **`kRuleProven`** | **`nullopt`** | **`false`** | **`false`** | A 是唯一已定性候选成为首选，但 `best_moves[0].satisfies_target == false`；顶层严格镜像 A 的 `kRuleProven`（不降级为估计），同时向调用方明确“已证净活但目标双活尚未找到” |
     | **S8** | `kFindBestStatus` + `optimize = true`（规则 2 无证明路径） | 纯引擎估计（无规则证明）：A=`kEngineEstimated(净活, 后手, 0目)`，B=`kEngineEstimated(净活, 先手, +1目)`，全部查完（交换 A/B 回包顺序） | **`B`** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 补齐“求最佳等级 + 开启优选 + 无规则证明”组合：同候选集按四级字典序选出先手高目数 B，交换顺序结果不变；`all_candidates_evaluated == true` 但 `root_optimality_confirmed == false` |
     | **S9** | `kFindSatisfyingMove` + `optimize = true`（规则 2 无证明达标路径） | 纯引擎估计（无规则证明），`acceptable = {净活, 双活}`：A=`kEngineEstimated(双活, 先手, +1目)`（达标）、B=`kEngineEstimated(双活, 后手, 0目)`（达标）、C=`kEngineEstimated(守方有利劫, 先手, +3目)`（不达标），全部查完（交换回包顺序） | **`A`** | `kEngineEstimated` | `nullopt` | `false` | **`false`** | 补齐“达标查询 + 开启优选 + 无达标证明”组合：先按 `satisfies_target` 排除不达标 C，再在达标估计着 A/B 间按四级字典序选先手高目数 A，同候选集交换顺序结果不变 |
3. **教学反驳树提炼与带证据级轨迹落盘（`TreeDistiller`）**：
   * 原题 SGF 使用标准 B/W、AB/AW、PL、C（WP-1 在 `SgfTree` 中同步预留 `SQ/LB/TR/MA` 读写支持，供 WP-6a 视觉标记零改动复用），注解列出目标、证据和原盘可合法重放的引擎主变化及至多三条反驳。人工劫材与测试单官保存在独立探针轨迹中；不可映射时在原题分支最后合法节点截断并说明原因。
   * `TrajectoryRecord`（JSONL）强制写入 `goal_proving_move`、单候选 `evidence_level`、根 `all_candidates_evaluated` 与 `root_optimality_confirmed`、`resolved_polarity`、`stop_reason`、`history_assumption`、`budget_stats` 与 `engine_manifest` 哈希，供 Phase 2 严格隔离训练标签。

---

### CLI、配置与轨迹交换格式（一期）

批处理 CLI 规划为每行读一条 UTF-8 JSON 题目，每行输出一条带相同 problem_id 的结果（输入同时兼容 LF `\n` 与 Windows CRLF `\r\n` 行尾，输出固定采用 UTF-8 + LF `\n`；Windows 下 `stdin`/`stdout` 使用二进制模式或显式剥离 `\r`，避免文本模式破坏跨平台管道；遇到无法解析的非法 JSON 行时默认向 `stderr` 记录行号并以退出码 `2` 中止，防止静默漏题）。输入用 sgf 携带 19 路题面与行棋方，target_coord / target_zone 用 SGF 双字母原盘坐标，pass 单独编码为 "pass"。history_origin、polarity、survival_semantics 与 objective_mode 使用 F4 枚举名；省略可选参数时取 TsumegoProblem 默认值。显式题目字段与 SGF 冲突按 kInvalidProblemConfig 返回。kGameHistory 同时提供基础盘和带颜色的前序着法。单题状态由 stop_reason 表示；批处理成功产出每条结果时进程退出 0，调用／配置文件错误退出 2，引擎或 I/O 故障导致不能完成批次退出 1。SDK 保留完整 SolveReport，CLI 输出以下摘要并将候选、预算及 SGF 随详细轨迹导出。

输入示例：19 路左上角黑块围出 bb、db 两个独立单点眼，目标为 cb，黑行。

```json
{"problem_id":"corner-two-eyes","sgf":"(;FF[4]GM[1]SZ[19]PL[B]AB[aa][ba][ca][da][ea][ab][cb][eb][ac][bc][cc][dc][ec])","target_coord":"cb","polarity":"kLive","history_origin":"kSetupPosition"}
```

预期摘要（设计用例）。目标在原盘已活，不产生推荐着。

```json
{"problem_id":"corner-two-eyes","best_status":"kUnconditionalAlive","evidence_level":"kRuleProven","best_moves":[],"goal_proving_move":null,"status_goal_achieved":false,"tiebreak_optimization_completed":false,"all_candidates_evaluated":false,"root_optimality_confirmed":false,"history_assumption":"kFreshSetup","stop_reason":"kRuleTerminated"}
```

| 格式 | 必填字段与冻结时点 |
| --- | --- |
| engine_manifest.json · WP-3 | schema_version（整数），engine（标签、源码提交或预编译包来源、构建选项、可执行文件 ELF/`.exe` SHA-256），model（完整文件名、来源、文件 SHA-256），platform（OS 与架构 [Linux/Windows/macOS]、硬件、GPU 驱动/后端及精确版本、精度、编译器 [GCC/Clang/MSVC]、Boost 及 Windows 随附 CUDA/cuDNN/TensorRT/MSVC 运行时 DLL 版本），analysis_config（规则、BLACK 视角、并行度、最大在途、队列上限、TensorRT engine cache 路径）。每种平台对应实际产物。 |
| engine_manifest.json · 盲测前 | 冻结模板与配置版本、ROI 上限与边界、先手单官开关、α、稳定性与定性阈值、min_candidate_visits、max_visits、untilDepth、噪声和拓宽参数、tier2_max_plies、ROI 目差聚合方法及探针排序冲突策略、各阶段及总查询预算和墙钟。计算完整清单的 SHA-256。 |
| TrajectoryRecord · 每题一条 JSONL | schema_version、problem_id、manifest_sha256、目标区／目标串、极性、语义、模式和可接受集合，报告中各枚举与布尔字段，合法根着枚举是否完成、全集大小、候选及未查原因。完整候选记录包含原盘坐标、状态、证据及规则见证或探针 ID、各探针 visits、先手／局部目差（可空）、PV。每手另存 `roi_score_strict_solver`、`roi_score_lenient_solver`（数值或 null，单位为目，使用 F5 同一掩码与解题方视角，均为取平均前的单探针值）。缺值保留原因，不以零填补。 |
| 轨迹中的诊断信息 | 每笔查询的阶段、历史路径、探针及其参考态、实际贴目、耗时、完成或取消原因；劫争附首提方、先找劫材方、缓气额外手数（可空）及交换损益。Tier-2 每条结束的分支记录 `reached_plies`（非负整数，从候选子盘计 0，每追加一手加 1）与 `branch_stop_reason`（定型、反驳、达到深度、查询额度耗尽、墙钟超时、取消或引擎错误，按实际触发事件记录）。整题另存各阶段用量、stop_reason、构框错误（可空）和可重放 SGF。历史缺失时记录实际假设。 |

S4 的调用方先读主推荐 B 及其 kEngineEstimated，再按 goal_proving_move 找到已证 A。若要统计“已证理论最高档”，每题有至少一手获原盘规则见证且达到当前极性最高档时计一次，以进入选着阶段的题数为分母；同时单列以全部题目为分母的根最优率与根盘直接终局数。

---

### 人机交互与结果展示扩展规划（原则：验证功能优先、预留接口、WP-5 验收后置实现）

为保证第一阶段聚焦核心求解正确性与盲测验收，**WP-0 ~ WP-5 仅交付上述 JSONL 批处理评测 CLI 并预留只读观测接口 `ISolveProgressSink`**；面向人类用户的单题/目录批量交互与可视化展示安排在验证验收通过后的 **WP-6（方案 A：WP-6a 人机 CLI + WP-6b 独立静态 HTML 报告器）** 实现，且全程不改动已冻结的 `SolveReport` 与 S1–S9 契约：

1. **输入端扩展（WP-6a：统一 `tsumego-cli` 三种入口模式，100% 兼容 JSONL 管道）**：
   * **单题指定模式（`tsumego-cli solve <problem.sgf>`）**：
     * 支持直接读取单个 19 路 `.sgf` 文件（非 19 路按 `kInvalidProblemConfig` 返回）；支持人类 GTP 坐标（如 `C18`，跳过 `I`）与 SGF 双字母坐标（如 `cb`）双格式参数（如 `--target C18 --polarity live --mode best|satisfying --acceptable alive,seki --budget 32|64 --out-dir ./out`），非法命令行坐标语法以退出码 `2` 报错。
     * **原题 SGF 导入三轴正交预处理（严禁隐式抹除前序历史）**：
       1. **求解起点节点（`--at-node <node-spec>`，默认根节点 `0`）**：支持按主线手数（如 `ply:<N>`）或分支路径（如 `path:<i0.i1...>`）显式指定要求解的局面节点；当前序实战手与后续官方答案共存于同一 SGF 主线/变化树时，仅重放至该起点节点。
       2. **历史来源（`--history-origin auto|setup|game|ko-only`，默认 `auto`）**：
          * `setup`：仅限来源明确为新起摆子题（或纯根盘 `AB/AW/PL`、无主线前序手且无劫禁歧义在 `auto` 下亦可直通），构造 `kSetupPosition`（`history_assumption = kFreshSetup`）；
          * `game`：从根盘沿主线或 `--at-node` 指定路径重放至目标节点，提取 `history_base_board + ColoredMove pre_moves` 构造 `kGameHistory`（非法手顺或分叉歧义返回 `kInvalidHistory` / `kInvalidProblemConfig`）；
          * `ko-only`（配合 `--initial-ko <coord>` 或 sidecar 劫点字段）：构造 `kKoOnlyWithoutHistory`，按 F1 保守返回 `kUnknown + kUnresolved + kIncompleteHistory + kIncompleteKoOnly`，严禁为追求通过率篡改为 `kSetupPosition`；
          * **来源歧义诊断拒收**：默认 `auto` 下若 SGF 存在主线着法（文件内无法仅凭结构区分“前序实战历史”与“解题答案”）或带有劫禁标注但缺乏可重放历史，**严禁静默按新起摆子丢弃历史**，必须输出可操作输入诊断信息（提示通过 `--at-node`、`--history-origin` 或 `--strip-answers` 明确意图）：单题 `solve` 模式退出码 `2`；批量 `batch` 模式默认记为单题 `StopReason::kInvalidProblemConfig` + `ErrorDetail` 并继续下一题（开启 `--strict-input` 时直接退出 `2`）。
       3. **答案分支剥离（`--strip-answers` / `--no-strip-answers`，默认开启 `--strip-answers`）**：**仅剥离 `--at-node` 之后的后续答案/变化子树**，绝不删除 `--at-node` 之前的前序实战历史（实际发生剥离时向 `stderr` 打印提示；纯根盘明确新起摆子题可继续使用 `--history-origin setup --strip-answers` 快捷入口）。
     * **可选 sidecar 与参数优先级**：支持同目录同名 `<stem>.meta.json` 补充 `target_zone`/`acceptable_statuses`/`survival_semantics` 等结构化字段；生效优先级固定为 **`CLI 显式参数 > sidecar 元数据 > SGF 内属性 > TsumegoProblem 默认值`**（显式输入与棋盘规则/尺寸冲突时仍按 `kInvalidProblemConfig` 返回）。
     * **歧义交互引导**：单题触发 `kAmbiguousGoal` 时，终端输出带 `A–T / 1–19` 坐标的局部棋盘与候选连通块列表，提示用户追加 `--target <coord>` 重跑。
   * **目录批量模式（`tsumego-cli batch <dir-or-file>`）**：
     * 支持指定单文件 `.jsonl`、多题合集 `.sgf` 或题库目录（`[--recursive] [--glob "*.sgf"] [--jobs N] [--resume] [--out-dir ./out]`）；目录模式在 Linux/Windows/macOS 上**统一将相对路径分隔符归一化为正斜杠 `/`**（`lexically_normal().generic_string()`）并按 UTF-8 字节字典序确定性扫描，以去扩展名的归一化相对路径作为默认 `problem_id`（多题合集 `.sgf` 追加 `#001` 序号防冲突），保证跨平台 `problem_id` 与 `--resume` 完全一致；Windows 导出 `sgf/` 时同步规避非法文件名字符（`<>:"|?*`）与保留设备名。
     * **引擎池复用、每题输入摘要、原子提交与断点续跑（`--resume`）**：
       * 整批共享同一 KataGo 守护池，通过 `--jobs` 与 `engine_manifest.json` 的 `max_in_flight` 控流；单题业务/输入失败（构框不支持、历史不完整、非法盘面、来源歧义等）记录对应 `stop_reason` 并继续下一题；
       * **单题有效输入摘要（`input_sha256`）**：在应用 `CLI > sidecar > SGF > 默认值` 后，对每题规范化有效输入计算 SHA-256（覆盖 `board_size` / `initial_board` / `to_play` / `history_origin` / `history_base_board` / `pre_moves` / `initial_ko_point` / `target_coord` / `target_zone` / `polarity` / `survival_semantics` / `objective_mode` / `acceptable_statuses` / `preference_order` / `optimize_sente_and_score` 与生效预算参数），并写入 `summary.jsonl` 与 `checkpoint.jsonl`；
       * **单题写盘序与原子完成判据**：每题按固定顺序落盘——先写入启用的外部必需产物（如通过 `.tmp` 写完并原子 rename 的 `sgf/<problem_id>.sgf`），再追加并 `flush` 完整行至 `traces.jsonl` 与 `summary.jsonl`，**最后**追加并 `flush` 一条提交记录至 `checkpoint.jsonl`（含 `problem_id`、`input_sha256`、`manifest_sha256`、`required_artifacts`）；
       * **`--resume` 校验、残缺恢复与冲突处置**：先核验 `out_dir/run_meta.json` 的 `manifest_sha256` 与当前配置一致（不一致则拒绝混跑并退出 `2`）；随后清理残留 `.tmp` 文件并将 `checkpoint.jsonl` / `summary.jsonl` / `traces.jsonl` 末尾可能存在的未闭合残缺尾行截断至最后一条完整 `\n` 合法 JSON；仅当 `checkpoint.jsonl` 存在匹配的 `(problem_id, manifest_sha256, input_sha256)` 提交记录、对应 `summary.jsonl`/`traces.jsonl` 记录存在且 `required_artifacts` 全部存在非空时才可跳过；若发现同一 `problem_id` 的 `input_sha256` 发生变更（如同名换题、修改目标或 sidecar），**默认拒绝续跑并退出 `2`**（显式传入 `--recompute-changed` 时方重算并原子压缩旧记录）；对已替换写入 `sgf/<problem_id>.sgf` 但 `summary.jsonl` 尚未写完、已写入 `summary.jsonl` 但未完成 `checkpoint.jsonl` 提交，或已提交后缺失必需产物的未完成/残缺条目，自动清理/去重并在本轮重算，确保恢复后必需产物完整且每题最终仅保留严格 1 条有效结果。
     * **跨平台优雅中断与退出码**：Linux/macOS 捕获 `SIGINT/SIGTERM`、**Windows 注册 `SetConsoleCtrlHandler`（覆盖 `CTRL_C_EVENT` / `CTRL_BREAK_EVENT` / `CTRL_CLOSE_EVENT`，配合 `asio::signal_set`；作为 Windows 服务部署时同步桥接 SCM `SERVICE_CONTROL_STOP`）**，统一调用 `std::stop_source::request_stop()`，等待已完成题落盘并按难点 4 排空回收 KataGo 子进程后以退出码 `130` 退出；其余退出码与上文完全一致（`0` 整批完成、`2` 调用/配置/输入歧义/续跑清单或输入摘要冲突错误、`1` 引擎或 I/O 故障）。
2. **解题过程实时展示（WP-4 预留 `ISolveProgressSink`，WP-6a 接入终端看板）**：
   * 求解器在各阶段切换点通过可选 `ISolveProgressSink::on_progress` 抛出只读 `SolveProgressEvent`；`stdout` 为管道/重定向时保持纯净 JSONL，所有实时进度一律输出至 `stderr`；终端/看板适配器必须在求解 Asio strand 外运行，按值复制事件并采用**最新覆盖单槽位（latest-wins）合并**消费（终端写入变慢时允许丢弃中间过程帧但绝不阻塞求解 strand，并确保终态 `SolveStage::kCompleted` 刷新送达）：
     * **单题终端视图**：实时刷新当前阶段（原盘规则→构框→三探针→补查→Tier-2→回退）、已用查询 `used/total`、耗时与暂定领跑手（显式区分 `[规则已证明]` / `[引擎估计]`）；
     * **批量终端进度条**：实时显示完成比、速率（题/秒）、预计剩余时间（ETA）及三类证据计数（`规则已证 / 引擎估计 / 未决`）。
3. **解题结果多形态展示（WP-6a 终端 + 标注 SGF + 结构化目录；WP-6b 独立静态 HTML）**：
   * **终端人类可读解答卡（`--format text|json`，单题 TTY 默认 `text`）**：裁剪渲染 ROI+2 路 ASCII/Unicode 棋盘（Windows 控制台自动尝试开启 `CP_UTF8` 与 Virtual Terminal Processing，旧控制台或指定 `--ascii` 时自动退化为纯 ASCII 棋盘，标出目标块与 `1/2/3` 推荐位），分列主推荐着法（GTP 坐标 + 解题方视角标签 + 先手/目差 + 证据徽章）、`goal_proving_move`（直观区分 S4 中“推荐高目数 B、证明归属 A”）、`root_optimality_confirmed` 状态说明、主变化着序及预算耗时。
   * **标准 SGF 视觉标记规范（兼容 Sabaki / Lizzie / GoGui）**：在既有 FF[4] SGF（`AB/AW/PL/B/W/C`）基础上补充标准图形属性：`SQ` 标原目标块/目标区、`LB[A:1][B:2]` 标候选排名、`TR` 标 `goal_proving_move`、`MA` 标 Top-3 诱错败着；根盘已终局（`kRuleTerminated` 且 `best_moves` 为空）仅标 `SQ` 与根注释，不生成分支或伪造 `pass`；人工劫材与先手测试单官仍严格隔离在独立探针轨迹中。
   * **标准化批量输出目录（WP-6a）**：
     ```text
     out_dir/
     ├── run_meta.json          # manifest_sha256、CLI 参数、起止时间与汇总计数（兼作 --resume 校验基准）
     ├── checkpoint.jsonl       # 单题最后落盘提交账本（problem_id、input_sha256、manifest_sha256、required_artifacts）
     ├── summary.jsonl          # 机器可读全量摘要（含 input_sha256，与上文 v1.9 JSONL 格式兼容）
     ├── summary.csv            # UTF-8 表格汇总（默认无 BOM，可选 `--csv-bom` 兼容 Windows Excel 直接双击打开）
     ├── traces.jsonl           # 完整 TrajectoryRecord 诊断轨迹
     ├── sgf/<problem_id>.sgf   # 每题独立带标注教学变化图（经 `.tmp` 原子替换落盘，保留目录层级）
     └── report.html            # （WP-6b 可选生成）离线单文件交互式棋盘战报
     ```
   * **Phase 1B 独立可插拔静态交互 HTML 报告器（WP-6b，`tools/report_viewer/`）**：
     * 严格只读消费 `out_dir/` 产物，**零后端服务、零外网 CDN 依赖、零 C++ 内核耦合**，生成单文件 `report.html`（浏览器双击打开）：提供批量总览筛选（按状态、证据级、未决原因、耗时排序）、单题内嵌 SVG 棋盘交互打谱（前进/后退、切换正解主线与 Top-3 反驳、展示 S1–S9 证据徽章与 `goal_proving_move`），以及直接基于 `TrajectoryRecord` 的阶段耗时时间线与严苛/宽松/均衡三探针对比面板。
   * **Phase 2 双向交互式 Web/桌面 GUI 预留**：在 `service/` 扩展本地 HTTP + SSE 接口，直接复用 `TsumegoSolverBackend` 与 `ISolveProgressSink`，实现可视化摆题、鼠标点选/框选目标块、求解过程棋盘实时动画及用户试下即时反驳（Try-Move）。

## 四、 本期项目实现重点与技术难点攻关

### 难点 1：死活框围墙“借气畸变”、逐探针贴目漂移与不可构造防线
* **问题描述**：外围墙过近会错误借气；不同劫材库探针盘若共用同一贴目，会因外围子力差异引起基线漂移进而把非劫题误判成打劫；大 ROI 或历史落点与人工墙重合会导致构框失效。
* **攻关方案**：
  1. **支持范围前置拦截 + 三项构框不变量校验**：检查 `S_ROI <= 64` 与远端征子风险，构框后校验人工块 100% Benson 净活、原题活跃块气数不变、以及每个加框探针盘 `pre_moves` 重放无冲突（冲突归 `kHistoryFrameConflict` 且保留 `kVerifiedHistory`）。
  2. **逐探针独立配平 + 四步自检劫材库**：每枚劫材验证发起、应答定型独立性、脱先损益 $> 2 \times S_{\text{ROI}}$ 与独立次数；每块探针盘独立按验证后的参考定型态配平贴目，以无劫题切换模板后结论稳定验收。

### 难点 2：古典死活“盲点妙手”与低访问候选噪声隔离（兼容 `v1.18.2`）
* **问题描述**：极低先验妙手易被 PUCT 饿死；同时根节点 `includeMovesOwnership` 对低访问数（如 1~5 visits）候选的归属度噪声极大，直接套用定性矩阵会造成大量假劫/假活误判。
* **攻关方案**：
  1. **根节点噪声 + C++ 显式聚焦与低访问补查门禁**：在 `overrideSettings` 设置 `wideRootNoise`（初值 0.08，调参范围 0.08～0.12）；在调参集分项测 rootPolicyTemperature、rootFpuReductionMax 与 rootNumSymmetriesToSample 的召回与耗时；所有依赖引擎估计的候选进入 F5 矩阵前须通过 `(候选 × 必需探针)` 的 `min_candidate_visits` 门禁，不足则在预算内补发增量单步查询，余额不足则记未决。
  2. 回退按 F4 分模式触发，查询上限同时受全局余额和阶段额度限制。

### 难点 3：中国数子位置全局同形规则（`chinese-ogs`）下的双活结构辨析与历史一致性
* **问题描述**：① 仅凭公气中立归属度会把“首手尚无两眼、外侧有公气但后续可独立做活”误判为双活；② 单手自打吃可能是有效手筋，不能仅凭自打吃或截断 PV 判双活；③ `kGameHistory` 加框可能覆盖历史落点，仅有劫点输入缺 PSK 历史。
* **攻关方案**：
  * **公气初筛 + 共享 `CheckSekiStructure`**：在已定型 PV 终点上核对具体两方棋块、是否已成两眼、及填公气后的合法应手与提子结果；无法判清则输出 `kIndeterminate -> kUnresolved`，搜索结论上限固定为 `kEngineEstimated`。
  * **全链路锁定 `chinese-ogs` + 三类历史输入契约**：新起摆子建新历史（`kFreshSetup`），可重放历史经原盘与加框盘双重校验（`kVerifiedHistory` / `kHistoryFrameConflict`），仅劫点无法确认独立于缺失历史时默认返回 `kIncompleteHistory`。

### 难点 4：长驻子进程高并发管道通信、两阶段取消延迟与跨平台后端管理
* **问题描述**：异步全双工管道 JSON 拆包粘包、`terminate` 晚到残余包泄漏、跨线程 resume 协程竞态、以及取消派发与引擎实际停算延迟混淆。
* **攻关方案**：
  1. 每客户端用单线程 executor 或 strand 串行管理请求表与 FIFO 写队列，同时最多一个 async_write。请求标识含进程代次，重启隔离旧回包。池大小、最大在途数与排队上限入 manifest，队满时背压，排队时间计入墙钟。
  2. stop_callback 只投递取消。请求依次进入 Running、Cancelling、Draining、Closed，正常完成可从 Running 直接关闭。按原 (id, turnNumber) 的 isDuringSearch=false 收尾，包括 noResults=true；terminate 命令回显只记录收悉。每个请求仅完成一次，忽略已关闭请求的迟到包。写失败、子进程退出或取消超时，回收该代未完成请求并返回 `EngineError`。收到 rules 替换警告即作废该查询并排空回包，终止该题的引擎路径，丢弃受污染或不完整的引擎估计并将相关候选移入 `unresolved_moves`（未派发者留在 `unchecked_candidates`），仅保留独立取得的原盘 `kRuleProven` 候选；最终写入 `stop_reason = kEngineError` 与 `error_detail`（含 `actual_rules` 与 `query_id`）。[v1.18.2 分析协议](https://github.com/lightvector/KataGo/blob/v1.18.2/docs/Analysis_Engine.md#terminate)
  3. **Manifest 校验、Windows 进程托管与看门狗**：启动时校验冻结的 `b18c384nbt` 权重 SHA-256 与 KataGo `v1.18.2` 版本号，定期空闲发送 `clear_cache`，异常热重启；兼容 **Linux（TensorRT 10 / CUDA+cuDNN）、Windows（TensorRT 10 / CUDA+cuDNN，开发回退 OpenCL/Eigen）与 macOS（Metal / Eigen）** 三平台后端。**Windows 部署专项要求**：① 通过 Windows Job Object（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）托管 `katago.exe` 防止异常退出留下孤儿显存占用，并以 `CREATE_NO_WINDOW` 禁止子进程弹窗；② TensorRT 后端启动阶段须先完成 engine cache 预热后再放行线上/批处理计时流量，避免 Windows 首次编译 TRT 缓存触发 5 秒单题超时；③ 管道拆帧器兼容 `\r\n`（CRLF）。

---

## 五、 验证准备规划与任务分解引用

### 5.1 研发任务分解、角色分工与排期（唯一事实来源）
为避免设计规范与执行计划双份维护产生歧义，第一阶段 MVP 全部工程子任务拆解（`M0` 骨架冻结、`WP-0 ~ WP-5` 核心解题与验证、`M-Soak` 7×24h 压测，以及验证后置的 `WP-6a/6b` 人机交互与静态战报）、双轨并行角色分工（角色 A 核心算法主线 / 角色 B 数据、引擎与评测线）、各子任务涉及文件、依赖 DAG 及可执行验收命令，均统一收口维护于根目录 **[task.md](../task.md)**。

* **执行优先级与平台推进顺序**：核心求解与验证（`M0 + WP-0 ~ WP-5`）优先，人机交互（`WP-6a/6b`）预留接口并于验证通过后置实现；实机联调与验收顺序固定为 **先 macOS Apple Silicon（Metal/Eigen）本地联调贯通 → 再于 Windows x64 与 Linux x64 GPU 环境完成 200 题标定、500 题盲测与 7×24h 压测验收**。

### 5.2 WP-4 与 WP-5 的两项专项验证

本节仅规定两项专项验证的实验条件、行为边界与通过/冻结判据；具体负责角色、交付物路径与可执行验收命令统一收口在 [task.md](../task.md)（对应 **`T4.3`、`T4.5`、`T5.2`**）。WP-4 独立样例须物理隔离于 200 题调参集和 500 题盲测集。

| 验证项 | WP-4 算法行为与回归边界（[T4.3](../task.md) / [T4.5](../task.md)） | WP-5 标定与策略冻结判据（[T5.2](../task.md)） |
| --- | --- | --- |
| Tier-2 显式深度初值 4 | 构造候选落子后第 5 手才出现关键反驳的固定回包。其他预算充足时，深度 4 必须停在第 4 手、记深度到限并保留未决；放宽到 6 应读到反驳。另让额度先于深度耗尽，核对两种分支退出原因。 | 在同一批调参题、同一硬件、权重、visits、总查询及墙钟上限下，仅改变深度 2／4／6。逐档报告误判、未决、查询用量、回退可用余额及端到端 P95。记录保留 4 或调整的依据，将选定值写入 manifest。 |
| 严苛／宽松 ROI 目差均值 | WP-4 初期选取同档、同先后手且人工优劣明确的候选对，核对黑白视角、掩码和两份原始分数。测试两探针排序一致和相反两类情形，记录均值推荐是否命中标注。 | 用 200 题调参集中的适用题，对相同回包离线比较均值排序与冲突处理。若复核确认反向排序导致均值错选，则对存在该冲突的整个并列组跳过目差键，沿用 F5 后续破平键；若跳过可能改变首选，优选完成标志为 false。记录样本数、冲突数、两种处理的首选命中数和反例，盲测前冻结策略。 |

---

### 5.3 分级验证体系与统一验收口径（Verification Plan）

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
     3. `kLiveInZone` 下“目标区 1 空点紧邻区外守方两眼活棋”与“仅攻方外墙净活而目标仍可重活”反例绝不触发静态 `ProvenDead`；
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
   * **排序极性回归（必测三类）**：杀净与超时并存选杀净；两手均杀净且先手条件相同、局部目差均可用时选目差更高者；全未知返回 `kUnknown` + `kUnresolved`。
   * **构框、逐探针贴目与协议测试**：支持范围内 200 题通过三项不变量与劫材四步自检；**一对黑白互换劫材模板**检验贴目符号严格翻转；**无需打劫的控制题**验证切换劫材库不因外围基线漂移翻转死活；四类构框反例返回对应 `FramingError`；真实 `v1.18.2` + `b18c384nbt` 二进制冒烟通过双边 `allowMoves` + `"pass"` + **启用时的中性先手单官点**、`±400.0` 贴目、`chinese-ogs` 与 `terminate` 回收。
   * **v1.9 反例与预期输出**（以下为待执行验收）：

     | 输入／故障注入 | 可观察断言 |
     | --- | --- |
     | 引擎仅报可行着 A，遗漏合法 B 与 pass；另测构框失败 | A 保留估计，B 与 pass 若未查须入账。两例覆盖均为 false，人工动作不能占原题名额。 |
     | 按实际 JSON 重放单方劫材，含应答、忽略兑现、对方抢占；检查深于 30 手的可选点 | 双方应答合法、模板收益与独立次数符合声明、深层仍受限；抢占可破坏模板则 kKoBankInfeasible。进程发 rules 替换警告后即使再给出高 visits 也不得采用。 |
     | 单候选需三探针，仅余两份额度 | 严苛／宽松各计一次，如发生翻转，均衡查询不派发，该手为未决；所有阶段合计不超总额。 |
     | 真实一期算子，acceptable_statuses 仅含劫或双活，候选估计达标 | satisfies_target=true、kEngineEstimated、status_goal_achieved=false、goal_proving_move 为空，与 S3 合成规则桩分开验收。 |
     | 区内仅一手接回外部活棋／原有无关活块／原串提尽后倒扑 | 第一例可获原盘净活见证，第二例不得用无关活块作证；第三例两种生存语义分别判定。根盘已净活用 CLI 示例断言空推荐。 |
     | 两探针目标均值 0.62 且无双活结构；填气后可倒扑；仅靠人工劫材才能重放 PV | 第一例未决；后两例需合法反驳验证，无法还原或未定型即 kIndeterminate，均不得授予规则证明。另测单劫翻转但均衡态只有首提优势，无交换损益见证须未决。 |
     | ROI 同档同先后手候选 A、B，两探针中 A 相对 B 的目差分别为 +3、−1 | 从逐手轨迹重算出均值差 +1 和次序冲突。分别覆盖均值与整组跳过目差两种策略；启用后者时核对后续破平键与优选完成标志。 |
     | 命令回显先于原查询终包，或子进程重启后旧包迟到 | 回显不释放在途槽。原查询最终响应到达后只回收一次；进程故障单独记录，不能算作正常停算延迟样本。 |
     | WP-4 预留 `ISolveProgressSink` 零干扰、慢消费者与取消生命周期回归 | 确定性时钟 + 固定回包下对比 `sink = nullptr` 与非空 `sink`，两者 `SolveReport` 字段完全一致；事件阶段单调有序、不暴露探针人工着法、不抬升证据等级；在同步回调内完成事件按值复制后再交 strand 外慢消费者线程（不阻塞求解）；无论正常完成还是取消排空结束，在 `co_return SolveReport` 前**恰好回调 1 次**终态 `kCompleted`，`async_solve` 返回后零回调（可立即析构 `sink`）。 |
   * **WP-6 人机交互与静态战报后置验收（WP-5 盲测通过后执行，不阻塞核心门禁）**：
     1. **单题 `.sgf` 与目录批量 CLI（含正交三轴导入与原子断点续跑）**：验证 `--at-node` + `--history-origin (setup|game|ko-only)` + `--strip-answers` 三类关键样例（同终局异历史、主线同含前序手与答案、明确新起，以及 `ko-only` 保守退回与来源歧义诊断拒收）、GTP 坐标 `C18` ≡ `cb`、Windows/Linux 多子目录递归（含中文路径与 CRLF）产出完全一致的归一化 `problem_id`、`--resume` 校验 `manifest_sha256` 不一致退 `2`、同名换题/仅改目标拒跑（及 `--recompute-changed` 重算去重）、`.sgf` 已替换但 `summary.jsonl` 未写与 `summary.jsonl` 已写但 `checkpoint.jsonl` 未写（及残缺尾行、提交后缺 `.sgf`）强停恢复后产物完整且每题仅 1 条有效结果、Linux/macOS `SIGINT` 与 Windows `CTRL_C_EVENT` 刷盘并干净终止 KataGo 后退出 `130`；
     2. **SGF 图形标记与静态 `report.html`**：验证 `SQ/LB/TR/MA` 标记合法且不含人工劫材或测试单官（根盘终局仅 `SQ` 无分支）；验证 `report.html` 离线打开可完整交互打谱并正确区分 S4 主推荐/已证着与未决项。

2. **L2 黄金基准题库盲测验收（按题型主分组、按段位附统计，同构去重严格隔离）**：
   * **数据集隔离规则**：200 题调参集（仅用于 WP-5 标定）与 500 题冻结盲测集物理隔离，**每道原题及其全部 D4/黑白翻转同构变体仅归入唯一一个集合**；WP-0 冻结每题分组理由、段位标签与来源，盲测报告须公布**各段位实际题数与分段位准确率**。
   * **单题评判冻结规则**：① 首手命中 `accepted_first_moves` 且 `LifeStatus` 定性同时正确才计通过；② 任何 `kUnresolved`（超时/预算耗尽/低访问未补查/构框不支持）计入分母且按 0 分计；③ 报告分列“全量通过率”、“已定性子集精确率”、“未决率”、“单候选证据级分布”、“`all_candidates_evaluated` 占比”及“`root_optimality_confirmed` 占比”。
   * WP-0 登记来源与可使用范围、原始答案、多个可接受首手及各手对应的守方 LifeStatus、关键应手、终局和优选标注。标签词表将“净活／双活／净死”直接映射，劫须标守方利弊；只有“劫活”而无法细分的交复核。两人独立解读争议题并记录裁决。新解经原规则重放、复核后进入下一版题集，报告本轮按冻结标签评分的结果。只有题源明确新起才标 kSetupPosition，不转换仅劫点输入以提高分数。
   * 在 200 题调参集中用高难手筋子集检查低先验召回和未决率，记录标注吞吐与复核工时；500 题保持盲测。逐条重放输出 SGF 的合法性、提子与劫禁，并核对金标关键应手、终点和候选证据。80 题优选组另验先手标签与局部目差次序。公布每个证据等级的样本数、正确率与未决原因；任一错误的规则证明单列为正确性缺陷。四个分组下限之和为 473，全量 475 仍须独立满足。

   * **核心题型验收集（380 题，覆盖常规死活与杀棋主力题型）**：
     * 基础死活与杀棋组（200 题，做活/杀棋各半，含倒脱靴）：**$\ge 98\%$**（$\ge 196/200$）；
     * 劫争与双活组（100 题，含紧气守方有利/不利劫、缓气劫、双活、有眼杀瞎）：**$\ge 93\%$**（$\ge 93/100$）；
     * 字典序先手与目数优选组（80 题，含先/后手活杀与目数对比）：**$\ge 95\%$**（$\ge 76/80$）；
     * **核心集总门槛**：三组各自达线且核心集总体 **$\ge 365/380$（$96.05\% \ge 96\%$）**。
   * **高段盲点手筋扩展集（120 题）**：单列考核 **$\ge 90\%$**（$\ge 108/120$）；同时对**全量 500 题盲测集设定总底线 $\ge 475/500$（$\ge 95.0\%$）**；失败难题连同单候选/根证据级与完整轨迹沉淀至 Phase 2 攻坚靶标集。
3. **L3 性能、预算与稳定性验收门禁（SLA Gates）**：
   * **生产延迟待实测目标**（**Linux x64 / Windows x64** + RTX 4070 + KataGo `v1.18.2` + 冻结 `b18c384nbt` + TensorRT 10 FP16 或官方 `v1.18.2` CUDA + cuDNN $\ge 9.8$ + 冻结标定配置；**各生产部署平台与后端分别登记独立 Manifest 并独立出实测报告**）：常规题目标 P50 **$< 0.6\text{s}$**，P95 **$< 2.2\text{s}$**（TRT 后端须完成 engine cache 预热后计入延迟样本）；
   * **取消延迟拆解指标**：取消派发延迟（`request_stop` 至写入 `stdin`）**$< 5\text{ms}$**；引擎停止确认延迟（发 `terminate` 至收到原查询的最后一个目标 turnNumber 的最终回包）**P95 $< 50\text{ms}$**；
   * RTX 4070 上按实际部署 OS（Linux / Windows）分别记录实际 visits、根探针数、补查比例、排队时间与端到端分位数。两次满额 800 visits 若在 0.6 秒内完成，仅根探针阶段合计即需约 2,667 visits/s；此为预算换算。5 秒单题超时上限与 P95 分列。1000 并发按同时提交测量，同时披露引擎进程数、实际在途、队列峰值与背压耗时。
   * **本地开发基线**：**Windows x64**（MSVC 2022 + KataGo `v1.18.2` CUDA/TensorRT/OpenCL/Eigen）与 **macOS Apple Silicon**（KataGo `v1.18.2` Metal/Eigen）均共用同一冻结 `b18c384nbt` 权重与规则配置，功能、规则与定性输出与生产一致；
   * **发布前稳定性门禁（Post-WP-5 Release Hardening Soak，不计入 20~24 日开发工期，按实际生产 OS 执行）**：7×24 小时连续批处理求解 50,000 题，C++ 主进程常驻内存（Linux/macOS 测 RSS，**Windows 测 Private Working Set**）增长 $< 10\text{MB}$，零崩溃、零死锁与零管道/取消句柄泄漏（**Windows 同步监测进程 Handle Count 无持续爬升、且无孤儿 `katago.exe` 进程残留**）。
