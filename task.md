# TsumegoCore-MVP 第一阶段研发任务分解清单（`task.md`）

> **唯一来源声明**：本文件为 `TsumegoCore-MVP` 第一阶段（Phase 1 MVP）研发任务拆解、角色分工、前置依赖与可执行验收标准的唯一事实来源。系统架构、C++20 契约、定性分类、S1–S9 推荐规则及 L1/L2/L3 验收口径详见 [《围棋死活题智能求解系统（第一阶段 MVP）软件设计说明书》（v1.16）](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md)；二期演进参考 [《围棋死活题精准求解方案》](./docs/围棋死活题精准求解方案by%20google%20carbon.md)。

---

## v1.16 执行状态（2026-12-26 审计基线）

依据 `72a69f3` 和本轮本地修订。详见[三份附件逐项复核](./docs/v1.16-审计复核与处置.md)。本表作为共享状态入口，按每次交接更新提交、复核记录相对路径、证据摘要与停点。取消上一版工期估算，待覆盖与题源可行性确认后重估。既有代码允许修复，正式验收仍逐级检查前置证据。

| 任务 | 状态 | 剩余条件 |
|---|---|---|
| T0.1、T0.2、T0.3 | 已提交，本轮修订 | 公开枚举和 Schema 联检，三平台构建复验 |
| T0.4、T0.5、T0.6 | 阻塞 | 仓库无正式数据集，外部诊断不计入冻结。先过 T8.4 |
| T1.1、T1.2、T1.3 | 已提交 | 历史与 SGF 边界复测 |
| T2.1、T2.2、T2.3、T2.4 | 有代码，验收未闭合 | 缺冻结回归集及逐题通过记录 |
| T3.1、T3.4 | 部分验证 | Linux、生产 GPU、预热与取消样本待补 |
| T3.2、T3.3 | 已提交，本轮修订 | 协议、生命周期及跨平台复测 |
| T4.1、T4.2、T4.3、T4.4、T4.5 | 已提交，重新验收受影响路径 | 历次开发签收据此前交接，不能替代 T8.1、T5.2 |
| T5.1 | 已提交，P1 据交接签收 | 本轮修改导入、运行及评分，须重新联测 |
| T5.2、T5.3、T5.4、T5.5 | 暂停 | 数据、生产配置与实机报告未齐 |
| T7.1、T6.1、T6.2、T6.3、T6.4 | 后置 | 保留生产压测和人机接口计划 |
| T8.1、T8.2、T8.3 | 整改中 | 本轮有部分实现与本机回归，尚未全面签收 |
| T8.4 | 待联合裁决 | A24 rev2 与 B54 r1 保留各自停点，无正式实验放行 |

## 一、 全局执行原则、技术栈锁定与平台推进顺序

1. **执行优先级（核心验证优先、人机交互后置）**：
   * **最高优先级主线（`M0` + `WP-0 ~ WP-5`）**：完成核心求解器、KataGo `v1.18.2` 适配、200 题调参标定、500 题盲测与 `ISolveProgressSink` 只读接口预留。
   * **验证后置门禁与人机扩展（`M-Soak` + `WP-6a/WP-6b`）**：仅在 `WP-5` 盲测验收通过后启动，实现单题/目录批量交互 CLI、标注 SGF、结构化输出目录及零后端离线静态 `report.html`。
2. **双轨并行角色分工模型**：
   * **角色 A（核心算法主线）**：`WP-1 -> WP-2 -> WP-4`（棋盘状态机与 SGF、拓扑证明与边界可验证死活框、劫材库、协程求解控制器、双活结构校验与 S1–S9 排序）；
   * **角色 B（数据、引擎、跨平台与评测线）**：`WP-0 -> WP-3 -> WP-5 -> WP-6a`（同构互斥数据集与 Schema、macOS/Windows/Linux KataGo `v1.18.2` 异步适配与 Job Object/CRLF/Manifest 冻结、JSONL 评测 CLI、调参盲测与人机 CLI）；
   * **A + B 协同**：`M0`（契约头文件与构建基线冻结）、`WP-5` 错例复核与专项对照、`M-Soak` 7×24h 稳定性压测；
   * **独立可并行**：`WP-6b`（纯 Python 标准库静态 HTML 战报，在 `WP-6a` 输出格式冻结后可独立开发）。
3. **跨平台实机推进顺序**：
   * **阶段 P1（本地开发联调基线）**：优先在 **macOS Apple Silicon**（Homebrew LLVM/GCC $\ge 12$ + KataGo `v1.18.2` Metal/Eigen + `b18c384nbt`）跑通编译、L1 单测与 WP-3 冒烟；
   * **阶段 P2（生产 GPU 标定、盲测与压测）**：同步固化 **Windows x64**（MSVC 2022 v143 + `/utf-8` + Job Object + CUDA/cuDNN 或 TensorRT）与 **Linux x64**（GCC $\ge 12$ + TensorRT 10 / CUDA+cuDNN）构建产物与各自 `engine_manifest.json`，在目标生产环境分别独立运行 `WP-5` 标定/500 题盲测、`WP-6` 验证及 `7×24h` Soak（不直接把一平台实测值外推为另一平台结果）。
4. **锁定基础依赖（vcpkg triplet: `arm64-osx` / `x64-windows` / `x64-linux`）**：
   * `boost-asio`、`boost-process`（v2 API）、`simdjson`、`nlohmann-json`、`tl-expected`、`cli11`、`spdlog`（仅写 `stderr`/日志文件）、`gtest`；外加内置单头文件 RFC 6234 SHA-256（如 `third_party/picosha2.h`）与 Python 3.10+ 标准库（`tools/report_viewer/`）。

---

## 二、 全局里程碑与任务依赖图（DAG）

```mermaid
flowchart TD
    T0_1["T0.1 CMake + vcpkg 三平台骨架 (A+B)"]
    T0_2["T0.2 冻结领域契约头文件 & 引擎接口 (A+B)"]
    T0_3["T0.3 数据集/轨迹/Manifest Schema 与脚本 (B)"]
    T0_4["T0.4 同构互斥 200 调参题与独立回归样例标注 (B)"]
    T0_5["T0.5 同构互斥 500 盲测集标注与隔离 (B)"]
    T0_6["T0.6 三集合跨集同构去重 & SHA256SUMS 冻结门禁 (B)"]

    T1_1["T1.1 Coord/BoardState 与 chinese-ogs PSK (A)"]
    T1_2["T1.2 三类 HistoryOrigin 原盘重放与 Zobrist (A)"]
    T1_3["T1.3 零拷贝 SgfCodec (含 SQ/LB/TR/MA) (A)"]

    T2_1["T2.1 拓扑识别、kAuto 极性与联合校验 (A)"]
    T2_2["T2.2 原盘 Benson & 保原串判死 & 急所扫描 (A)"]
    T2_3["T2.3 四步自检劫材模板库 & 先手测试单官 (A)"]
    T2_4["T2.4 自适应铁壁框、三项不变量 & 逐盘贴目 (A)"]

    T3_1["T3.1 三平台 v1.18.2 二进制构建/核验 & b18 冻结 (B)"]
    T3_2["T3.2 KataGo v1.18.2 协议序列化 & simdjson 解析 (B)"]
    T3_3["T3.3 Process v2 / Job Object / 状态机 / 看门狗 (B)"]
    T3_4["T3.4 macOS 冒烟 -> Windows/Linux 实机集成验收 (B)"]

    T4_1["T4.1 QueryBudgetTracker、全局 U 与优先级队列 (A)"]
    T4_2["T4.2 三态探针调度、原盘复验免门禁 & 访问补查 (A)"]
    T4_3["T4.3 Tier-2 有界子树验证 & 严格证明短路 (A)"]
    T4_4["T4.4 共享 CheckSekiStructure 双活校验 & 判定矩阵 (A)"]
    T4_5["T4.5 LexicographicRanker(S1-S9)、TreeDistiller & Sink (A)"]

    T5_1["T5.1 JSONL 评测批处理 CLI & RunManifest 校验 (B)"]
    T5_2["T5.2 WP-4/WP-5 两项专项对照 (A+B)"]
    T5_3["T5.3 200 题调参阈值标定与 Manifest 第二步冻结 (B+A)"]
    T5_4["T5.4 500 题冻结盲测 & L2/L3 Windows/Linux 门禁 (B+A)"]
    T5_5["T5.5 Windows Release 打包 & 无开发工具链目标机验收 (B)"]

    T7_1["T7.1 双平台 7x24h & 50,000 题双重门禁 Soak 压测 (B+A)"]

    T6_1["T6.1 WP-6a 单题/批量、SGF三轴导入 & 原子续跑 (B)"]
    T6_2["T6.2 WP-6a ISolveProgressSink 看板 & ROI 解答卡 (B)"]
    T6_3["T6.3 WP-6a 标注 SGF、summary.csv & 产物恢复完整性 (B)"]
    T6_4["T6.4 WP-6b 离线单文件交互战报 report.html (独立)"]

    T8_1["T8.1 求解证据与原盘重放 (A)"]
    T8_2["T8.2 数据与评测可信性 (B)"]
    T8_3["T8.3 构建、进程与部署复验 (B+A)"]
    T8_4["T8.4 覆盖率与路线裁决 (A+B)"]

    T0_2 --> T8_1
    T0_3 --> T8_2
    T0_1 --> T8_3
    T8_1 --> T8_4
    T8_2 --> T8_4
    T8_4 --> T0_4
    T8_4 --> T0_5
    T8_3 --> T5_2
    T0_1 --> T0_2
    T0_2 --> T0_3
    T0_3 --> T0_4
    T0_3 --> T0_5
    T0_4 --> T0_6
    T0_5 --> T0_6
    T0_2 --> T1_1
    T1_1 --> T1_2
    T1_1 --> T1_3
    T1_1 --> T2_1
    T1_2 --> T2_1
    T2_1 --> T2_2
    T0_6 --> T2_3
    T1_2 --> T2_3
    T2_2 --> T2_4
    T2_3 --> T2_4
    T0_3 --> T3_1
    T0_2 --> T3_2
    T1_2 --> T3_2
    T3_1 --> T3_3
    T3_2 --> T3_3
    T3_3 --> T3_4
    T2_2 --> T4_1
    T2_4 --> T4_1
    T3_2 --> T4_1
    T4_1 --> T4_2
    T3_3 --> T4_2
    T4_2 --> T4_3
    T4_3 --> T4_4
    T1_3 --> T4_5
    T4_4 --> T4_5
    T0_3 --> T5_1
    T4_5 --> T5_1
    T0_6 --> T5_2
    T3_4 --> T5_2
    T5_1 --> T5_2
    T0_6 --> T5_3
    T5_2 --> T5_3
    T0_6 --> T5_4
    T5_3 --> T5_4
    T5_4 --> T5_5
    T5_4 --> T7_1
    T5_5 --> T7_1
    T5_4 --> T6_1
    T6_1 --> T6_2
    T6_1 --> T6_3
    T6_3 --> T6_4
```

