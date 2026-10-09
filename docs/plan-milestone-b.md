# 里程碑 B 实施计划：首个三维扫描可用版本

- 依据：`docs/prd.md` §25 里程碑 B、§24.1 P0 验收、§24.2 性能验收
- 前置：里程碑 A（A1–A7，PR #1–#7）已合入 `main`
- 原则：B1–B11 每个切片单独 PR，合并后 `main` 可编译、测试全绿；后续切片不得要求回改前序公共语义（除非在 PR 中写明理由）

## 范围

**做**：Finalize 两阶段冻结与 Artifact 协作、CustomMatcher、CPU Prefer/Restrict 与平台降级、统一事件流、Recording/Replay、Node Test Harness、动态库插件（C ABI）、进程插件与复制式 IPC、进程内 Control API、`fe_service`（自研 HTTP/1.1 + SSE）、认证/权限/审计/诊断包、Web Studio 接入真实服务（§18.1–18.6、18.8）、长稳与吞吐基准工具。

**不做**（C/D）：远程固定 Peer 节点（#14，§25 归 C）、零拷贝 IPC、断点/单步/数据注入、§18.7 录制/回放/调试 UI、Warm 拓扑/Domain 更新、Membership Epoch、GPU Memory Domain、企业身份集成、YAML、代码内 TLS（由可信网关终止）。

## 交付批次

| 批次 | 切片 | 说明 |
|---|---|---|
| B-core | B1–B8、B11 | 不引入新进程与服务；可单独发布 |
| B-web | B9–B10 | 依赖 B4 事件流；可在 B-core 之后单独发布 |

## 工程约定（沿用 A，新增如下）

- 每个新模块有独立构建开关，默认值见下表；最小构建 job 关闭全部开关后 Core、参考节点与基础示例仍须构建运行（FR-DEP-001）。

  | 开关 | 默认 | 切片 |
  |---|---|---|
  | `FE_WITH_RECORDING` | ON | B5、B6 |
  | `FE_WITH_PLUGINS` | 桌面 ON，移动 OFF | B7 |
  | `FE_WITH_PROCESS_PLUGINS` | 桌面 ON，移动 OFF | B8 |
  | `FE_WITH_SERVICE` | 桌面 ON，移动 OFF | B9、B10 |

- `fe_core` 仍零第三方依赖；新模块同样零第三方依赖（HTTP、SSE、录制容器格式均自研）。
- 平台私有 API 只出现在 `src/platform/`（CPU 拓扑与亲和性、动态加载、进程与 IPC 通道）。
- 插件 C ABI 头位于 `include/flowengine/plugin/`，不包含任何 C++ 标准库类型；CI 公共头扫描扩展到该目录并检查其可被 C 编译器编译。
- Git：分支 `b<N>-<slug>`；子 agent 合并前执行 `/waza:check` 并修复发现；CI 全绿后由主会话以 merge commit 合入；提交与 PR 不含 AI 署名。

## 切片

| # | 内容 | 验收（§24.1） | 依赖 |
|---|---|---|---|
| B1 | Finalize 两阶段冻结：PrepareFreeze→全部 Ready→Freeze/Commit，任一失败 Abort Preparation；参与者在同一 Barrier、Graph Revision、Config Epoch、Source Range 冻结；导出 State Snapshot/Artifact 并经 Phase Binding 交给 Finalize Graph 消费；Finalize 结果临时区→校验→原子提交 | #5（≥3 个有状态节点） | — |
| B2 | CustomMatcher：受控访问接口（只读候选视图、选择/丢弃决策），队列、缓存与预算由引擎持有；强制 Snapshot/Restore 契约，纳入 checkpoint；违反预算按 Input Group 缺失/迟到策略处理 | #7 | — |
| B3 | CPU 拓扑发现（Logical CPU、Core、SMT、NUMA、P/E Core、cgroup/容器约束）；Prefer/Restrict；Selector（FR-CPU-003 全部）；失败策略 Fail/DegradeToPrefer/IgnoreWithWarning；Requested/Resolved/Effective 三态与差异原因；Restrict Domain 的 Worker 不被共享 Domain 复用；Windows（含处理器组/CPU Set）与 Linux 真实绑核，macOS/iOS 映射为 QoS 与并发，Android best-effort 运行时降级；`EngineCapabilities` 如实报告 | #15、#16 | — |
| B4 | 统一事件流：有界、可采样、可限流的订阅接口，覆盖运行状态、告警、配置变更、Operation、CPU 降级、磁盘压力（FR-OBS-012/013）；结构化日志补齐 Run/Phase/Graph/Node/Packet/Epoch 上下文（FR-OBS-010）；Node 时延 P50/P95/P99 指标（FR-OBS-002） | 为 B5、B9 提供基础 | — |
| B5 | Recording：按端口/Edge/Phase/全 Run 选择录制点；五种录制级别；按 Stream Key/Frame ID/时间/错误码/采样率过滤；环形预录（异常前 N 秒、后 M 秒）；独立有界队列与写盘 Execution Domain，写盘跟不上时按策略降级或停止；容量/保留期/磁盘不足策略；一致性元数据（Revision、插件版本、Epoch、Schema、时钟、平台）；自研带索引容器格式（参考 MCAP 的分块 + 索引 + 元数据记录） | #17 前半 | B4 |
| B6 | Replay：原速/倍速/最快/暂停/逐帧/Seek/区间/循环；四种时间模式（原 Event Time、重映射、虚拟时钟、确定性单步）；从 Source 或任一兼容输入端口注入；默认禁止真实设备写入和生产 Sink；Node Test Harness（FR-DEBUG-001）；CLI `flowengine replay` | #17 后半 | B5 |
| B7 | 动态库插件：版本化纯 C 函数表 + 能力协商（参考 CLAP 扩展查询、GStreamer 插件加载）；BufferHandle 引用计数与分配/释放通过 C 函数表跨边界，保持同进程零拷贝；加载前检查 ABI 版本、平台、架构、编译模式和 SHA-256 允许列表（哈希经平台 API 计算，不自研密码学）；有存活对象/Buffer/State 引用时拒绝卸载；Windows/macOS/Linux | #12 | — |
| B8 | 进程插件：插件宿主进程复用 B7 的 C ABI；平台本地通道（Unix domain socket / Windows named pipe）完成握手、配置、Operation、心跳、取消、错误传递；Payload 分块复制传输；崩溃检测、按策略重启/旁路/失败 Run；内存/CPU/超时限额；宿主进程应用 CPU Policy（FR-CPU-009）；Android/iOS 默认关闭并在能力查询中报告 | #13 | B7 |
| B9 | 进程内 Control API（C++）：Graph/Run Plan 仓库、Deploy、Run 控制、配置事务、Operation、Recording 控制、事件订阅；`fe_service` 进程作为薄传输层（自研 HTTP/1.1 + SSE，默认只绑定 localhost，远程访问经可信网关终止 TLS）；本地 token 认证；只读/操作/配置/发布/调试/管理员权限分级；审计日志覆盖发布、回滚、启停、配置、Operation、调试、数据导出和权限变更；诊断包导出（版本、配置、拓扑、指标、日志、系统信息，按策略脱敏）；CLI 改用 Control API | #19 | B4 |
| B10 | Web Studio 接入 `fe_service`，以 `design/studio/` 原型为基础，保持无构建原生 JS，由服务托管静态文件：项目空间、Run Plan 编辑器、图编辑器与 Input Group 编辑、Deployment Profile 与 CPU 三态视图、Draft→Validate→Publish→Deploy→Start、运行控制、图上指标与节点/Domain 检查器；指标降采样与分页；断线后经快照 + 增量事件重新同步；500 节点下分层、搜索、折叠和虚拟化渲染 | #18（§18.7 除外） | B9 |
| B11 | 长稳与基准：`flowengine-soak` 运行代表性实时图，周期采样 RSS/句柄/线程数，判据为无持续增长；`flowengine-bench` 运行 8 路 × 4 MiB × 30 FPS 只读转发图并报告吞吐、拷贝字节、内存峰值、单跳调度 P99、Restrict 与 Automatic 抖动对比；CI 跑 30 分钟冒烟，72 小时与参考吞吐由 `workflow_dispatch` 工作流在参考硬件上产出报告 | #20、§24.2 | B3 |