---

## 三、 子任务详单与可执行验收标准

### v1.16 优先整改（从现有实现分支复验，独立于历史开发顺序）

#### `T8.1`：求解证据、预算与原盘重放
* **负责角色**：角色 A，角色 B 独立核对轨迹
* **前置依赖**：`T0.2`
* **验收**：在已有实现上运行 `cmake --build --preset macos-release` 与 `ctest --preset macos-release -R "Subtree|Tier2|Matrix|Seki|Probe|ProgressSink|Framer|PolarityAndTarget" --no-tests=error --output-on-failure`。附候选轨迹和冷/热缓存对照。无结果、禁用、缺 PV、低访问、宽深截断不得误定性，单条达标反证不得报最坏值。复测历史冲突、劫见证后续前缀、双活 PSK、双色目标、补查错误/equal/停用、选着前取消与超时迟回。
* **补齐项**：统一原盘与探针掩码的来源标识，保留失败时已消耗查询、未查原因、深度及定型点的实际值。逐阶段记录 CPU、缓存命中、排队和访问，按同输入对照再决定 F1/PSK 缓存、调度与模块拆分。未证明的外部劫材依赖保留未决。

#### `T8.2`：冻结输入、规则迁移与评分回归
* **负责角色**：角色 B，角色 A 复核规则与反例
* **前置依赖**：`T0.3`
* **验收**：`python3 -B -m unittest discover -s bench/scripts/tests`、`python3 bench/scripts/check_isomorphism_disjoint.py --selftest` 和 `python3 bench/scripts/score_benchmark.py --selftest-gates`。附篡改预算、清单、引擎阶段、顺序、重复样本、非法历史、终局与 pass 的正反例。合成数据只验工具。记录输出目录及校验摘要。
* **题源预检**：独立登记可用范围、规则、位置、方向、已见题和平移近重复。源规则不明或不同须按目标规则双审。冻结前验证目标整串和历史，先手与目差组补齐标签。计数只做资格调查，禁止据求解结果挑选盲题。

#### `T8.3`：Windows、Linux 构建与进程寿命复验
* **负责角色**：角色 B 负责平台与引擎，角色 A 负责 SDK 栈与测试
* **前置依赖**：`T0.1`
* **验收**：在原生文件系统分别运行 `cmake --preset windows-debug`、`cmake --build --preset windows-debug`、`ctest --preset windows-debug --output-on-failure --no-tests=error`，替换为 windows-release、linux-debug、linux-release 重复。按测试名列出跳过项及补测条件。禁止关闭 /WX 或提高默认栈来掩盖问题。留实际编译器、依赖图、默认栈峰值、中文空格路径、Job 加入前后及 POSIX 宿主异常退出、卡死引擎与资源回收记录。核验编译器与 manifest 来源并补 CI 和安装规则。
* **边界**：各预设运行前须将 `VCPKG_ROOT` 指向实际 vcpkg 根目录。T8.3 验收工程能力。生产延迟、预热和取消样本分别由 T3.4、T5.4 提供，Release 包纯净机验证仍属 T5.5。禁止用本机 Metal 或模拟数据替代。

#### `T8.4`：构框可行性与路线裁决
* **负责角色**：角色 A 独立验证封闭和原盘重放，角色 B 独立核对容量与位置，项目负责人决定路线
* **前置依赖**：`T8.1`, `T8.2`
* **停点**：先锁两方输入、程序、配置和各自结论，再按同主键对读。A24 rev2 的真实完整 SAFE 关闭，B54 r1 仅预检。正式运行须分别授权。不得改变封存包、追加预算或将未排除计为成功。
* **裁决材料**：已见八题按原盘、目标、规则、模型和预算逐题与旧基线对比，列出逃逸、面积、容量、历史、有效推荐、原盘重放和耗时。提出的最低原型条件为至少一个同键同时具备封闭与可放置见证，至少一道原先拒框题给出可重放的正确推荐，已验正负对照无退化。该条件只支持继续原型，不能签收生产。
* **放行条件**：有证据支持正式题源配额与独立回归正例来源，且负责人确认适用范围、验收分母与实现路线，才可启动 T0.4/T0.5 正式抽样。证据不足时暂停，提交严格封闭范围与新探针表示两案的差异、反例和预算。若变更表示或目标，先修订契约及测试，禁止沿用旧成绩。

### 阶段 M0：工程骨架与领域契约冻结（阶段 P1）

#### `T0.1`：建立 CMake + vcpkg 跨平台工程骨架与静态/编译选项基线
* **负责角色**：角色 A + 角色 B 协同 | **推进阶段**：P1（macOS 起步，同步固化 Windows/Linux 配置）
* **前置依赖**：无
* **涉及文件**：
  * `tests/toolchain_smoke_test.cpp`（工具链、依赖与 SHA-256 已知向量）
  * `CMakeLists.txt`、`CMakePresets.json`、`vcpkg.json`、`third_party/picosha2.h`
  * `.gitignore`（忽略 `build/`、`out/`、`*.bin.gz`、`.DS_Store`）
* **实现边界**：
  * CMake $\ge 3.25$ + Ninja + C++20；强制校验 `<stop_token>` 与 `std::jthread` 可用性；
  * Windows MSVC $\ge 19.34$ 强制附加 `/utf-8 /Zc:__cplusplus /permissive- /W4 /WX` 与 `NOMINMAX`/`WIN32_LEAN_AND_MEAN`；GCC/Clang 附加 `-Wall -Wextra -Werror`；
  * `vcpkg.json` 锁定 `boost-asio`、`boost-process`、`simdjson`、`nlohmann-json`、`tl-expected`、`cli11`、`spdlog`、`gtest`。
* **可执行验收标准**：
  ```bash
  cmake --preset macos-debug && cmake --build --preset macos-debug
  # Windows CI / 本地校验：
  # cmake --preset windows-release && cmake --build --preset windows-release
  # Linux CI / 本地校验：
  # cmake --preset linux-release && cmake --build --preset linux-release
  ctest --preset macos-debug --output-on-failure
  ```
  * 判据：零警告零错误通过编译，工具链冒烟用例实际运行通过。

#### `T0.2`：冻结 `namespace tsumego::v1` 核心头文件与 C++20 Concept 契约
* **负责角色**：角色 A + 角色 B 协同 | **推进阶段**：P1
* **前置依赖**：`T0.1`
* **涉及文件**：
  * `tests/domain_isolation_check.cpp`（领域头独立翻译单元）
  * `include/tsumego/v1/types.hpp`（`Expected`、`Color`、`Coord`、`MoveOrPass`、`ColoredMove`、`BitMask361`、`BoardState`、`ErrorDetail`）
  * `include/tsumego/v1/problem_report.hpp`（`ProblemPolarity`、`QueryObjectiveMode`、`ToStatusBit`、`kValidDefinedStatusMask`、`StopReason` 含裁决优先级注释、`FramingError`、`TsumegoProblem`、`MoveEvalSummary`、`SolveReport`、`SolveStage`、`SolveProgressEvent`、`ISolveProgressSink`、`TsumegoSolverBackend`）
  * `include/tsumego/v1/engine_client.hpp`（`KataGoOverrideSettings`、`KataGoQuery`、`MoveEvalInfo`、`KataGoResult`、`EngineErrorCode`、`EngineError`、`IKataGoClient`）
  * `include/tsumego/v1/solver_config.hpp`（`SolverConfig` 只读参数承载结构体）
  * `tests/contract_concepts_test.cpp`
* **实现边界**：严格对照设计说明书 [F4 C++20 接口契约](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#solver-contract)，保证 `SolveReport` 不泄露任何 KataGo DTO，且 `TsumegoSolverBackend` 同时约束两参及三参 `async_solve`；在 `problem_report.hpp` 中显式固化 `ISolveProgressSink` 生命周期契约（调用方负责在含 `Cancelling`/`Draining` 在内的整个 `async_solve` 协程期间保持 `*sink` 存活；当 `sink != nullptr` 时，无论正常完成还是取消排空结束，均在 `co_return SolveReport` 前**恰好同步回调 1 次**终态 `SolveStage::kCompleted` 事件，返回后保证零回调；事件须在同步 `on_progress` 回调内完成按值复制后再交给显示线程）。
  * 追加验收：检查此翻译单元的实际 include 依赖（Ninja 依赖记录或编译器包含树），传递依赖中不得出现 `engine_client.hpp`。M0 模拟测试须在协程恢复时取样、排空后复查，能识别故意延迟终态的反例，并逐字段比较预算、候选、轨迹和 SGF；生产求解器在 T4.5 重验。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "ContractConceptsTest" --output-on-failure
  ```
  * 判据：`static_assert(TsumegoSolverBackend<MockSolver>)`、`static_assert(std::is_copy_constructible_v<SolveProgressEvent>)`、`ToStatusBit`/`kValidDefinedStatusMask` 编译期 `constexpr` 断言、`MoveOrPass` 规范序（`(0,0) < ... < (18,18) < pass(361)`），以及 `MockSolver` 正常完成/取消排空时 `kCompleted` 恰好回调 1 次且 `co_await` 返回后零回调全部通过。

---

### 阶段 WP-0：双拆分基准题库与评测基础设施（角色 B，与 WP-1/WP-2 并行）

#### `T0.3`：定义 `engine_manifest.json`、`TrajectoryRecord` JSON Schema 与同构去重/评测脚本
* **负责角色**：角色 B | **推进阶段**：P1
* **前置依赖**：`T0.2`
* **涉及文件**：
  * `bench/scripts/validate_dataset.py`、`bench/scripts/tests/test_trace_contract.py`（Schema 与轨迹读回夹具）
  * `bench/schemas/engine_manifest.schema.json`
  * `bench/schemas/trajectory_record.schema.json`
  * `bench/schemas/problem_jsonl.schema.json`
  * `bench/scripts/check_isomorphism_disjoint.py`（8 阶 D4 旋转翻转 + 黑白互换规范化查重）
  * `bench/scripts/run_eval_batch.py`（跨平台二进制文件流驱动器：通过 `subprocess` 直接读写 `tsumego-eval` 的 `stdin`/`stdout` 并写 `summary.jsonl`/`traces.jsonl`，兼容 Windows PowerShell 与 Linux Bash，零 `<` 重定向依赖）
  * `bench/scripts/score_benchmark.py`（L2 + L3 双门禁评分器：全量通过率、已定性精确率、未决率、单候选证据分布、`all_candidates_evaluated` 占比、`root_optimality_confirmed` 占比、根终局数、已证理论最高档数、分段位统计，以及 L3 P50/P95、取消派发/停止确认延迟校核；同时支持 `--enforce-l2-gates`、`--enforce-l3-gates` 与 `--selftest-gates`）
* **实现边界**：强校验单候选缺失字段留 `null`+原因而不填 `0`；严格检测 D4/黑白反转同构交集（集内与跨集出现任意同构题即报错退出非零）；`score_benchmark.py` 任一开启的门禁不达标必须返回非 0 退出码。
  * 按[交换格式](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#exchange-format)登记字段来源。校验 JSONL 显式字段的存在性，再合并默认预算；用默认 64 配置验证省略时为 64、显式 32 时为 32、仅改一项时保留其余默认值。校验 manifest 的 `max_roi_area`、`komi_alpha`、`ko_swing_alpha`、`sente_dame_enabled` 与实际配置映射。
  * 用一条含历史子查询、区外未查着和双探针目差的样例做序列化/读回，核对 `effective_budget`、`budget_stats`、`entered_move_selection`、两个身份哈希、目标区/串、未查原因及查询参考态。删掉必填原因、互换历史或伪造实际用量时，Schema 或语义断言应报错。T5.1 再用真实导出路径对同一契约验收。
* **可执行验收标准**：
  ```bash
  python3 -m unittest discover -s bench/scripts/tests -p "test_*.py"
  python3 bench/scripts/check_isomorphism_disjoint.py --selftest
  python3 bench/scripts/score_benchmark.py --selftest-gates
  ```
  * 判据：同构故意碰撞样本返回非 0 退出码；`--selftest-gates` 验证“L2 达标但 L3 延迟超限”明确返回非 0 退出码。

#### `T0.4`：建设并隔离 200 题调参集（含高难手筋召回子集）
* **负责角色**：角色 B（角色 A 抽样复核棋理标签） | **推进阶段**：P1
* **前置依赖**：`T0.3`, `T8.4`
* **涉及文件**：
  * `bench/datasets/tune_200.jsonl`、`bench/datasets/tune_200_catalog.json`（每题来源、可使用范围、段位、分类理由、`accepted_first_moves`、守方 `LifeStatus`、关键应手、先手/目差标签）
  * `bench/datasets/wp4_standalone_cases.jsonl`（独立的 WP-2/WP-4 回归集；预先标注角、边、中腹合计恰好 200 道支持范围内的构框正例，另含反例及 WP-4 专项样例。每条给出用途与期望结果）
* **抽样**：调参集按登记分层独立抽取，不按构框通过与否留题。独立回归正例另列，不混入调参或盲测。
* **实现边界**：仅题源明确新起者标 `kSetupPosition`，严禁篡改 `kKoOnlyWithoutHistory` 为 `kSetupPosition`；争议题须记录两人独立解读裁决；仅含“劫活”的条目须交人工细分守方利弊后入库；仅校验本任务交付文件集内同构无重复（不读取 `T0.5` 文件，确保与 `T0.5` 真并行）。
* **可执行验收标准**：
  ```bash
  python3 bench/scripts/validate_dataset.py --input bench/datasets/tune_200.jsonl --expected-count 200 --schema bench/schemas/problem_jsonl.schema.json --check-intra-dedup
  python3 bench/scripts/validate_dataset.py --input bench/datasets/wp4_standalone_cases.jsonl --schema bench/schemas/problem_jsonl.schema.json --check-intra-dedup --expected-framing-positive-count 200
  ```
  * 判据：调参集总数精确为 200、无 `kUnknown` 答案、含明确高难手筋低先验子集，且两个交付文件集内 D4+黑白互换同构重复为 0；回归集中标注为构框正例的题恰有 200 道，包含角、边、中腹，冻结后按原 ID 验收。

#### `T0.5`：建设并隔离 500 题盲测集（380 核心 + 120 扩展，与 `T0.4` 并行建设）
* **负责角色**：角色 B（角色 A 仅核验标注规则合法性，不参与针对具体题型的调参） | **推进阶段**：P1
* **前置依赖**：`T0.3`, `T8.4`
* **涉及文件**：
  * `bench/datasets/blind_500.jsonl`、`bench/datasets/blind_500_catalog.json`
* **抽样**：独立于构框结果和旧诊断集。只按预登记题源与分层抽取，保留构框失败、预算耗尽、未决的原始 ID 与分母。不得开盲后补位。
* **实现边界**：380 核心集严格划分“基础死活与杀棋 200 题（活杀各半，含倒脱靴）+ 劫争双活 100 题 + 先手目数优选 80 题”，120 扩展为高段盲点手筋；记录各段位实际题数；本任务仅做本集 Schema 与集内去重（不依赖 `T0.4` 产出，跨三集全局去重与 `SHA256SUMS` 冻结由下游汇聚门禁 `T0.6` 执行）。
  * 冻结盲测输入时写明 380 核心题 `budget.total_query_budget=32`、120 高段扩展题 `budget.total_query_budget=64`。输入只含解题所需字段；评分标签及可接受首手只进 catalog。T5.4 禁止按答案或运行结果改变预算档位。
* **可执行验收标准**：
  ```bash
  python3 bench/scripts/validate_dataset.py --input bench/datasets/blind_500.jsonl --expected-count 500 --catalog bench/datasets/blind_500_catalog.json --schema bench/schemas/problem_jsonl.schema.json --check-intra-dedup --check-split 200,100,80,120
  ```
  * 判据：分组数量与 200/100/80/120 完全吻合，且集内 D4+黑白互换同构重复为 0。

#### `T0.6`：三集合跨集同构去重与输入、评分 catalog 哈希冻结门禁
* **负责角色**：角色 B | **推进阶段**：P1
* **前置依赖**：`T0.4`, `T0.5`
* **涉及文件**：
  * `bench/datasets/SHA256SUMS`、`bench/reports/dataset_disjoint_audit.json`
* **实现边界**：待 `T0.4` 与 `T0.5` 均完成后，统一校验 `tune_200.jsonl`、`blind_500.jsonl` 与 `wp4_standalone_cases.jsonl` 三者两两之间的 8 阶 D4 + 黑白互换同构交集严格为 `0`，并通过后再写入冻结哈希清单 `SHA256SUMS`；任一同构碰撞即拦截冻结并返回非 0。
  * 先人工核对平移、同布局异目标、已见样本和规则迁移记录。未决冲突不得冻结。两个 catalog 均须按题号匹配各自输入，根终局登记 `root_status` 和空首手列表，pass 独立登记。
  * 审计记录绑定 `dataset_version` 和全部输入/评分 catalog 的 SHA-256；只向调参与开发流程提供相应子集。盲测评分时重新核验这份清单。
* **可执行验收标准**：
  ```bash
  python3 bench/scripts/check_isomorphism_disjoint.py --tune bench/datasets/tune_200.jsonl --blind bench/datasets/blind_500.jsonl --extra bench/datasets/wp4_standalone_cases.jsonl --tune-catalog bench/datasets/tune_200_catalog.json --blind-catalog bench/datasets/blind_500_catalog.json --report bench/reports/dataset_disjoint_audit.json || exit 1
  # macOS P1；仅在上一条跨集检查成功后写冻结清单
  (cd bench/datasets && shasum -a 256 tune_200.jsonl tune_200_catalog.json blind_500.jsonl blind_500_catalog.json wp4_standalone_cases.jsonl > SHA256SUMS && shasum -a 256 -c SHA256SUMS) || exit 1
  ```
  * 判据：三份数据集 D4+黑白互换同构跨集交集严格为 0，且 `SHA256SUMS` 自校验 100% 通过。

---

### 阶段 WP-1：基础棋盘状态机、`chinese-ogs` PSK 与 SGF 组件（角色 A）

#### `T1.1`：实现 19×19 盘面状态机、`BitMask361` 气数引擎与 `chinese-ogs` 基本合法着
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T0.2`
* **涉及文件**：
  * `src/common/board_state.hpp`、`src/common/board_state.cpp`
  * `src/common/zobrist.hpp`、`src/common/zobrist.cpp`
  * `tests/common/board_state_test.cpp`
* **实现边界**：19 路（非 19 路直接报错）、禁自杀（`multiStoneSuicideLegal = false`）、合法 `"pass"`、提子、直接打劫禁着点与精确 `<bit>` 位运算。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "BoardStateTest" --output-on-failure
  ```
  * 判据：提花/金鸡独立/多子禁自杀/盘边角边界、`legal_moves()` 与 `MoveOrPass` 规范序 100% 通过。

#### `T1.2`：实现 `BoardHistory`、`chinese-ogs` 位置全局同形禁着（PSK）及三类 `HistoryOrigin`
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T1.1`
* **涉及文件**：
  * `src/common/board_history.hpp`、`src/common/board_history.cpp`
  * `tests/common/history_origin_test.cpp`
* **实现边界**：
  * 遵循 KataGo `chinese-ogs` 语义：`KO_POSITIONAL`（检查历史出现过的棋盘位置集合，含空着/`pass` 规则细节，参考 KataGo `boardhistory.cpp`）；TT 键包含盘面 + 行棋方 + 简单劫禁点 + PSK 位置集合哈希；
  * 实现 `kSetupPosition`（`kFreshSetup`）、`kGameHistory`（在 `history_base_board` 重放 `ColoredMove pre_moves` 核验 `initial_board` / `to_play` / 禁着状态，不一致返回 `kInvalidHistory`）、`kKoOnlyWithoutHistory`（默认返 `kIncompleteHistory` + `kIncompleteKoOnly`）。
  * 棋盘状态机更新纯布局 `position_hash` 并同步修订 `types.hpp` 旧注释；历史判重使用布局键，TT 单独结合行棋方、劫点、历史与搜索上下文。测同布局换行棋方（布局键相同、TT 键不同）、相同盘面异历史，以及普通重复落子与合法 pass。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "HistoryOriginTest" --output-on-failure
  ```
  * 判据：同终局盘面+不同 `pre_moves` 成对用例能精准区分 PSK 禁着与 Zobrist TT 键；错误 `pre_moves` 返回 `kInvalidHistory`；仅劫点缺历史返回 `kIncompleteHistory` + `kIncompleteKoOnly`。

#### `T1.3`：实现零拷贝 `SgfCodec`（FF[4] 解析/导出，一步预留 `SQ/LB/TR/MA`）
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T1.1`
* **涉及文件**：
  * `src/common/sgf_codec.hpp`、`src/common/sgf_codec.cpp`
  * `tests/common/sgf_codec_test.cpp`
* **实现边界**：
  * 支持 `SZ[19]`（非 19 路保留尺寸供 F1 拒收返回 `kInvalidProblemConfig`）、`AB/AW/PL/B/W/C`、多变化树及**预留 `SQ/LB/TR/MA` 图形标记属性读写**；
  * 实现双字母坐标（`aa..ss`）与 GTP 人类坐标（`A19..T1`，跳过 `I`）双向无损互转，支持 `tt`/空串 `pass` 解析为 `MoveOrPass{361}`。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "SgfCodecTest" --output-on-failure
  ```
  * 判据：覆盖非 19 路检测、转义字符 `\]`、分叉变化导出、坐标往返及 `SQ/LB/TR/MA` 序列化验证。

---

### 阶段 WP-2：拓扑分析、原盘证明与边界可验证死活框（角色 A）

#### `T2.1`：实现连通块拓扑、目标识别（含联合校验）、`kAuto` 极性解析与生存语义追踪
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T1.1`, `T1.2`
* **涉及文件**：
  * `src/topology/topology_analyzer.hpp`、`src/topology/topology_analyzer.cpp`
  * `tests/topology/polarity_and_target_test.cpp`