建议执行顺序：B1 → B2 → B3 → B4 → B5 → B6 → B7 → B8 → B11 → B9 → B10。

## 关键决策

1. **Control API 先于服务。** B9 先交付进程内 C++ Control API，由 CLI 与测试直接调用；`fe_service` 只做 HTTP/SSE 与 Control API 之间的转换。Web 接入的是已经被测试覆盖的接口。
2. **TLS 不进代码。** FR-SEC-003 允许由可信网关终止 TLS；服务默认只绑定 localhost。这样既不引入第三方依赖，也不自研密码学。
3. **自研 HTTP/1.1 + SSE。** 控制命令走 POST，事件走 SSE 单向推送，不实现 WebSocket；与 A 自研 JSON 的路线一致，满足 NFR-LIGHT-001/NFR-MAINT-001。
4. **插件 ABI 纯 C、独立版本。** ABI 版本与 SDK 语义版本分离（NFR-COMP-002）；进程插件宿主复用同一 ABI，节点语义只有一套（FR-PLUGIN-001）。
5. **CPU 拓扑参考 hwloc 的对象模型，但不链接 hwloc。**

```
 Web Studio ──HTTP/SSE──▶ fe_service ──▶ Control API (in-proc C++) ──▶ Engine
                                              ▲                          │ │
                                         CLI / tests                     │ └─▶ Event stream ─▶ Recording ─▶ Replay
                                                                         └─▶ Plugin loader (C ABI) ─▶ Process host (copy IPC)
```

数据流无环：事件流只出不进，Control API 只调用 Engine。

## 最脆弱假设

1. **BufferHandle 引用计数经 C ABI 跨模块后不会提前释放或泄漏。** 若不成立，#12 只能退化为复制，§24.2 零拷贝目标受影响。对策：B7 的第一项交付是 ASan/TSan 下的"插件 Fan-out + 取消 + 卸载"压力测试，并沿用 `FE_DEBUG_BUFFER_TRACKING`。
2. **Control API 的形状一次设计正确。** 若不正确，B9、B10 与审计都要返工。对策：见关键决策 1；B9 的 PR 中先用 CLI 覆盖全部 Control API 入口，再加传输层。

## 每个切片的验证

```bash
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DFE_BUILD_TESTS=ON -DFE_SANITIZE=thread && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
cmake -S . -B build-min -G Ninja -DFE_BUILD_TESTS=OFF -DFE_WITH_TEXT=OFF -DFE_WITH_RECORDING=OFF -DFE_WITH_PLUGINS=OFF -DFE_WITH_PROCESS_PLUGINS=OFF -DFE_WITH_SERVICE=OFF && cmake --build build-min
```

切片专项：

- B1：Freeze 中途单个参与者失败触发 Abort；Finalize Graph 失败得到 `MainSucceededFinalizeFailed`；半成品对读者不可见。
- B2：自定义 Matcher 超预算、checkpoint 后恢复结果一致。
- B3：Linux CI 在 `taskset` 限制下验证 Effective CPU Set 与降级原因；macOS/iOS/Android 验证 Restrict 请求得到明确降级结果。
- B5/B6：写盘限速下主路不阻塞且内存有界；Recording→Replay 往返输出 Hash 一致（确定性单步时钟）。
- B7：ABI 不匹配、架构不匹配、哈希不在允许列表时拒绝加载；仍有 Buffer 引用时拒绝卸载。
- B8：插件进程被 kill 后主进程无内存错误（ASan），按策略重启或失败 Run；心跳超时与取消路径。
- B9：每个权限级别的允许/拒绝矩阵；每类审计事件均落盘；诊断包不含 Secret 明文。
- B10：在浏览器中实际运行，覆盖发布到启动的完整流程、断线重连、500 节点图的渲染。
- B11：30 分钟冒烟中 RSS/句柄/线程数无持续增长。

## 凭据与外部依赖

- B-core：无。
- B-web：本地 token 文件，无第三方账号；远程 TLS 由部署方的网关提供，不在仓库范围内。
- B11 的 72 小时与 960 MiB/s 报告需要参考硬件，由用户提供运行环境。

## 回滚

每个切片一个 PR，不改外部状态；回滚为 revert 对应合并提交。新模块均有构建开关，可在不 revert 的情况下关闭。