* **实现边界**：
  * `target_coord` 指向空点，或 `target_coord` 与 `target_zone` 同传但所在棋串不相交 → 返回 `StopReason::kInvalidProblemConfig` + `ErrorDetail`；
  * `kAuto` 遇双目标对杀或目标不明时返回 `kAmbiguousGoal`（严禁臆测）；
  * `kKeepOriginalChain` 严格追踪原棋串身份（提尽后倒扑落回原坐标算新串）；`kLiveInZone` 记录见证区域坐标集合（不把无关既存活块算作见证）。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "PolarityAndTargetTest" --output-on-failure
  ```
  * 判据：覆盖双目标歧义、空点目标/互斥目标报错、同块 `kLive`/`kKill` 解析及倒扑新串识别。

#### `T2.2`：实现原盘规则证明算子（Benson 净活、`kKeepOriginalChain` 静态判死、根盘终局）与 `FocusMoveScanner`
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T2.1`
* **涉及文件**：
  * `src/topology/benson.hpp`、`src/topology/benson.cpp`
  * `src/topology/focus_scanner.hpp`、`src/topology/focus_scanner.cpp`
  * `tests/topology/original_board_proof_test.cpp`
* **实现边界**：
  * **仅在未加框原盘（或原盘合法落子 `m` 后的未加框子盘）运行**：Benson 仅对受攻目标或区内关联见证块授予 `kRuleProven`；
  * 静态 `ProvenDead`（`kRuleProven`）**仅对 `kKeepOriginalChain` 且原串全部被提空**启用；`kLiveInZone` **绝对禁用**静态 `ProvenDead`；
  * 根盘已终局返回 `kRuleTerminated` + `best_moves=[]` + `goal_proving_move=nullopt`（严禁伪造 `pass`）。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "OriginalBoardProofTest" --output-on-failure
  ```
  * 判据：必须通过 L1 [原盘规则证明与反例](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#original-proofs) 全部反例（含“区内 1 空点紧邻区外两眼活棋”、“原有无关活块不作证”、“根盘两眼已活直接 `kRuleTerminated`”）。

#### `T2.3`：实现四步自检三态劫材模板库（`KoThreatInjector`）与可选中性先手单官模块
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T1.2`、`T0.6`（独立回归集仅在整组验收时需要；固定小样可先开发）
* **涉及文件**：
  * `src/framing/ko_threat_bank.hpp`、`src/framing/ko_threat_bank.cpp`
  * `src/framing/sente_dame.hpp`、`src/framing/sente_dame.cpp`
  * `tests/framing/ko_threat_bank_test.cpp`
* **实现边界**：
  * 模板显式登记 owner、发起点、忽略兑现点、应答方及应答点、参考定型点数、黑白对称变体；
  * **四步可验证 + 静态白名单反抢占枚举**：对最终黑白 `allowMoves` 重放四步，并在尚未发起态枚举对方模板内可抢占点，破坏使用次数、方向或 $\text{ActualThreatSwing} > 2 \times S_{\text{ROI}}$ 下界者返回 `kKoBankInfeasible`；
  * 先手单官未启用不占位，启用时必须同时加入 `allow_moves_black` 与 `allow_moves_white` 且外围差值贡献为 `0`。
  * 提供可重放布局和逐探针占点清单，按发起方数子比较应答定型与忽略兑现的净差。覆盖 `ActualThreatSwing` 恰等于下界（失败）、严格大于下界（可通过本项）、循环、依赖区外和互相干扰；记录分支及不可计价原因。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "KoThreatBankTest" --output-on-failure
  ```
  * 判据：在 T0.6 冻结的 `wp4_standalone_cases.jsonl` 上，200 道支持范围正例逐题通过模板构建和四步自检；另测黑白互换对称性及故意注入抢占点后返回 `kKoBankInfeasible`。

#### `T2.4`：实现动态 ROI 计算、自适应铁壁死活框、三项构框不变量与逐探针贴目配平（`TsumegoFramer`）
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T2.2`, `T2.3`
* **涉及文件**：
  * `src/framing/tsumego_framer.hpp`、`src/framing/tsumego_framer.cpp`
  * `tests/framing/tsumego_framer_test.cpp`
* **实现边界**：
  * 动态边界外扩（封闭 2 路 / 半开放 3–4 路），逐方向核对逃跑/征子连接不跨界，跨界或大 ROI 分别返 `kOpenLadderEscapeRisk` / `kRoiTooLarge`；
  * 构框三项自检不变量（铁壁 Benson 100% 净活、原题活跃块气数拓扑不变、**每个探针盘重放 `ColoredMove pre_moves`**，冲突保 `kVerifiedHistory` 并返 `kHistoryFrameConflict`）；
  * 逐探针 $\mathcal{B}_{\text{strict}} / \mathcal{B}_{\text{lenient}} / \mathcal{B}_{\text{equal}}$ 独立配平贴目（0.5 步长、钳制 $[-400, +400]$，保留原始/取整/钳制值，贴目被钳制改变基线时停用探针定性）；
  * `allowMoves` 必含 `ROI ∪ 该方模板点 ∪ (先手单官) ∪ {"pass"}`，全局固定 `allow_until_depth = 1000000000`。
  * 构框配置加载器承接 manifest 的 `max_roi_area` 与 `komi_alpha`，区分劫材摆动系数和单官开关；用 F2 数例验证换色后白贴 1.5/−1.5，用无劫控制题验证换模板后结论稳定。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "TsumegoFramerTest" --output-on-failure
  ```
  * 判据：覆盖全部 5 类 `FramingError`、`history_base_board + pre_moves` 与墙重合反例、一对黑白互换劫材贴目严格反号、同一冻结回归集的 200 道构框正例逐题通过三项不变量，附加反例分别验证预标注错误，不得事后移出失败正例。

---

### 阶段 WP-3：KataGo `v1.18.2` 跨平台异步适配器（角色 B，阶段 P1 macOS 首跑 -> 阶段 P2 Windows/Linux GPU 核验）

#### `T3.1`：构建并冻结三平台 KataGo `v1.18.2` 二进制与 `kata1-b18c384nbt` Manifest 第一步
* **负责角色**：角色 B | **推进阶段**：P1（先完成 macOS Apple Silicon）→ P2（Windows x64 & Linux x64）
* **前置依赖**：`T0.3`（平台清单使用已定义的 Schema）
* **涉及文件**：
  * `scripts/setup_katago_macos.sh`、`scripts/setup_katago_windows.ps1`、`scripts/setup_katago_linux.sh`
  * `bench/manifests/engine_manifest.macos.json`、`bench/manifests/engine_manifest.windows.json`、`bench/manifests/engine_manifest.linux.json`
  * `src/engine/manifest_loader.hpp`、`src/engine/manifest_loader.cpp`（用 `picosha2` 校验 `.bin.gz` 与 KataGo 二进制 SHA-256）
* **实现边界**：
  * 严禁将 `v1.18.1` TensorRT 预编译包登记成 `v1.18.2`；Windows CUDA+cuDNN 可直接使用官方 `v1.18.2` 预编译包，TensorRT 须从 `v1.18.2` tag 源码构建；
  * 各平台独立 manifest 记录实际提交/来源、后端、运行时 DLL 版本与二进制/权重 SHA-256。
  * 启动时验证最终加载的分析配置文件 SHA-256 和实际覆盖项，锁定 `reportAnalysisWinratesAs=BLACK` 与完整历史设置；拒绝视角冲突或 `ignorePreRootHistory=true`。
* **可执行验收标准**：
  ```bash
  # 阶段 P1 (macOS):
  ./scripts/setup_katago_macos.sh --verify-only
  ctest --preset macos-debug -R "ManifestLoaderTest" --output-on-failure
  # 阶段 P2 (Windows PowerShell):
  # .\scripts\setup_katago_windows.ps1 -VerifyOnly
  ```
  * 判据：权重与引擎二进制 SHA-256 校验通过；版本不符或哈希篡改时启动拒跑并报 `EngineErrorCode::kProtocolError`。

#### `T3.2`：实现 `v1.18.2` 协议序列化、`simdjson` 复用解析与防守方视角归一化
* **负责角色**：角色 B | **推进阶段**：P1
* **前置依赖**：`T0.2`, `T1.2`
* **涉及文件**：
  * `src/engine/protocol_codec.hpp`、`src/engine/protocol_codec.cpp`
  * `tests/engine/protocol_codec_test.cpp`
* **实现边界**：
  * 序列化 `KataGoQuery` 为 KataGo JSON（**严禁输出 `focusMoves`**，`moves` 输出带颜色二元组 `["B","Q4"]`，`allowMoves` 最多黑白两条含 `"pass"`，`komi` 区间 `[-400, 400]`，`rules: "chinese-ogs"`）；
  * `simdjson::ondemand::parser` 复用解析：`rootInfo.visits` 映射 `root_visits`、顶层 `ownership` 映射 `root_ownership_defender`（可缺失）、识别 `noResults=true` 与 单数 `warning` 与 `field="rules"` 替换告警；
  * 依据 `defender_color` 将 `BLACK` 视角胜率/目差/归属度张量正确翻转至**防守方视角**（`kWhite` 时取 `1 - wr`、`-lead`、`-ownership[i]`）。
  * 按 v1.18.2 实现测试 `allowMoves.untilDepth` 的 1、1,000,000,000 及越界输入。固定黑/白守方、已知方向的响应检验归一化。客户端负责派发优先序，引擎 `priority` 沿用默认值。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "ProtocolCodecTest" --output-on-failure
  ```
  * 判据：覆盖黑白守方视角翻转、补查回包空 `moveInfos` + 顶层 `root_visits`/`root_ownership_defender` 绑定、`noResults=true`、rules 替换 warning 拦截、CRLF 换行响应解析。

#### `T3.3`：实现 `Boost.Process v2` + `Asio` 异步守护池、Windows Job Object 托管、两阶段取消与看门狗
* **负责角色**：角色 B | **推进阶段**：P1 + P2（含 Windows 专项）
* **前置依赖**：`T3.1`, `T3.2`
* **涉及文件**：
  * `src/engine/katago_client.hpp`、`src/engine/katago_client.cpp`
  * `src/engine/win_job_guard.hpp`、`src/engine/win_job_guard.cpp`（Windows `#ifdef _WIN32` Job Object `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` + `CREATE_NO_WINDOW`）
  * `tests/engine/katago_client_mock_test.cpp`
* **实现边界**：
  * 单线程 strand 串行管理请求表 + FIFO 写队列；请求 ID 混入进程代次隔离重启旧包；
  * 实现 `Running -> Cancelling -> Draining -> Closed` 状态机，`terminate` 命令回显仅记录收悉，必须等原 `(id, turnNumber)` `isDuringSearch=false`（含 `noResults=true`）才完成并仅完成一次；
  * 双阶段延迟埋点（派发 `< 5ms`、停算确认 P95 `< 50ms`），故障重启不计入正常停算样本；支持 TRT 启动前 engine cache 预热。
  * 控制与分析请求使用不冲突的 ID；注入规则替换 `warning` 后跟高 visits 终包，验证排空、丢弃受污染估计且每请求只完成一次。有 ID 错误绑定原请求；无法归属的无 ID 错误结清故障代次的在途请求，不能归给任意一题。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "KataGoClientMockTest" --output-on-failure
  ```
  * 判据：模拟命令回显早于终包、子进程崩溃重启后旧包迟到、并发 1000 取消与队列背压，零协程挂死与 UAF；Windows 上验证强制终止主进程后无 `katago.exe` 残留。

#### `T3.4`：真实 KataGo `v1.18.2` + 冻结权重二进制冒烟集成测试
* **负责角色**：角色 B | **推进阶段**：P1（macOS Metal/Eigen 首测）→ P2（Windows CUDA/TRT & Linux TRT 复测）
* **前置依赖**：`T3.3`
* **涉及文件**：
  * `tests/engine/katago_live_smoke_test.cpp`
* **实现边界**：连接真实 `v1.18.2` 二进制与冻结 `b18c384nbt`，验证：双边 `allowMoves` + `"pass"` + 启用时中性单官点、`±400.0` 贴目边界、`chinese-ogs` 无 rules 替换警告、增量子查询补查 `root_visits`、以及主动取消 100 次回收。
* **可执行验收标准**：
  ```bash
  TSUMEGO_LIVE_MANIFEST=bench/manifests/engine_manifest.macos.json ctest --preset macos-debug -R "KataGoLiveSmokeTest" --output-on-failure
  # P2 Windows:
  # $env:TSUMEGO_LIVE_MANIFEST="bench/manifests/engine_manifest.windows.json"; ctest --preset windows-release -R "KataGoLiveSmokeTest"
  ```
  * 判据：全部真实协议请求均成功回包且派发/停止延迟指标落入门禁基线内。

---

### 阶段 WP-4：协程求解控制器与后处理（角色 A）

#### `T4.1`：实现 `QueryBudgetTracker`、全局合法根着 `U` 三组互斥不变量与优先级队列
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T2.2`, `T2.4`, `T3.2`
* **涉及文件**：
  * `src/solver/budget_tracker.hpp`、`src/solver/budget_tracker.cpp`
  * `tests/solver/budget_tracker_test.cpp`
* **实现边界**：
  * 入口即基于未加框原盘+历史枚举完整 `U`（含合法 `pass`），初始全记 `unchecked`；
  * 强制执行阶段额度 + `total_query_budget` 双重预占，已派发取消不退款；
  * 强制校验证明：`best_moves ∪ unresolved_moves ∪ unchecked_candidates == U` 且两两互斥，人工劫材与单官绝不入 `U`。
  * 进入根合法着枚举时置 `entered_move_selection`；初始未查着在最终账本记录 ROI 外、额度、墙钟或合法短路等实际原因。回退判断逐手与当前极性的理论最低已定性档比较。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "BudgetTrackerTest" --output-on-failure
  ```
  * 判据：覆盖预算跨阶段借调阻断（`root+refill+tier2+fallback <= total`）、L1 [候选覆盖反例](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#regression-cases)“引擎漏报 B 和 `pass` 时必须留存 `unchecked_candidates`”。

#### `T4.2`：实现三态并发探针编排、原盘独立复验免门禁与 `(候选 × 必需探针)` 补查门禁
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T4.1`, `T3.3`
* **涉及文件**：
  * `src/solver/probe_orchestrator.hpp`、`src/solver/probe_orchestrator.cpp`
  * `tests/solver/probe_gate_test.cpp`
* **实现边界**：
  * 并发投递 `strict`/`lenient`，发生翻转且预算允许则追发 `equal`；
  * 对已选中候选先做未加框原盘 1-ply F1 规则复验——通过直接授予 `kRuleProven`（**免除 visits 门禁**）；
  * 未获证明者严格检查所有必需探针 `visits >= min_candidate_visits`（优先读根 `move_infos`，不足则发单步补查读取 `KataGoResult::root_visits` 与 `root_ownership_defender`），余额不足或补查提前中断仍未达标者强制进入 `unresolved_moves`；半途遇 `EngineError` 作废引擎估计，仅保留已得 `kRuleProven` 并记录引擎错误；若有并发中止原因，按 `StopReasonPriority` 决定整题主原因。
  * 补查继承冻结的 `max_visits`（初值 800），派发一次计一个查询。轨迹按请求 ID 绑定完整带颜色路径、模板实例参考态、请求上限及实际 visits。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "ProbeGateTest" --output-on-failure
  ```
  * 判据：100% 通过 L1 [访问门禁与补查](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#refill-cases) 全部用例（1 visit 原盘证杀直通、缺第三探针/补查提前终止保持未决、中途 `kRulesOverridden` 丢弃污染估计）。

#### `T4.3`：实现 Tier-2 预算受控显式子树验证、Zobrist TT 缓存与严格证明短路取消
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T4.2`
* **涉及文件**：
  * `src/solver/subtree_verifier.hpp`、`src/solver/subtree_verifier.cpp`
  * `tests/solver/subtree_and_shortcircuit_test.cpp`
* **实现边界**：
  * 仅针对可能成首选且存在探针冲突/关键公气/抵抗待核验的候选展开（最多 `tier2_max_plies` 层），优先查 PV 首应、提目标/破眼/提劫应手；到限仍存在关键待查应手记未决；**深层规则见证绝不升级原盘根着为 `kRuleProven`**；
  * 严格落实**唯一合法短路公式** `status_goal_achieved && (!optimize_sente_and_score || tiebreak_optimization_completed)`，OR 节点单手证败不取消兄弟；AND 节点仅作用于当前分支。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "SubtreeAndShortcircuitTest" --output-on-failure
  ```
  * 判据：覆盖深度 4 截断与深度 6 读到反驳、败着先返不取消胜着、`kEngineEstimated` 绝不触发成功短路、深层规则见证上限保持 `kEngineEstimated`。

#### `T4.4`：实现共享 `CheckSekiStructure` 与多维定性判定矩阵（`StatusClassifier`）
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T4.3`
* **涉及文件**：
  * `src/solver/seki_checker.hpp`、`src/solver/seki_checker.cpp`
  * `src/solver/status_classifier.hpp`、`src/solver/status_classifier.cpp`
  * `tests/solver/seki_and_matrix_test.cpp`
* **实现边界**：
  * 公气中立仅作为初筛触发信号；触发后在**可无人工子还原至原盘并已通过 Tier-2 定型的 PV 终点**检查两眼与双方填气合法应手/倒扑，返回三值 `kNotSeki` / `kLikelySeki` / `kIndeterminate`；
  * 目标均值严格按固定见证掩码求算术平均；两基础探针同活但差值 $\ge 0.1$ 先深化再冲突则未决；区间 `[0.60, 0.65)` 且无双活见证落灰区未决；打劫须验证合法单劫交换见证（仅有首提无损益或长生/多劫均返回未决）。
  * 访问达标后先检查双探针同活的 `probe_stability_max_diff`。分别覆盖低于、恰等于和高于阈值；例 0.69/0.82 须先深化，仍冲突或预算不足为未决。记录 `seki_check_result`、触发原因及劫材应答/忽略分支；未触发时用 null 和原因。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "SekiAndMatrixTest" --output-on-failure
  ```
  * 判据：100% 通过 L1 [双活结构三项用例](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#seki-cases) 及 [综合回归用例](./docs/围棋死活题智能求解系统（第一阶段%20MVP）软件设计说明书.md#regression-cases)。

#### `T4.5`：实现 `LexicographicRanker`（完整 S1–S9 契约）、`TreeDistiller`、飞轮记录与 `KataGoFramedSolver`（含 `ISolveProgressSink`）
* **负责角色**：角色 A | **推进阶段**：P1
* **前置依赖**：`T1.3`, `T4.4`
* **涉及文件**：
  * `src/solver/ranker.hpp`、`src/solver/ranker.cpp`
  * `src/solver/tree_distiller.hpp`、`src/solver/tree_distiller.cpp`
  * `src/solver/katago_framed_solver.hpp`、`src/solver/katago_framed_solver.cpp`
  * `tests/solver/ranker_s1_s9_test.cpp`
  * `tests/solver/progress_sink_test.cpp`
* **实现边界**：
  * 严格实现 `StatusRank`（含 `kKill + kSekiOverKo`）、`goal_proving_move`、规则 1/2/3a/3b/3c、情况 A/B1/B2/C `root_optimality_confirmed` 真值表、固定坐标破平、`M` 区先验非人工点局部目差均值（保留严格/宽松单探针分到轨迹，同档目差整组缺值跳过规则）与 `StopReason` 确定性裁决优先级；
  * 按要求预留 `ISolveProgressSink*`（在各阶段切换点触发只读事件，不暴露人工子且 `sink == nullptr` 与非空两路输出完全相同 `SolveReport`）；当 `sink != nullptr` 时，正常完成或取消排空结束后在 `co_return SolveReport` 前**恰好同步回调 1 次**终态 `SolveStage::kCompleted`（事件须在同步回调内完成按值复制再交显示线程），返回后保证零进一步回调。
  * 用四组极性/偏好覆盖完整 StatusRank 与未决隔离；检查同一可比较组的 `is_suboptimal`、缺值和不可比较 PV 时整组跳键。沿用 S2b 的先返与双返用例。
  * 在 T0.3 Schema 约束下组装题目、报告和控制器诊断；模拟超时、引擎失败与并发取消，在返回报告前验证终态回调并保留次要故障信息。原盘已终局与有推荐的规则短路分别测试。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "(RankerS1S9Test|ProgressSinkTest)" --output-on-failure
  ```
  * 判据：**S1, S2a, S2b（短路+双返坐标破平）, S3, S4, S5a, S5b, S6, S7a, S7b, S8, S9 全部 12 组子场景**及回包交换顺序不变性、非法掩码、极性展示、WP-4 ROI 冲突样本全部通过；`ProgressSinkTest` 在确定性模拟时钟与固定回包下验证 `sink == nullptr` 与非空 `SolveReport` 等价、同步回调内值复制 + strand 外慢消费者（latest-wins 合并）不阻塞求解、正常完成与取消排空均**恰好派发 1 次** `kCompleted` 且 `async_solve` 返回后零回调（允许立即析构 `sink`）。

---

### 阶段 WP-5：JSONL 评测 CLI、调参标定与跨平台 500 题盲测（角色 B + 角色 A 协同）

#### `T5.1`：实现核心 JSONL 批处理评测 CLI（兼容 LF/CRLF 与 `RunManifest`）
* **负责角色**：角色 B | **推进阶段**：P1（macOS 验证）→ P2（Windows/Linux 验证）
* **前置依赖**：`T0.3`, `T4.5`
* **涉及文件**：
  * `tests/fixtures/corner_two_eyes.jsonl`（已知根终局输入）
  * `src/service/solver_service.hpp`、`src/service/solver_service.cpp`
  * `src/service/eval_cli_main.cpp`
  * `tests/service/eval_cli_test.cpp`（使用实际 CLI 子进程和二进制流，在各平台比较输出）
* **实现边界**：
  * 按行读取 UTF-8 JSON（兼容 CRLF `\r\n`），输出固定 UTF-8 + LF `\n` JSONL 摘要并可选输出 `traces.jsonl`；
  * 评测 CLI 对非 19 路题面和非整数字面量预算视作格式错误，退出 2。人机 SGF 导入与 SDK 按单题错误处理。批运行器自身预检失败退出 3，禁止继续评分。
  * 遇不可解析非法 JSON 行，向 `stderr` 打印行号并以退出码 `2` 中止；调用/配置错退 `2`，引擎/IO 错退 `1`，完整完成退 `0`；验证 CLI 设计文档内 `corner-two-eyes` 示例用例。
  * 对实际 CLI 导出的完整轨迹执行 T0.3 读回断言；另覆盖确定性历史/区外未查用例和空推荐的根终局。
* **可执行验收标准**：
  ```bash
  ./build/macos-debug/src/service/tsumego-eval --manifest bench/manifests/engine_manifest.macos.json --out-traces /tmp/traces.jsonl < tests/fixtures/corner_two_eyes.jsonl
  ctest --preset macos-debug -R "EvalCliTest" --output-on-failure
  ```
  ```powershell
  ctest --preset windows-release -R "EvalCliTest" --output-on-failure --no-tests=error
  ```
  ```bash
  ctest --preset linux-release -R "EvalCliTest" --output-on-failure --no-tests=error
  ```
  * 判据：`corner-two-eyes` 精确输出 `best_status: kUnconditionalAlive, evidence_level: kRuleProven, best_moves: [], stop_reason: kRuleTerminated`；CRLF 与坏 JSON 行行为正确。

#### `T5.2`：执行 WP-4 与 WP-5 两项专项验证并确定生产默认策略
* **负责角色**：角色 B 主责数据与离线重算，角色 A 复核算法错例 | **推进阶段**：P1（固定回包逻辑验收由 `T4.3`/`T4.5` 分别完成）→ P2（**须在 `T0.6` 跨集去重冻结通过后**方可用真实 `tune_200.jsonl` 选定生产策略）
* **前置依赖**：`T0.6`, `T3.4`, `T5.1`, `T8.3`
* **涉及文件**：
  * `bench/scripts/analyze_roi_tiebreak.py`
  * `bench/reports/wp4_wp5_tier2_depth_ablation.md`
  * `bench/reports/wp4_wp5_roi_score_tiebreak_study.md`
* **实现边界**：
  * ① 固定回包逻辑对照由 `T4.3`/`T4.5` 分别完成；本任务启动真实 `tune_200.jsonl` 对照前必须确认 `T0.6` 跨集同构去重门禁已通过（严防同构污染 `blind_500.jsonl`）；
  * ② 在相同硬件/权重/visits/总预算/墙钟下跑 `tier2_max_plies ∈ {2, 4, 6}`，统计误判、未决、查询用量、回退余额及端到端 P95；
  * ③ 在 200 题调参集比较“严格/宽松均值目差”与“次序冲突整组跳过目差”两种策略的首选命中数与反例，形成冻结决策。
* **可执行验收标准**：
  ```bash
  python3 bench/scripts/analyze_roi_tiebreak.py --traces bench/out/tune_ablation_traces.jsonl --catalog bench/datasets/tune_200_catalog.json
  ```
  * 判据：两份专项决策报告产出明确依据，选定策略固化入 Manifest。

#### `T5.3`：在 200 题调参集上完成阈值标定与 Manifest 第二步冻结（Windows & Linux GPU）
* **负责角色**：角色 B + 角色 A | **推进阶段**：P2（Windows x64 & Linux x64 各自标定并冻结）
* **前置依赖**：`T0.6`, `T5.2`
* **涉及文件**：
  * `bench/scripts/freeze_manifest.py`
  * `bench/manifests/engine_manifest.windows.json`（冻结完整阈值配置 + Manifest SHA-256）
  * `bench/manifests/engine_manifest.linux.json`（冻结完整阈值配置 + Manifest SHA-256）
* **实现边界**：核对 `max_roi_area`、`komi_alpha` 与实际构框器读值一致；基于冻结 `kata1-b18c384nbt-s9996604416-d4316597426` 标定 $\theta_{\text{alive}}$、$\theta_{\text{dame}}$、`min_candidate_visits`、$\alpha$、稳定性阈值及 `overrideSettings`，严禁接触 `blind_500.jsonl`。
  * 按调参题全体、实际构框尝试、预标支持范围三个口径统计成功和各失败原因，按 ROI 面积、位置及题型分层；登记根终局等未尝试原因。调小 visits、减少劫材或改为全根着 1-ply 扫描仅作为独立对照提议，当前冻结流程保持既有基线。若立项验证，绑定同题、同配置与同一墙钟，报告新增规则见证、未决率、额外 CPU 时间及 P95。
* **可执行验收标准**：
  ```bash
  python3 bench/scripts/freeze_manifest.py --verify bench/manifests/engine_manifest.windows.json
  python3 bench/scripts/freeze_manifest.py --verify bench/manifests/engine_manifest.linux.json
  ```
  * 判据：所有冻结项非空、无劫控制题与黑白互换无漂移、`manifest_sha256` 写入并自校验通过。

#### `T5.4`：执行 500 题盲测总考与 L2/L3 联合门禁验收（Windows x64 & Linux x64 各自实测）
* **负责角色**：角色 B + 角色 A | **推进阶段**：P2
* **前置依赖**：`T0.6`, `T5.3`
* **涉及文件**：
  * `bench/reports/blind_500_windows_<backend>_<manifest8>.md`、`bench/reports/blind_500_windows_<backend>_<manifest8>.json`
  * `bench/reports/blind_500_linux_<backend>_<manifest8>.md`、`bench/reports/blind_500_linux_<backend>_<manifest8>.json`
  * `bench/datasets/phase2_hard_targets.jsonl`（失败/未决难例轨迹沉淀）
* **签收前复核**：按 OS/后端使用独立空输出目录，存档二进制、GPU、实际线程、预热、分层覆盖和独立受控在途取消至少 100 次的原始数据。自然取消分列。仅有自动评分通过不得签收。
* **实现边界**：在各自冻结 Manifest 下单次运行 `blind_500.jsonl`（TRT 后端先完成 engine cache 预热）；统一通过 `bench/scripts/run_eval_batch.py` 使用二进制文件流驱动 `tsumego-eval`（**Windows PowerShell 严禁使用 Bash `<` 输入重定向**）；按 OS、实际后端及 Manifest 前 8 位哈希区分留档报告，并同时强制 L2 准确率门禁与 L3 延迟门禁。
  * 运行器核验 `dataset_version`、输入/评分 catalog 哈希和实际预算；同一次运行包含 380 核心题（32）及 120 扩展题（64）。L3 常规题 P50/P95 的分母为全部 380 核心题，含根终局、超时、未决，从提交至报告完成计时，缺样则门禁失败。扩展题延迟另报。按组报告查询数分布、实际 visits、并行度与排队耗时，证明着/根终局/进入选着的分母分别列出。
  * 报告绑定题集版本、输入与金标哈希及实际后端。错例进入二期靶标，修改金标另行冻结并评分，披露已见题；原盲测报告保留。
* **可执行验收标准**：
  ```powershell
  # Windows PowerShell 使用二进制流脚本并按 OS、后端和 Manifest 哈希留档
  python bench/scripts/run_eval_batch.py --blind --catalog bench/datasets/blind_500_catalog.json --sha256sums bench/datasets/SHA256SUMS --submit-mode sequential --jobs 1 --eval-bin .\build\windows-release\src\service\tsumego-eval.exe --manifest bench/manifests/engine_manifest.windows.json --input bench/datasets/blind_500.jsonl --out-summary bench/out/blind_windows_summary.jsonl --out-traces bench/out/blind_windows_traces.jsonl --out-meta bench/out/blind_windows_metrics.json
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
  python bench/scripts/score_benchmark.py --input bench/datasets/blind_500.jsonl --sha256sums bench/datasets/SHA256SUMS --os windows --manifest bench/manifests/engine_manifest.windows.json --summary bench/out/blind_windows_summary.jsonl --traces bench/out/blind_windows_traces.jsonl --metrics bench/out/blind_windows_metrics.json --catalog bench/datasets/blind_500_catalog.json --report-dir bench/reports --enforce-l2-gates --enforce-l3-gates
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
  ```
  ```bash
  # Linux Bash（独立实测 + 负向门禁自测）：
  python3 bench/scripts/run_eval_batch.py --blind --catalog bench/datasets/blind_500_catalog.json --sha256sums bench/datasets/SHA256SUMS --submit-mode sequential --jobs 1 --eval-bin ./build/linux-release/src/service/tsumego-eval --manifest bench/manifests/engine_manifest.linux.json --input bench/datasets/blind_500.jsonl --out-summary bench/out/blind_linux_summary.jsonl --out-traces bench/out/blind_linux_traces.jsonl --out-meta bench/out/blind_linux_metrics.json || exit 1
  python3 bench/scripts/score_benchmark.py --input bench/datasets/blind_500.jsonl --sha256sums bench/datasets/SHA256SUMS --os linux --manifest bench/manifests/engine_manifest.linux.json --summary bench/out/blind_linux_summary.jsonl --traces bench/out/blind_linux_traces.jsonl --metrics bench/out/blind_linux_metrics.json --catalog bench/datasets/blind_500_catalog.json --report-dir bench/reports --enforce-l2-gates --enforce-l3-gates || exit 1
  python3 bench/scripts/score_benchmark.py --selftest-gates
  ```
  * 判据（全部独立成立）：
    * 基础死活 200 题 $\ge 98\%$（$\ge 196/200$）；劫争双活 100 题 $\ge 93\%$（$\ge 93/100$）；先手目数 80 题 $\ge 95\%$（$\ge 76/80$）；**380 核心总分 $\ge 365/380$（$\ge 96\%$）**；
    * 高段扩展 120 题 $\ge 90\%$（$\ge 108/120$）；**500 题全量 $\ge 475/500$（$\ge 95\%$）**；
    * 零错误 `kRuleProven` 缺陷；输出 SGF 100% 通过规则重放校验；常规题 P50 $< 0.6\text{s}$、P95 $< 2.2\text{s}$；取消派发 $< 5\text{ms}$、停止确认 P95 $< 50\text{ms}$；`--selftest-gates` 验证 L2 达标但 L3 超限必返回非 0 退出码。

#### `T5.5`：Windows x64 Release 发布包构建与无开发工具链目标机部署验收
* **负责角色**：角色 B | **推进阶段**：P2（Windows 首次生产验收前必过）
* **前置依赖**：`T5.4`
* **涉及文件**：
  * `scripts/package_windows_release.ps1`、`scripts/smoke_windows_release.ps1`
  * `dist/release_manifest.windows.json`（随包交付清单，记录选定后端、随包 DLL 及版本、先决系统运行库要求与全量 SHA-256）
  * `tests/fixtures/smoke_known_answers.jsonl`（须同时包含：① 原盘 `kRuleProven`/`kRuleTerminated` 静态题；② **至少 1 道无法原盘静态终局、必须向随包 KataGo 发出真实 `analysis` 查询并返回终包方能答对的已知答案题**）、`bench/reports/windows_release_deploy_<backend>_<manifest8>.md`
* **实现边界**：
  * 明确选定生产后端（官方 `v1.18.2` CUDA+cuDNN $\ge 9.8$ 或自建 `v1.18.2` TensorRT 10），随发布压缩包交付 `tsumego-eval.exe`、`katago.exe`、随包依赖 DLL（不含本地开发机硬编码路径）、`engine_manifest.windows.json`、该清单绑定的有效分析配置文件、冻结 `kata1-b18c384nbt` 权重、`smoke_windows_release.ps1` 与 `release_manifest.windows.json`；
  * 明确列出目标机系统先决条件（NVIDIA 驱动版本/CUDA 运行时、VC++ Redistributable）；并在**无 Visual Studio / MSVC / CMake / vcpkg 等任何开发工具链**的纯净 Windows x64 目标机（仅具备约定驱动与运行库）解压至**含中文与空格路径**（例如 `C:\部署 验收\Tsumego Core\`）运行，输出报告显式记录本次实际使用的 **后端名称** 与 **`manifest_sha256`**。
  * 随发布附件归档已验压缩包、清单、SHA-256 与部署报告，按后端和 manifest 定位具体产物。
* **可执行验收标准**：
  ```powershell
  # 1) 构建机打包：
  .\scripts\package_windows_release.ps1 -BuildDir .\build\windows-release -Manifest .\bench\manifests\engine_manifest.windows.json -OutZip .\dist\tsumego-win64-release.zip
  # 2) 无开发工具链目标机（已装约定驱动/VC++运行库）解压至含中文空格目录后执行：
  Expand-Archive .\tsumego-win64-release.zip -DestinationPath "C:\部署 验收\Tsumego Core" -Force
  & "C:\部署 验收\Tsumego Core\scripts\smoke_windows_release.ps1" -PackageRoot "C:\部署 验收\Tsumego Core" -ReportOut "bench\reports\windows_release_deploy_report.md"
  ```
  * 判据：全量文件 SHA-256 自校验通过；零缺 DLL 报错；`smoke_known_answers.jsonl` 在含中文与空格目录下 100% 匹配预期答案与 `kRuleProven`/`kRuleTerminated`/`kEngineEstimated` 字段，且**真实调用引擎题至少有 1 次真实 `analysis` 查询收到非空终包（`queries_used >= 1`）并记录实际后端与 `manifest_sha256` 到部署报告**；强杀主进程演练后本次启动的 `katago.exe` 子进程/Job 成员零残留。

---

### 阶段 M-Soak：发布前 7×24h 稳定性门禁（`WP-5` 通过后执行）

#### `T7.1`：执行双平台 50,000 题 & 7×24h 双重门禁稳定性压测（Windows & Linux 生产环境独立实测）
* **负责角色**：角色 B + 角色 A 监控 | **推进阶段**：P2
* **前置依赖**：`T5.4`, `T5.5`
* **涉及文件**：
  * `scripts/run_soak_50k.py`
  * `bench/reports/soak_50k_windows_<backend>_<manifest8>.json`、`bench/reports/soak_50k_windows_<backend>_<manifest8>.md`
  * `bench/reports/soak_50k_linux_<backend>_<manifest8>.json`、`bench/reports/soak_50k_linux_<backend>_<manifest8>.md`
* **实现边界**：
  * Windows x64 与 Linux x64 分别独立启动，循环求解（混入正常收敛、超时与程序取消样本），**同时校验“连续运行时长 $\ge 168$ 小时（7×24h）”与“完成题数 $\ge 50{,}000$ 题”双重门禁**，缺一即判定未通过并退出非 0；
  * 报告严格记录：观测起止 UTC 时间戳、连续实测时长、已完成题数、内存基线/峰值/终值及净增长（Linux 测 RSS、Windows 测 Private Working Set，增长须 $< 10\text{MB}$）、Windows **Handle Count** 趋势，以及**本压测进程派生的 `katago` 子进程 PID 与 Job Object 成员清单**（退出核验仅针对所派生子进程与 Job 成员，不靠全局扫描进程名误判）。
* **可执行验收标准**：
  ```powershell
  # Windows PowerShell 独立压测：
  python scripts/run_soak_50k.py --os windows --manifest bench/manifests/engine_manifest.windows.json --eval-bin .\build\windows-release\src\service\tsumego-eval.exe --min-problems 50000 --min-duration-hours 168 --report-dir bench/reports
  ```
  ```bash
  # Linux Bash 独立压测 + 双重门禁负向自测：
  python3 scripts/run_soak_50k.py --os linux --manifest bench/manifests/engine_manifest.linux.json --eval-bin ./build/linux-release/src/service/tsumego-eval --min-problems 50000 --min-duration-hours 168 --report-dir bench/reports
  python3 scripts/run_soak_50k.py --selftest-gates
  ```
  * 判据：Windows 与 Linux 均独立达成“实测时长 $\ge 168\text{h}$ 且完成 $\ge 50{,}000$ 题”、零崩溃死锁、内存增长 $< 10\text{MB}$、Windows Handle Count 无持续爬升且本次派生子进程全部干净退出；`--selftest-gates` 验证“完成 50,000 题但实测仅 1 小时（$< 168\text{h}$）”明确返回非 0 退出码。

---

### 阶段 WP-6（验证后置扩展）：人机交互 CLI 与离线静态 HTML 战报（`WP-5` 验收通过后实施）

#### `T6.1`：实现 `tsumego-cli solve/batch`（SGF 三轴正交导入、目录批量、最小原子续跑与优雅中断）
* **负责角色**：角色 B | **推进阶段**：P1 + P2（Windows/Linux/macOS 三平台校验）
* **前置依赖**：`T5.4`
* **涉及文件**：
  * `src/service/problem_loader.hpp`、`src/service/problem_loader.cpp`（`.sgf` 解析、三轴正交 `--at-node` / `--history-origin auto|setup|game|ko-only` / `--strip-answers` 与来源歧义诊断、`stem.meta.json` sidecar 优先级、`input_sha256` 规范序列化计算、GTP/SGF 坐标解析、目录归一化相对路径 `problem_id`）
  * `src/service/checkpoint_store.hpp`、`src/service/checkpoint_store.cpp`（`run_meta.json`、`summary.jsonl` 含 `input_sha256`、`traces.jsonl`、`checkpoint.jsonl` 原子提交账本、残缺尾行截断与未提交孤儿压缩恢复）
  * `src/service/tsumego_cli_main.cpp`（`CLI11` 子命令：`solve`、`batch`、兼容管道 `--stdin`、`--resume`、`--recompute-changed`、`--strict-input`）
  * `src/service/ctrl_handler.hpp`、`src/service/ctrl_handler.cpp`（Linux/macOS `SIGINT/SIGTERM` + Windows `SetConsoleCtrlHandler` / SCM `SERVICE_CONTROL_STOP`）
  * `tests/service/cli_human_batch_test.cpp`
* **实现边界**：
  * 严格执行 `CLI 参数 > sidecar > SGF 属性 > TsumegoProblem 默认`，来源歧义严禁静默丢弃历史；
  * 实现核心批量最小落盘与恢复闭环（不依赖 `T6.3` 即可独立运行与验收 `--resume`）：写入 `summary.jsonl`/`traces.jsonl` 后最后刷盘 `checkpoint.jsonl`；`--resume` 校验 `run_meta.json` `manifest_sha256`、逐题核对 `input_sha256`（同名换题或仅改目标默认退出 `2`，传 `--recompute-changed` 时重算并去重压缩）、截断残缺尾行并重算未完成 `checkpoint.jsonl` 提交的孤儿题；中断等待当前已完结题刷盘、排空回收 KataGo 后退出 `130`。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "CliHumanBatchTest" --output-on-failure
  ```
  * 判据：覆盖 ① 同终局异历史、主线同含前序手与答案、明确新起、`ko-only` 保守退回及来源歧义诊断拒收；② GTP `C18` ≡ `cb`、Windows/POSIX 中文子目录归一化 `problem_id` 一致；③ `--resume` 错 `manifest_sha256` 退 `2`、同名换题/仅改目标拒跑退 `2` 及 `--recompute-changed` 仅保留 1 条有效结果、写完 `summary.jsonl` 未写 `checkpoint.jsonl` 强停与残缺尾行恢复；④ 跨平台中断退出 `130` 无孤儿进程。

#### `T6.2`：接入 `ISolveProgressSink` strand 外终端看板与 ROI ASCII/Unicode 解答卡输出
* **负责角色**：角色 B | **推进阶段**：P1 + P2
* **前置依赖**：`T6.1`
* **涉及文件**：
  * `tests/fixtures/s4_demo.sgf`
  * `src/service/terminal_presenter.hpp`、`src/service/terminal_presenter.cpp`（strand 外按值复制事件 + 最新覆盖单槽位 latest-wins 合并、`stderr` 单题阶段刷新/批量 ETA 进度条、`stdout` ROI+2 路棋盘卡片、Windows `CP_UTF8`/VT 启用与 `--ascii` 自动退化）
  * `tests/service/terminal_presenter_test.cpp`（含调用本机构建的 CLI 读取 s4_demo.sgf 的端到端用例）
* **实现边界**：终端/TTY 写入严禁在求解 Asio strand 执行（慢终端下允许合并中间帧但终态 `SolveStage::kCompleted` 必达）；管道模式（非 TTY）绝不向 `stdout` 输出控制字符或进度条；卡片清晰并列主推荐 vs `goal_proving_move`（S4 不混淆）。
  * 同时验收根终局空推荐、已选着但无达标证明着、S4 推荐与证明着不同三类解答卡；劫/双活仅有引擎估计时明确显示相应证据。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "TerminalPresenterTest" --output-on-failure
  ./build/macos-debug/src/service/tsumego-cli solve tests/fixtures/s4_demo.sgf --history-origin setup --ascii --format text
  ```
  ```powershell
  ctest --preset windows-release -R "TerminalPresenterTest" --output-on-failure --no-tests=error
  ```
  ```bash
  ctest --preset linux-release -R "TerminalPresenterTest" --output-on-failure --no-tests=error
  ```
  * 判据：准确渲染 ASCII/Unicode 棋盘、`goal_proving_move` 独立展示、慢 `stderr` 消费不阻塞求解且终态进度必达、管道 `stdout` 保持纯净 JSONL。

#### `T6.3`：扩展 WP-6a 标准 SGF 视觉标记（`SQ/LB/TR/MA`）、`summary.csv` 与恢复后产物完整性验收
* **负责角色**：角色 B | **推进阶段**：P1 + P2
* **前置依赖**：`T6.1`
* **涉及文件**：
  * `src/service/batch_exporter.hpp`、`src/service/batch_exporter.cpp`
  * `tests/service/batch_exporter_test.cpp`
* **实现边界**：在 `T6.1` 最小续跑骨架上扩展人类可读导出——先经 `.tmp` 原子写入并 rename `sgf/<problem_id>.sgf`（含 `SQ/LB/TR/MA`，Windows 规避非法文件名字符；`kRuleTerminated` 空推荐仅标 `SQ` 与根注释，零人工子泄漏），并将该 `.sgf` 登记进 `T6.1` `checkpoint.jsonl` 的 `required_artifacts` 后再提交完成；另生成 `summary.csv`（默认 UTF-8 无 BOM，支持 `--csv-bom`）。
* **可执行验收标准**：
  ```bash
  ctest --preset macos-debug -R "BatchExporterTest" --output-on-failure
  ```
  * 判据：用 `SgfCodec` 往返解析所有导出 `.sgf` 验证合法无人工子；CSV `--csv-bom` 前 3 字节为 `EF BB BF`；验证写盘序对应的两类可达强停场景（① `sgf/<problem_id>.sgf` 已替换落盘但 `summary.jsonl` 未写入时强停；② `summary.jsonl` 已写入但 `checkpoint.jsonl` 未写入时强停）以及“已提交后删除 `sgf/<problem_id>.sgf`”场景，`--resume` 必须正确重算补齐必需产物且所有 `summary.jsonl`/`summary.csv`/`traces.jsonl`/`checkpoint.jsonl` 中每题严格仅保留 1 条有效记录。

#### `T6.4`：WP-6b 实现独立零后端静态交互 HTML 战报生成器（`tools/report_viewer/`）
* **负责角色**：独立可并行（Python 3.10+） | **推进阶段**：P1 / P2 通用
* **前置依赖**：`T6.3`
* **涉及文件**：
  * `tests/fixtures/sample_out_dir/`（最小完整离线报告输入）
  * `tools/report_viewer/generate_report.py`、`tools/report_viewer/template.html`
  * `tools/report_viewer/tests/test_generate_report.py`
* **实现边界**：仅使用 Python 标准库，严格只读消费 `out_dir/` 生成零外网 CDN 依赖的单文件 `report.html`；内置批量过滤面板、SVG 交互打谱棋盘（正解/Top-3 反驳切换 + S1–S9 证据徽章 + `goal_proving_move` 独立标注）及基于 `TrajectoryRecord` 的阶段/三探针对比视图。
* **可执行验收标准**：
  ```bash
  python3 -m unittest discover -s tools/report_viewer/tests -p "test_*.py"
  python3 tools/report_viewer/generate_report.py --in-dir tests/fixtures/sample_out_dir --out tests/fixtures/sample_out_dir/report.html
  ```
  * 判据：生成单文件 `report.html` 不含外部 `http://`/`https://` 脚本或样式依赖；单测断言 S4、根盘已终局与未决题渲染字段全部准确。

---

## 四、 跨平台总门禁快速核对表

| 检查项 | macOS Apple Silicon (P1) | Windows x64 (P2 生产/开发) | Linux x64 (P2 生产/开发) |
| :--- | :--- | :--- | :--- |
| 编译器 & Triplet | LLVM/GCC $\ge 12$ / `arm64-osx` | MSVC 2022 v143 (`/utf-8`) / `x64-windows` | GCC $\ge 12$ 或 Clang $\ge 15$ / `x64-linux` |
| KataGo `v1.18.2` 后端 | Metal / Eigen | CUDA+cuDNN $\ge 9.8$ 预编译或 TRT 10 构建（开发退 OpenCL/Eigen） | TensorRT 10 / CUDA+cuDNN $\ge 9.8$ |
| 进程与 I/O 专项 | `SIGINT/SIGTERM` + LF 管道 | Job Object (`KILL_ON_JOB_CLOSE`) + `CREATE_NO_WINDOW` + CRLF + `SetConsoleCtrlHandler` + `CP_UTF8` + PowerShell 无 `<` 二进制流脚本 | `SIGINT/SIGTERM` + LF 管道 |
| Manifest、部署与 Soak 口径 | `engine_manifest.macos.json` / L1 + 冒烟 | `engine_manifest.windows.json` / 标定 + 500 盲测（L2+L3） + **无开发工具链中文空格路径包冒烟 (`T5.5`)** + **168h & 50,000 题双门禁** + **Private Working Set / Handle Count** + 派生子进程零残留 | `engine_manifest.linux.json` / 标定 + 500 盲测（L2+L3） + **168h & 50,000 题双门禁** + **RSS** + 派生子进程零残留 |
