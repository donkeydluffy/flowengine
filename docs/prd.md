# FlowEngine 跨平台 C++ 数据流编排引擎 SDK 产品需求文档（PRD）

- **产品代号**：FlowEngine（暂定）
- **文档版本**：1.0 正式版
- **文档状态**：正式发布
- **发布日期**：2026-10-08
- **产品约束**：公共 API 基线为 C++17
- **目标平台**：Windows、macOS、Linux、Android、iOS
- **产品形态**：嵌入式 C++ SDK、可选 Engine Service、节点/插件 SDK、Web Studio、CLI 与诊断工具

> 本文档只描述产品需要提供的能力、语义和质量标准，不规定内部模块划分、选型和实现方案。实现方案另行在设计文档中确定。

---

## 0. 执行摘要

FlowEngine 是一个面向三维扫描、设备标定、工业测量、机器视觉及其他高带宽端侧/边缘侧处理场景的**嵌入式优先、服务化可选、软实时的数据流编排与运行平台**。

它不是简单的 DAG 任务执行器，也不是大规模集群数据平台。产品需要同时解决以下问题：

- 实时流、有限批处理和单次调用使用同一套节点与图语义；
- 节点多进多出，并可拥有多个彼此独立的输入匹配组；
- 节点可以无状态，也可以维护 Run 内状态、可检查点状态或持久状态；
- 节点可由本地 C++ 类、静态库、动态库、独立进程、IPC 服务或远程服务提供；
- 图完成组装后可初始化，运行中可进行受控参数更新或图版本切换；
- 每帧可能达到数 MiB，进程内路径必须避免不必要的 Payload 拷贝；
- 一次完整运行可能包含准备、实时处理、停止后全局优化和失败清理；
- Web Studio 需要覆盖组图、发布、监控、录制、回放和调试；
- 某些实时敏感节点需要绑定指定 CPU、物理核或执行域；
- 核心 SDK 保持轻量、可裁剪，不强制依赖第三方组件。

### 0.1 产品模型

```text
Run Plan
├── Prepare Phase      可选：运行准备图
├── Main Phase         可选：主处理图
├── Finalize Phase     可选：结束优化图
└── Cleanup Phase      可选：失败/取消补偿图
```

```text
Node Graph
├── Node
├── Typed Port
├── Input Group / Matcher
├── Edge / Bounded Queue
├── Packet / BufferHandle
├── State / Artifact
└── Execution Domain
```

其中：

- **Node Graph 负责阶段内部的数据流；**
- **Run Plan 负责阶段之间的有限控制流；**
- **节点决定业务匹配语义，引擎提供缓存、背压、一致性和调度机制；**
- **节点私有初始化使用生命周期接口，跨节点、数据驱动的准备工作使用 Prepare Graph；**
- **多节点结束协作使用一致性 Barrier、状态快照、Artifact 和 Finalize Graph；**
- **绑核以 Execution Domain 的持久 Worker 为基本单位，而不是对单次节点调用临时改亲和性。**

### 0.2 核心产品原则

1. **核心零强制第三方依赖。** Embedded Core 不强制依赖任何第三方组件；扩展能力通过可选模块启用。
2. **控制面与数据面分离。** 图管理、参数、监控、权限属于控制面；大帧 Payload 不经过管理接口。
3. **图版本不可变。** 已发布 Graph Revision 不原地修改；拓扑变更通过新版本、Barrier 和原子切换完成。
4. **运行阶段显式化。** Prepare、Main、Finalize、Cleanup 都是可观察、可重试、可审计的 Phase。
5. **多输入匹配按节点实例的 Input Group 配置。** 不使用全图统一匹配策略。
6. **数据默认不可变并共享。** 同进程 Fan-out 默认共享 BufferHandle，需要修改时申请写租约或显式复制。
7. **边界成本可见。** 跨进程、跨机器、序列化、压缩和内存域转换不得被抽象层隐藏。
8. **配置统一走 Engine Control Plane。** Web、RPC、CLI 和嵌入式 API 不直接绕过引擎调用节点 Setter。
9. **软实时而非无条件硬实时。** 提供优先级、执行域、绑核、背压和有界资源，但不在通用操作系统上承诺确定的最坏时延。
10. **五平台共享语义，部署能力分级。** iOS/Android 不强求与桌面平台完全一致的动态加载和进程模型。

---

## 1. 背景与问题定义

### 1.1 业务背景

三维扫描、工业测量和机器视觉系统通常包含采集、同步、校正、滤波、特征提取、配准、融合、质量评估、存储、回放和离线优化等处理阶段。现有系统常见问题包括：

- 流程固化在业务代码中，算法节点难以复用、替换和版本化；
- 扫描、标定、回放、离线重建分别使用不同执行框架；
- 多输入配对逻辑散落在算法节点内，缺乏统一超时、缓存和监控；
- 大帧在模块间多次复制，内存带宽和峰值占用失控；
- 本地类、动态库、独立进程和远程算法服务没有统一节点契约；
- 状态初始化、运行时参数、停止排空和最终优化缺少正式语义；
- 运行问题难以录制、复现、逐帧调试和跨版本对比；
- 线程池无法表达实时敏感节点的绑核、专用线程和 NUMA 需求；
- 引入通用中间件后，核心 SDK 体积、构建链和移动平台支持受制于第三方。

### 1.2 产品机会

FlowEngine 通过统一的节点、图、阶段、状态、配置和数据契约，把算法流程从应用业务代码中解耦，使同一节点能够用于：

- 在线实时扫描；
- 单次标定调用；
- 有限批处理；
- 录制数据回放；
- 停止后全局优化；
- 本机插件隔离；
- 远程 GPU/边缘计算节点。

### 1.3 产品定位

> 一个可嵌入桌面端与移动端应用、也可独立服务化部署的 C++17 数据流编排引擎，重点服务高带宽、软实时、多设备、多阶段和可调试的工业数据处理。

---

## 2. 目标、非目标与成功标准

### 2.1 产品目标

- 统一支持实时流、批处理和单次执行；
- 支持多进多出、同步/异步、有状态/无状态节点；
- 支持本地类、静态库、动态库、IPC 和远程节点；
- 支持 Prepare/Main/Finalize/Cleanup 多阶段 Run Plan；
- 支持节点级 Input Group 匹配和自定义 Matcher；
- 支持图发布后初始化、状态恢复和运行时配置事务；
- 支持同进程大帧零 Payload 拷贝 Fan-out；
- 支持有界队列、背压、丢帧和 Spill 策略；
- 支持 Execution Domain、CPU 亲和性和阶段级资源重分配；
- 支持图与节点的监控、录制、回放和调试；
- 支持五平台同源核心语义和可验证的能力降级；
- 保持 Embedded Core 轻量、可裁剪和可独立编译。

### 2.2 非目标

首个正式版本不以以下能力为目标：

- 替代大规模分布式流计算平台；
- 提供通用 BPMN 或无限制业务工作流语言；
- 在普通通用操作系统上承诺硬实时认证；
- 无条件提供端到端 Exactly-Once；
- 默认执行不受信任的原生插件；
- 自动屏蔽本地、IPC、远程执行的全部性能差异；
- 提供通用 IPC 中间件、分布式消息路由或密码学基础设施产品；
- 提供完整三维扫描算法产品，仅提供运行平台和参考节点。

### 2.3 产品成功标准

- 同一套节点 SDK 可支撑扫描、标定、回放和最终优化；
- 高带宽主路径的 Payload 拷贝次数可测、可控，进程内只读 Fan-out 为 0；
- 现场问题能够由 Recording 在研发环境确定性或准确定性复现；
- 图、参数、插件、运行记录和产物均可追踪到版本；
- 五平台在关闭全部可选扩展时均可构建和运行基础图；
- Windows/Linux 上实时敏感节点可以可靠使用 Restrict CPU Placement；
- Apple 和移动平台能够明确报告亲和性能力降级，而不是静默伪装成功；
- 可选扩展组件的升级或替换不影响公开 C++ API、插件 ABI 和图文件语义。

---

## 3. 用户角色与典型场景

### 3.1 用户角色

| 角色 | 主要诉求 |
|---|---|
| 算法/节点开发者 | 声明端口、参数、状态和并发模型；独立测试、基准和调试节点 |
| 系统架构师/图设计者 | 组装 Run Plan、图、输入匹配、资源域、动态变更和阶段绑定 |
| 应用集成开发者 | 通过稳定 C++ API 嵌入引擎或连接 Engine Service |
| 测试/质量工程师 | 录制、回放、故障注入、跨版本对比和回归测试 |
| 现场/运维人员 | 发布、启停、回滚、观察运行状态和导出诊断包 |
| 工艺/产品人员 | 在权限范围内调整参数、触发标定/优化/导出等操作 |
| 插件供应商 | 以动态库、进程或远程服务形式交付算法节点 |

### 3.2 场景 A：多设备实时三维扫描

```text
Prepare：设备发现 → 能力检查 → 标定选择 → 时钟同步 → 自动曝光
Main：多相机采集 → 校正 → 特征 → 配准 → 局部建图 → 实时预览
Finalize：回环检测 → 全局优化 → 重积分 → 网格/质量评估 → 发布
```

要求：

- 图像、位姿、标定和控制命令具有不同匹配语义；
- 每帧数 MiB，Fan-out 不复制 Payload；
- 采集节点可绑定指定核；
- 预览允许丢旧帧，原始记录路径不得静默丢失；
- Finalize 失败可独立重试，不要求重新扫描。

### 3.3 场景 B：设备标定

Prepare Graph 完成设备识别、环境检查和参考帧采集；Main Graph 执行有限批次求解；Finalize Graph 验证并原子发布标定 Artifact。

### 3.4 场景 C：工业在线测量

按工件 ID、工位 ID 和时间窗口匹配多路输入；在超时、缺失和迟到情况下按工艺规则降级；结果和原始证据可关联审计。

### 3.5 场景 D：录制、回放和算法回归

现场按端口、事件和时间窗口录制；研发环境按原速、倍速、逐帧或指定 Frame ID 回放；同一数据同时运行旧图和新图并比较输出及性能。

### 3.6 场景 E：混合本地与远程计算

采集和预处理在本机完成；高算力节点通过独立进程或远程 GPU 主机执行；图编辑器必须显式显示 IPC/网络边界、序列化、压缩和带宽预算。

---

## 4. 产品形态与能力 Profile

### 4.1 交付组件

| 组件 | 说明 |
|---|---|
| Embedded Runtime | 嵌入业务应用，提供核心图运行、内存、调度、状态和 C++ API |
| Engine Service | 独立进程运行引擎，提供远程管理、插件隔离和多 Run 承载 |
| Node SDK | 节点接口、Descriptor、测试框架、基准工具和示例 |
| Plugin SDK | 动态库插件接口、进程插件协议和远程节点协议 |
| Web Studio | Run Plan/图编辑、发布、监控、录制、回放和调试 |
| CLI | 校验、发布、运行、回放、基准、诊断和 CI 集成 |

### 4.2 四个产品 Profile

#### Embedded Core Profile

- 五平台必选基线；
- 不强制依赖第三方组件或后台服务；
- 本地类/静态注册节点；
- 进程内 BufferHandle 零拷贝；
- 内置调度执行；
- Prepare/Main/Finalize/Cleanup。

#### Desktop IPC Profile

- Windows/macOS/Linux；
- 动态库插件、进程插件和本机 Engine Service；
- 基础复制式进程间传输；
- 可选高吞吐零拷贝进程间传输。

#### Basic Remote Profile

- 固定 Peer 的远程节点；
- 控制通道、流式数据通道、心跳、超时、取消和基于 Credit 的流控；
- 提供远程管理接口和事件订阅；
- 不依赖分布式路由组件。

#### Distributed Edge Profile

- 多 Engine、动态发现、Pub/Sub、路由、Store/Query；
- 以可选分布式传输扩展提供；
- 不改变图、Packet、状态和节点公共语义。

---

## 5. 产品边界与部署形态

### 5.1 逻辑平面

#### 数据面

负责 Packet、Buffer、队列、输入匹配、调度、节点执行、背压、状态读取和输出传播。数据面必须可以在不启动 Web Studio 和管理服务时运行。

#### 控制面

负责图定义、发布、部署、Run Plan、启停、配置事务、Operation、权限、审计和监控订阅。

#### 开发与诊断面

负责节点测试、图调试、录制回放、性能分析、故障注入和诊断包。生产环境可禁用侵入式调试。

### 5.2 部署形态

| 形态 | 描述 |
|---|---|
| 单进程嵌入 | 业务应用直接链接 Runtime，延迟最低 |
| 本机服务 | GUI 通过 IPC/RPC 访问 Engine Service，便于隔离与重启 |
| 边缘主机 | 引擎运行于工业 PC，浏览器远程访问 Web Studio |
| 混合图 | 高频节点本地，部分节点独立进程或远程执行 |
| 批处理 CLI | 加载 Run Plan 和数据集，完成后输出结果与报告 |

---

## 6. 核心领域模型

| 概念 | 定义 |
|---|---|
| Project | 图、Run Plan、插件引用、Deployment Profile、录制和权限的逻辑空间 |
| Graph Draft | 可编辑的阶段内数据流图 |
| Graph Revision | 校验并发布后的不可变图版本 |
| Run Plan | 组织 Prepare/Main/Finalize/Cleanup Phase 的版本化运行方案 |
| Phase | 一个拥有明确入口、退出条件、资源域和失败语义的图执行阶段 |
| Phase Binding | 跨阶段传递 Context、Artifact、Snapshot 或初始 Packet 的绑定 |
| Deployment Profile | 将抽象资源意图映射到具体机器、插件、端点、CPU 和存储的配置 |
| Deployment | Run Plan Revision 与目标 Engine/Profile 的绑定 |
| Run | 一次完整运行，拥有 Run ID、Phase 状态、Config Epoch 和产物 |
| Node Definition | 节点类型静态描述，包括端口、参数、状态、操作、并发和平台能力 |
| Node Instance | 图中节点类型的实例，拥有实例 ID、参数和 Execution Domain 引用 |
| Port | 类型化输入/输出端口 |
| Input Group | 同一节点内由若干端口和一个匹配策略构成的消费单元 |
| Matcher | 决定哪些输入组成 MatchBundle 的声明式或自定义逻辑 |
| MatchBundle | Matcher 选出的一组可被节点一次消费的输入 Packet |
| Activation | 由 MatchBundle 触发的一次节点执行请求，是调度的基本对象 |
| Edge | 端口连接及其队列、QoS、传输和背压策略 |
| Packet | Header、Metadata 和一个或多个 Payload View/BufferHandle |
| Stream Key | 会话、设备、工件、通道或分区标识 |
| Config Epoch | 一次已提交配置状态的单调递增版本 |
| Membership Epoch | 动态设备/分区成员变化的版本 |
| Barrier | Flush、暂停、检查点、配置切换、阶段切换的有序控制点 |
| Node State | 节点运行状态，分为 Run 内、可检查点、持久和 Keyed State |
| State Snapshot | 在一致性 Barrier 上冻结的版本化状态快照 |
| Artifact | 跨节点、跨阶段或跨 Run 使用的类型化不可变产物句柄 |
| PreparedRunContext | Prepare Phase 提交的不可变运行准备上下文 |
| Execution Domain | 拥有持久 Worker、Ready Queue、并发和 CPU Placement 的执行域 |
| Operation | 一次性命令，如清缓存、强制关键帧、触发导出或检查点 |
| Recording | 可索引、可回放的端口数据、控制事件和配置变更记录 |

---

## 7. Run Plan 与运行生命周期需求

### 7.1 Run Plan 基本要求

**FR-RUN-001（P0）Run Plan。** 系统必须以版本化 Run Plan 组织一个或多个 Phase，而不是仅发布一张孤立图。

**FR-RUN-002（P0）可选阶段。** Prepare、Main、Finalize、Cleanup 均可省略；允许 Main-only、Prepare→Main、Main→Finalize、Prepare→Finalize 等组合。

**FR-RUN-003（P0）有限控制流。** Run Plan v1 支持顺序、条件跳过、失败分支、重试、超时、取消和阶段间绑定；不支持任意脚本、无限循环和完整 BPMN。

**FR-RUN-004（P0）阶段状态。** 每个 Phase 至少具有：Created、Preparing、Ready、Running、Draining、Succeeded、Failed、Canceled、Skipped 状态；Run 聚合阶段结果形成最终状态。

**FR-RUN-005（P0）阶段审计。** 每次阶段进入、退出、重试、跳过、取消和失败必须记录时间、触发者、输入版本、产物和错误原因。

**FR-RUN-006（P1）阶段级资源配置。** 不同 Phase 可使用不同 Execution Domain、线程数、CPU Placement、内存预算和插件实例。

**FR-RUN-007（P1）异步 Finalize。** Main 完成并固化快照后，可释放采集设备和实时资源，由 Finalize 在后台继续运行。

**FR-RUN-008（P1）单独重跑阶段。** 在输入 Artifact 和 Snapshot 仍有效时，可单独重跑 Finalize 或 Cleanup，不要求重新执行 Main。

### 7.2 Prepare Phase

Prepare Graph 用于主处理开始前**跨节点、跨设备、数据驱动、可编排**的准备任务，例如：

- 设备发现、固件和能力检查；
- 标定版本选择；
- 多设备时钟同步；
- 暗场、参考帧、自动曝光和质量验证；
- 初始位姿、坐标系和工作空间建立；
- 模型、GPU、存储和网络资源预检；
- 根据设备清单展开受验证的子图模板；
- 生成 Main Graph 的解析参数和资源绑定。

Prepare Graph 不替代节点私有的 Configure、Prepare、InitializeState、Warmup 生命周期步骤。

**FR-PREP-001（P0）PreparedRunContext。** Prepare 成功必须生成不可变 PreparedRunContext，至少包含 Run ID、设备清单、资源绑定、标定 Artifact、解析参数、时钟映射、输出位置和准备报告。

**FR-PREP-002（P0）准备产物类型。** Prepare 输出可通过三种形式交给 Main：小型结构化 Run Context、大型 Artifact Handle、具有时间/匹配语义的初始 Packet。

**FR-PREP-003（P0）Prepare Commit。** Prepare 应支持 Prepare→Validate→Commit 语义；只有所有必要结果和 Main 可部署性均验证成功，才提交 PreparedRunContext。

**FR-PREP-004（P0）失败回滚。** Prepare 失败或取消时必须释放设备租约、临时文件、候选 Artifact、GPU/共享内存预留和其他副作用。

**FR-PREP-005（P1）模板展开。** Prepare 可输出设备/通道清单，由引擎按预先发布的模板展开 Main Graph；v1 不允许 Prepare 任意生成未经验证的可执行代码。

**FR-PREP-006（P0）无隐式递归。** Prepare Graph 的节点使用普通节点生命周期初始化，不自动为 Prepare Graph 再启动另一张 Prepare Graph。

### 7.3 Main Phase

Main Phase 承载实时流、有限批处理或单次执行。

**FR-MAIN-001（P0）三种模式。** Graph Instance 必须支持：

- `SingleShot`：一次输入集，一次或有限次输出；
- `FiniteBatch`：有限数据集，支持进度、取消、检查点和重试；
- `ContinuousStream`：长期运行，支持背压、暂停、排空和优雅停止。

**FR-MAIN-002（P0）Run 隔离。** 同一 Deployment 的不同 Run 必须拥有独立的状态命名空间、Config Epoch、录制、指标和输出清单。

**FR-MAIN-003（P0）Source Offset。** 可恢复 Source 必须暴露可检查点的 Offset/Frame Range；不可恢复 Source 必须明确其语义和风险。

### 7.4 Finalize Phase

Finalize 不是逐个调用节点结束方法的简单循环，而是 Main 停止后基于一致性状态和产物启动的一张独立图。

标准流程：

```text
停止接收新 Source
→ Drain 在途 Packet
→ 建立 Finalize Barrier
→ Prepare Freeze
→ Freeze/Commit 状态
→ 导出 Snapshot 与 Artifact
→ 启动 Finalize Graph
→ 原子提交最终结果
→ 释放剩余资源
```

**FR-FINAL-001（P0）一致性 Barrier。** 参与 Finalize 的节点必须在同一 Barrier、Graph Revision、Config Epoch、Membership Epoch 和 Source Range 上冻结状态。

**FR-FINAL-002（P0）两阶段冻结。** 引擎应先向参与者执行 PrepareFreeze，待全部 Ready 后统一 Freeze/Commit；任一失败则 Abort Preparation。

**FR-FINAL-003（P0）Artifact 协作。** 节点之间默认不直接访问彼此私有对象，而应导出类型化 Artifact 或 State Snapshot，由 Finalize Graph 消费。

**FR-FINAL-004（P0）大数据句柄。** 大型点云、关键帧和位姿图通过内存、共享内存、磁盘或对象存储 Handle 传递，不通过文本格式复制。

**FR-FINAL-005（P1）存活节点参与者。** 对不可序列化的 GPU/第三方对象，允许节点实例作为 Finalize 参与者存活并暴露受控 Operation；必须标记其重试、迁移和插件卸载限制。

**FR-FINAL-006（P0）结果细分。** Run 状态必须区分 Main 成功/失败与 Finalize 成功/失败，例如：`MainSucceededFinalizeFailed`。

**FR-FINAL-007（P1）幂等提交。** Finalize 最终结果发布应支持临时区→校验→原子提交，防止用户读取半成品。

### 7.5 Cleanup Phase

**FR-CLEAN-001（P0）补偿图。** 任意阶段失败、取消或强制中止时，可执行 Cleanup Graph，完成设备恢复、临时资源删除、租约释放和外部任务取消。

**FR-CLEAN-002（P0）不掩盖主错误。** Cleanup 失败必须单独记录，不得覆盖最初导致 Run 失败的根因。

**FR-CLEAN-003（P1）重复安全。** Cleanup 节点应支持幂等或声明不可重复；引擎必须据此决定重试策略。

### 7.6 Phase Binding

**FR-BIND-001（P0）跨阶段绑定。** Phase 间不使用普通实时 Edge，而使用显式 Binding，例如将 Prepare 输出的标定结果绑定到 Main 的运行上下文，将 Main 导出的位姿图绑定到 Finalize 的输入。

**FR-BIND-002（P0）绑定校验。** 发布 Run Plan 时检查类型、Schema、版本、生命周期、存储域和必选性。

**FR-BIND-003（P1）保留策略。** Artifact Binding 必须声明保留期限、可否跨 Run、是否加密、是否允许远程读取和失败清理策略。

---

## 8. 图建模、校验与版本需求

**FR-GRAPH-001（P0）多进多出。** 节点可声明 0..N 个输入和 0..M 个输出端口。

**FR-GRAPH-002（P0）类型化端口。** 端口具有稳定 ID、显示名、方向、数据类型、Schema 版本、形状、内存域和连接约束。

**FR-GRAPH-003（P0）Fan-out/Fan-in。** 一个输出可连接多个下游；输入是否允许多个上游由端口声明，并要求显式 Merge/Join/Any/Priority 语义。

**FR-GRAPH-004（P0）静态校验。** 发布前至少检查：

- 端口完整性和类型兼容；
- 必填参数和 Secret 引用；
- Input Group/Matcher 合法性；
- 插件、平台和协议能力；
- 循环合法性；
- 状态和 Artifact 版本；
- 队列、匹配缓存和内存预算；
- Execution Domain 与 CPU 策略可满足性；
- 跨进程/远程带宽和序列化边界；
- Phase Binding 完整性。

**FR-GRAPH-005（P0）不可变 Revision。** Graph Revision 和 Run Plan Revision 发布后不可原地修改；修改必须创建新版本。

**FR-GRAPH-006（P0）版本差异。** Web/CLI 支持节点、边、参数、Matcher、资源域、插件和 Binding 的语义 Diff。

**FR-GRAPH-007（P1）子图。** 一组节点可封装为版本化子图，暴露外部端口、参数、Operation 和资源需求。

**FR-GRAPH-008（P1）动态图模板。** 支持按设备、通道或分区列表展开预验证子图模板。

**FR-GRAPH-009（P1）动态成员。** 运行中设备加入/退出产生新的 Membership Epoch，并通过受控 Barrier 更新受影响图段。

**FR-GRAPH-010（P1）受控反馈环。** 支持包含 Delay/Initial Token、迭代上限、终止条件和超时的反馈边；禁止无界无延迟环。

**FR-GRAPH-011（P0）文本事实来源。** 图、Run Plan 和 Deployment Profile 以版本化 JSON/YAML 作为可审查事实来源；任何派生缓存不可替代文本定义。

**FR-GRAPH-012（P0）编译报告。** 输出执行边界、潜在复制、内存域转换、队列预算、单线程瓶颈、CPU 冲突、远程带宽和不可热更新项。

**FR-GRAPH-013（P1）安全切换。** 运行中拓扑变更通过新 Graph Revision、预加载、Barrier、Drain、状态迁移和路由原子切换完成；失败可回滚。

---

## 9. 节点模型与生命周期需求

### 9.1 Node Descriptor

**FR-NODE-001（P0）节点描述。** 每个节点类型必须提供：

- 全局唯一 Type ID；
- 语义版本和实现版本；
- 输入/输出端口；
- Input Group 和支持的 Matcher；
- 参数 Schema 与 Hot/Warm/Cold 属性；
- 状态类型、State Schema 和迁移能力；
- Operation；
- 并发模型和线程模型；
- CPU/GPU/内存/设备资源需求；
- 支持平台和插件形态；
- 可观察字段和调试能力；
- 安全权限需求。

**FR-NODE-002（P0）稳定 ID。** 端口、参数、状态字段、Operation 和 Artifact 类型必须使用稳定标识，不依赖 UI 显示名。

**FR-NODE-003（P0）语义版本。** 节点升级必须声明兼容范围、状态迁移器、配置迁移器和录制数据兼容性。

### 9.2 生命周期

标准生命周期：

```text
Create
→ Configure
→ Prepare
→ InitializeState / Restore
→ Warmup
→ Start
→ Process / AsyncComplete
→ Flush
→ Snapshot / ExportArtifact
→ Stop
→ Destroy
```

**FR-NODE-010（P0）Create。** 创建节点对象但不得开始消费业务数据。

**FR-NODE-011（P0）Configure。** 接收合并后的不可变节点配置快照，完成语法和语义校验。

**FR-NODE-012（P0）Prepare。** 申请私有资源、加载模型、创建内部对象；失败不得进入 Ready。

**FR-NODE-013（P0）InitializeState。** 图组装、资源解析和 Prepare 完成后，可从空状态、参数、Artifact、Checkpoint 或旧版本状态初始化。

**FR-NODE-014（P0）Warmup。** 节点可执行不产生正式业务输出的预热，并报告预计耗时和进度。

**FR-NODE-015（P0）Start/Stop。** Start 后方可接收业务 Activation；Stop 应区分 Graceful、Immediate 和 Abort。

**FR-NODE-016（P0）Flush。** 将内部窗口、聚合和编码尾部数据排出；不得默认承担长时间全局优化。

**FR-NODE-017（P0）异步节点。** 外部设备、GPU、IPC 和 RPC 节点可异步完成；引擎负责取消、超时、Buffer 生命周期和完成通知。

**FR-NODE-018（P1）生命周期超时。** Configure、Prepare、InitializeState、Warmup、Flush、Snapshot、Stop 均可配置超时与失败策略。

### 9.3 状态与并发声明

**FR-NODE-020（P0）状态分类。** 节点声明为无状态、Run 内状态、可检查点状态、持久状态、Keyed State 或 Finalize Cache。

**FR-NODE-021（P0）并发模型。** 节点至少可声明：

- Reentrant；
- InstanceSerial；
- KeySerial；
- MaxConcurrency(N)；
- DedicatedThread；
- ExternalAsync；
- GPUQueueBound。

**FR-NODE-022（P0）线程模型。** 节点必须声明 `engine_managed`、`node_managed` 或 `external_runtime`；无法控制内部线程时必须明确 CPU Placement 只保证入口线程。

**FR-NODE-023（P1）Thread Service。** 引擎提供受控线程创建服务，使节点可继承线程名、Execution Domain、CPU Placement、QoS、取消和指标。

### 9.4 Operation

**FR-OP-001（P0）一次性命令。** 清空缓存、强制关键帧、开始标定、导出当前点云、触发检查点等行为使用 Operation，不使用“设为 true 再复位”的参数模拟。

**FR-OP-002（P0）类型化参数和结果。** Operation 具有名称、参数 Schema、权限、幂等性、同步/异步模式和结果/Artifact 类型。

**FR-OP-003（P0）审计。** 记录调用者、Run、节点、参数摘要、开始/结束时间和结果。

---

## 10. 多输入匹配需求

### 10.1 决策原则

多输入匹配**不是图全局统一控制**。业务语义由节点类型和节点实例决定；引擎为每个多输入节点实例提供独立的输入协调能力。

一个节点可以拥有多个 Input Group，例如：

```text
stereo_pair: left + right       ExactKey(frame_id)
pose:        imu_pose           NearestTimestamp(±5 ms)
calibration: calibration        LatestBefore(timestamp)
control:     command            AnyInput
```

### 10.2 声明与职责

**FR-MATCH-001（P0）按 Input Group 配置。** Matcher 配置位于节点实例的 Input Group，而不是全图或 Edge 的单一全局策略。

**FR-MATCH-002（P0）节点类型约束。** 节点开发者声明支持的 Matcher、默认值和可配置范围；组图者为实例选择策略。

**FR-MATCH-003（P0）引擎职责。** 引擎统一负责端口队列、缓存上限、索引、Watermark、超时、迟到处理、背压、Epoch 隔离、Checkpoint 和指标。

**FR-MATCH-004（P0）节点职责。** 节点决定哪些 Packet 组成 MatchBundle，以及何时消费、保留或放弃候选数据。

### 10.3 内置 Matcher

**FR-MATCH-010（P0）ExactKey。** 按一个或多个 Metadata 字段精确匹配。

**FR-MATCH-011（P0）NearestTimestamp。** 按时间戳最近值匹配，支持容差和主触发端口。

**FR-MATCH-012（P0）ZipByOrder。** 按端口到达序号配对，仅适用于明确等速、无乱序流。

**FR-MATCH-013（P0）LatestValue / LatestBefore。** 使用当前最新值或目标时间之前最近值，适合标定、设备状态和控制参数。

**FR-MATCH-014（P0）WindowJoin。** 支持滚动/滑动/会话窗口和聚合触发。

**FR-MATCH-015（P0）AnyInput。** 任一输入到达即可触发，并标明触发端口。

**FR-MATCH-016（P0）BarrierAll。** 用于 Flush、检查点和阶段切换时等待所有必需端口到达 Barrier。

**FR-MATCH-017（P1）CustomMatcher。** 复杂节点可以实现自定义 Matcher，但只能通过引擎提供的受控访问接口操作引擎管理的队列。

### 10.4 匹配配置

每个 Input Group 至少支持：

- 必需、可选、Side Input 和 Event Input 端口；
- Key 字段或时间戳字段；
- 主触发端口；
- 容差、超时和最大乱序；
- 缺失、重复、迟到和超量策略；
- Packet 是否可参与多次匹配；
- 最大 Packet 数、字节数和时间跨度；
- Config/Membership Epoch 规则；
- Watermark 来源和推进规则。

**FR-MATCH-020（P0）缺失策略。** 至少支持 Wait、DropIncomplete、EmitPartial、UseDefault、FailRun。

**FR-MATCH-021（P0）迟到策略。** 至少支持 Drop、SideOutput、ReopenWindow（受限）、Fail。

**FR-MATCH-022（P0）Epoch 一致性。** 普通输入默认要求同一 Config Epoch；Side Input 可声明 LatestBefore 跨 Epoch 规则。

**FR-MATCH-023（P0）缓存预算。** 节点 Matcher 的自主配置必须服从 Node、Graph 和 Engine 三级资源上限。

**FR-MATCH-024（P0）可观察性。** Web/指标必须显示候选数、匹配成功率、等待时间、超时、迟到、丢弃和缓存字节数。

**FR-MATCH-025（P0）可检查点。** 自定义 Matcher 若影响确定性恢复，必须实现 Matcher State Snapshot/Restore。

### 10.5 图级约束

图级只负责：

- 时钟域和转换关系；
- 默认资源上限；
- Epoch 和 Barrier 基本规则；
- Source Watermark 能力；
- 全图缓存预算和安全阈值。

图级不得强迫所有节点使用相同匹配策略。

---

## 11. Packet、Buffer 与零拷贝需求

### 11.1 Packet 模型

```text
Packet
├── Header
├── Metadata
└── Payloads[]
    └── BufferView → BufferHandle
```

Header 至少包含：

- Packet ID；
- Run ID；
- Graph Revision；
- Phase ID；
- Config Epoch；
- Membership Epoch；
- Stream Key；
- Sequence / Frame ID；
- Event Time / Ingest Time；
- Schema ID / Version；
- Trace Context；
- Flags（Barrier、EOS、Partial、Replay 等）。

### 11.2 数据与生命周期

**FR-DATA-001（P0）不可变默认。** 已发布 Packet 的 Payload 默认只读。

**FR-DATA-002（P0）生命周期托管。** Buffer 生命周期由引擎在多线程环境下安全托管；异步节点不得持有已失效的数据引用。

**FR-DATA-003（P0）零拷贝 View。** 支持 Offset、Length、Shape、Stride、Plane、ROI 等 View，不复制底层数据。

**FR-DATA-004（P0）Fan-out。** 同进程一个输出发往多个只读下游时共享 BufferHandle，Payload 拷贝次数为 0。

**FR-DATA-005（P0）写租约。** 节点需要原地修改时申请独占 Writable Lease；无法独占则显式 Copy-on-Write 或失败。

**FR-DATA-006（P0）源端直接填充。** Source 优先从引擎 Buffer Pool 获取可写 Buffer，并直接填充，避免“设备缓冲→临时容器→引擎缓冲”的额外复制。

**FR-DATA-007（P0）多 Payload。** Packet 可携带多个 BufferView，例如图像平面、点云属性或图像+置信度。

**FR-DATA-008（P0）生命周期可诊断。** Debug 模式可追踪 Buffer 分配、引用、跨域、释放和持有超时。

### 11.3 Memory Domain

**FR-DATA-010（P0）内存域。** 至少定义：HostHeap、HostPinned（可选）、SharedMemory、MappedFile、ExternalDevice、RemoteBlob；GPU 域在后续版本增加。

**FR-DATA-011（P0）转换显式。** 内存域不兼容时必须插入显式 Transfer/Materialize 节点，或由图编译自动插入并在编译报告中展示。

**FR-DATA-012（P1）NUMA 元数据。** 桌面/服务器版本记录 Buffer 的 NUMA 节点或首次触碰位置，为后续 NUMA 感知的内存分配提供基础。

### 11.4 跨边界传输

**FR-DATA-020（P0）控制与 Payload 分离。** IPC/远程传输中的 Header/Metadata 与大 Payload 可使用不同通道或帧段。

**FR-DATA-021（P0）分块。** 远程大 Payload 支持分块、顺序号、校验、取消和基于 Credit 的流控。

**FR-DATA-022（P0）传输能力协商。** 双方协商可用方式：Inline Copy、Shared Memory、File/Artifact Handle、Compressed Stream 等。

**FR-DATA-023（P0）成本指标。** 统计 Payload 复制次数/字节、序列化字节、压缩耗时、共享内存映射、网络传输和内存域转换。

**FR-DATA-024（P0）不以管理接口传输大数据。** 管理接口仅承载控制和小型结构化信息；大帧使用数据通道或 Artifact。

### 11.5 Schema 与 Codec

**FR-DATA-030（P0）Schema Registry。** 数据类型使用稳定 Schema ID 和版本；节点声明兼容范围。

**FR-DATA-031（P0）进程内强类型。** C++ 本地节点优先使用类型安全的数据访问；不得为统一协议而强迫进程内 Payload 序列化。

**FR-DATA-032（P1）可插拔 Codec。** IPC/远程边界可按数据类型注册 Codec；Codec 版本进入 Recording 和协议协商。

---

## 12. 调度、队列、背压与执行域需求

### 12.1 调度执行

调度的基本对象不是图节点本身，而是由输入匹配产生的 Activation。每个 Activation 关联节点实例、MatchBundle、Config Epoch、Run、优先级和 Deadline。

**FR-SCHED-001（P0）Ready 驱动。** 仅当 Input Group 形成可消费 MatchBundle、生命周期允许且并发额度可用时，才产生 Activation。

**FR-SCHED-002（P0）统一调度语义。** Prepare、Main、Finalize、Cleanup 使用相同的调度语义，但可以使用不同 Execution Domain。

**FR-SCHED-003（P0）同步与异步。** 调度同时支持同步处理、外部异步完成和专用线程节点。

**FR-SCHED-004（P0）公平性。** 防止单个高产 Source 或长队列节点无限占用共享 Domain；支持按 Run、节点和优先级配额。

**FR-SCHED-005（P0）取消。** Run、Phase、节点和 Operation 取消可传播至排队任务、匹配缓存和异步调用。

**FR-SCHED-006（P0）阻塞声明。** 节点必须声明是否可能阻塞；阻塞 I/O 不得默认运行在低延迟 CPU Domain。

### 12.2 有界队列与背压

**FR-QUEUE-001（P0）所有 Edge 有界。** 可按 Packet 数、字节数和 Event Time 跨度限制。

**FR-QUEUE-002（P0）队列满策略。** 至少支持：

- Block；
- DropOldest；
- DropNewest；
- LatestOnly；
- Sample；
- Coalesce；
- SpillToDisk；
- Fail。

**FR-QUEUE-003（P0）场景默认。** 实时预览可 DropOldest/LatestOnly；核心原始数据默认 Block/Spill；控制与状态数据不得静默丢弃。

**FR-QUEUE-004（P0）背压传播。** 引擎应在可行范围内把下游压力传播至上游；无法背压的硬件 Source 必须配置丢弃、录盘或失败策略。

**FR-QUEUE-005（P0）Watermark 与 EOS。** 队列和 Matcher 支持 Watermark、End-of-Stream 和 Barrier 的有序传播。

**FR-QUEUE-006（P0）监控。** 显示队列深度、字节、等待时间、溢出、丢弃和背压持续时间。

### 12.3 Execution Domain

Execution Domain 是调度、持久 Worker、优先级和 CPU Placement 的基本单位，具备以下属性：

```text
ExecutionDomain
├── Persistent Workers
├── Ready Queue
├── Concurrency Limits
├── Scheduling/QoS
├── CPU Placement
├── Memory/NUMA Hints
├── Active Phases
└── Metrics
```

**FR-EXEC-001（P0）命名执行域。** 节点实例引用命名 Execution Domain；未指定时进入 Default Domain。

**FR-EXEC-002（P0）持久 Worker。** 需要 Restrict 绑核的 Domain 必须使用长期存活 Worker，不得每次执行前临时改线程亲和性。

**FR-EXEC-003（P0）独立队列。** Domain 拥有独立 Ready Queue、Worker 数和并发限额。

**FR-EXEC-004（P1）阶段激活。** Domain 可声明只在 Prepare/Main/Finalize/Cleanup 中激活；阶段切换时可重新分配释放的 CPU。

**FR-EXEC-005（P0）指标。** 至少显示 Worker 利用率、排队时延、执行时延、当前 CPU、迁移、降级和 Affinity 失败。

### 12.4 CPU Placement

CPU 配置分为图级“资源意图”和 Deployment Profile 中的“机器映射”。具体逻辑 CPU 编号不得作为节点类型的固定属性。

**FR-CPU-001（P0）拓扑发现。** 引擎发现当前进程允许的逻辑 CPU、物理 Core、SMT Sibling、NUMA Node 和平台可识别的 Core Class。

**FR-CPU-002（P0）放置模式。** 支持：

- `Automatic`：由系统调度；
- `Prefer`：优先使用指定 CPU/Core，但允许迁移；
- `Restrict`：只允许在解析后的 CPU Set 上运行。

**FR-CPU-003（P0）Selector。** 至少支持：

- 明确 Logical CPU ID；
- 物理 Core 数量；
- Performance/Efficiency Core（平台可识别时）；
- NUMA Node；
- 避开 SMT Sibling；
- 优先同一末级缓存；
- 包含/排除 CPU。

**FR-CPU-004（P0）失败策略。** 支持 Fail、DegradeToPrefer、IgnoreWithWarning。

**FR-CPU-005（P0）请求/解析/生效三态。** 记录 Requested、Resolved 和 Effective CPU Set，并报告差异原因。

**FR-CPU-006（P0）部署级配置。** 精确核号位于 Deployment Profile；Graph Revision 只引用 `capture_realtime` 等抽象 Domain。

**FR-CPU-007（P0）运行时变更。** CPU Placement 和 Worker 数变更属于 Warm/Cold 更新，必须通过 Barrier、停止派发、Drain、重绑和验证完成。

**FR-CPU-008（P0）内部线程。** 使用引擎 Thread Service 的节点可继承 Domain；node-managed/第三方线程池只保证入口线程，UI 必须显示保证范围。

**FR-CPU-009（P0）IPC/远程。** 进程插件由其宿主进程应用 CPU Policy；远程节点发送资源意图，由远端解析，不传本机核号。

**FR-CPU-010（P0）非实时声明。** 产品必须明确 CPU Affinity 不等于硬实时；调度优先级、内存、NUMA、中断、频率和热降频均会影响时延。

### 12.5 平台 CPU 能力

| 平台 | 产品承诺 |
|---|---|
| Windows | 支持 Prefer、Restrict、多处理器组与 CPU Set 适配，以及实际结果查询 |
| Linux | 支持 Prefer、Restrict、识别容器/cgroup 等系统 CPU 约束，以及实际 Affinity 查询 |
| Android | Best-effort；前台/设备策略可能动态撤销，必须支持运行时降级 |
| macOS | 不承诺精确核号硬绑定；映射为 Affinity Hint、QoS、并发与缓存局部性 |
| iOS | 不承诺精确绑核；使用 QoS、优先级和并发数表达意图 |

### 12.6 优先级与 QoS

**FR-QOS-001（P0）独立维度。** CPU Placement、调度优先级/QoS、宿主隔离和内存局部性是独立配置。

**FR-QOS-002（P0）权限安全。** 实时优先级或宿主级隔离需要额外权限时，应校验并降级，不得导致普通 SDK 擅自修改全机策略。

**FR-QOS-003（P1）Deadline Hint。** Activation 可携带 Deadline 作为软实时调度提示；超时后按节点策略继续、丢弃、降级或失败。

---

## 13. 配置、参数、Operation 与控制接口需求

### 13.1 统一配置原则

所有持久或低频配置都通过 Engine Control Plane 管理。Web Studio、CLI、RPC 客户端和嵌入式应用不得绕过引擎直接操作节点对象。

### 13.2 参数分类

| 类别 | 示例 | 生命周期 |
|---|---|---|
| Engine Config | 线程池、内存池、插件目录、日志、存储 | 通常 Engine 启动级 |
| Node Construction Config | 节点类型、插件版本、执行方式、端口模式 | Graph Revision / Cold |
| Initialization Config | 模型、标定、缓存、初始状态来源 | Prepare/InitializeState |
| Deployment Profile | 端点、路径、CPU、资源和环境覆盖 | Deployment |
| Run Config | scan_id、device、workpiece、输出目录 | 每次 Run |
| Runtime Config | 曝光、阈值、采样率、匹配容差 | Config Transaction |
| Operation | 清缓存、导出、强制关键帧 | 一次性命令 |
| Packet/Side Input | 每帧 ROI、位姿预测、温度 | 高频数据面 |

**FR-CONFIG-001（P0）语义分类。** 参数必须明确属于上述类别，不允许用 Runtime Config 模拟每帧数据或用布尔参数模拟命令。

**FR-CONFIG-002（P0）Schema。** 节点参数提供机器可读 Schema，包括类型、范围、单位、默认值、枚举、帮助、敏感性和更新模式。

**FR-CONFIG-003（P0）语义校验。** 节点可在 Schema 校验后执行跨字段和资源相关的二次校验。

### 13.3 Hot/Warm/Cold

**FR-CONFIG-010（P0）Hot。** 无需暂停节点，在立即、下一 Packet、下一 Frame、下一 Watermark 或指定 Barrier 生效。

**FR-CONFIG-011（P0）Warm。** 需要 PrepareUpdate、Barrier、Drain、Apply、Warmup、Resume。

**FR-CONFIG-012（P0）Cold。** 需要重建节点、插件或发布新 Graph Revision；引擎返回 `RequiresNewGraphRevision`。

### 13.4 配置事务

**FR-CONFIG-020（P0）原子事务。** 跨多个节点的 Runtime Config 更新支持 Validate→Prepare→Barrier→Commit；任一节点失败则全部 Abort。

**FR-CONFIG-021（P0）乐观并发。** 请求携带期望的 Config Epoch，不匹配时返回 Epoch Conflict，防止并发覆盖。

**FR-CONFIG-022（P0）Config Epoch。** 成功提交后生成新 Epoch；后续 Packet、Recording、指标和 Artifact 记录该 Epoch。

**FR-CONFIG-023（P0）生效边界。** 至少支持 Immediate（仅安全参数）、NextPacket、NextFrameBarrier、NextWatermark、NamedBarrier 和 Timestamp。

**FR-CONFIG-024（P0）来源追踪。** UI/API 显示参数当前值、默认值、Graph 值、Profile 值、Run 值、Runtime Override 和生效 Epoch。

### 13.5 覆盖优先级

```text
Node Type Default
→ Graph Revision
→ Deployment Profile
→ Run Config
→ Runtime Config Transaction
```

Secret 不以明文参与普通覆盖链，而通过 Secret Reference 解析。

### 13.6 接口形式

**FR-PROTO-001（P0）嵌入式 API。** C++ 类型化 API 是进程内权威接口。

**FR-PROTO-002（P0）文本配置。** 人工编辑和版本管理使用 JSON/YAML；格式带 `schemaVersion`。

**FR-PROTO-003（P0）内部协议。** Engine Service、进程插件和远程控制消息使用版本化协议定义；Embedded Core 不依赖特定序列化组件。

**FR-PROTO-004（P0）Web 管理接口。** 提供 Web 管理接口和实时事件推送；Web 管理能力可独立于 Embedded Core 交付。

**FR-PROTO-005（P1）可选 RPC 控制接口。** 可提供面向服务集成的 RPC 控制面接口，但不是 Embedded Core 的强制依赖；大 Payload 不默认走管理调用。

**FR-PROTO-006（P0）动态库边界。** 动态库插件接口保持二进制稳定，不依赖特定编译器、C++ 标准库实现、异常机制或第三方类型。

### 13.7 Control API

至少提供：

- Project/Graph/Run Plan 创建、校验、发布和 Diff；
- Deployment 创建与能力校验；
- Start/Pause/Resume/Drain/Stop/Cancel Run；
- 查询 Run、Phase、Node、Queue、Matcher、Domain 状态；
- Begin/Commit/Abort Config Transaction；
- Invoke/Watch Operation；
- Start/Stop Recording；
- Start/Control Replay；
- Subscribe Metrics/Events/Logs/Trace；
- 导出诊断包。

---

## 14. 状态、检查点与 Artifact 需求

### 14.1 状态命名空间

```text
Project
/ RunPlan Revision
/ Graph Revision
/ Deployment
/ Run
/ Phase
/ Node Instance
/ State Schema Version
/ Stream Key
```

**FR-STATE-001（P0）状态隔离。** 不同 Run、Phase 和 Node Instance 状态不得隐式共享。

**FR-STATE-002（P0）状态存储。** 至少支持内存和文件系统存储；数据库/对象存储通过扩展支持。

**FR-STATE-003（P0）版本。** 状态快照记录 Node Type、实现版本、Schema、Graph Revision、Epoch、Barrier 和 Source Offset。

### 14.2 Checkpoint

**FR-STATE-010（P0）一致性检查点。** 对支持恢复的路径，Barrier 必须协调 Source Offset、Matcher 缓存、节点状态和 Sink 状态。

**FR-STATE-011（P0）恢复能力声明。** 节点、Source 和 Sink 分别声明 None、AtMostOnce、AtLeastOnce、Transactional/Idempotent 能力。

**FR-STATE-012（P0）Exactly-Once 限制。** 只有完整路径全部满足事务或幂等条件时，Deployment 才能声明 Exactly-Once。

**FR-STATE-013（P0）状态迁移。** 节点升级时可注册版本化迁移器；无法迁移时发布校验必须阻止无提示恢复。

### 14.3 Artifact

**FR-ART-001（P0）类型化句柄。** Artifact 包含 Type、Schema Version、Producer、Run/Phase、Storage Domain、URI/Handle、Checksum、大小和保留策略。

**FR-ART-002（P0）不可变。** 已提交 Artifact 默认不可变；新结果产生新版本。

**FR-ART-003（P0）原子发布。** 大产物先写临时区，校验成功后原子注册到 Artifact Catalog。

**FR-ART-004（P0）引用计数与保留。** Run Plan Binding、Recording 和用户固定操作会增加保留引用；清理时不得删除仍被引用的 Artifact。

**FR-ART-005（P0）跨边界访问。** 远程 Artifact 使用授权 URI、短期凭据或受控流读取，不暴露本机绝对路径。

---

## 15. 插件、IPC 与远程节点需求

### 15.1 节点实现形态

| 形态 | 用途 |
|---|---|
| 本地 C++ 类 | 最低延迟、同进程、完全受信任 |
| 静态库注册 | 移动端和封闭产品基线 |
| 动态库插件 | 桌面平台可部署算法扩展 |
| 独立进程插件 | 崩溃隔离、依赖隔离、不同运行时 |
| 远程节点 | GPU 主机、边缘设备、云端算法服务 |

**FR-PLUGIN-001（P0）统一 Descriptor。** 不同实现形态使用相同节点语义和能力描述。

**FR-PLUGIN-002（P0）能力协商。** 加载/连接时协商协议、Schema、最大消息、共享内存、压缩、取消、Checkpoint、Operation 和线程能力。

**FR-PLUGIN-003（P0）边界显示。** 图编辑器显式显示进程、共享内存、网络、序列化和信任边界。

### 15.2 动态库插件

**FR-PLUGIN-010（P0）稳定二进制接口。** 插件提供版本化接口；公开插件接口不依赖特定编译器、C++ 标准库实现、异常机制或第三方类型。

**FR-PLUGIN-011（P0）生命周期所有权。** 内存分配和释放必须由同一模块或明确的分配接口完成。

**FR-PLUGIN-012（P0）兼容检查。** 加载前检查接口版本、平台、架构、编译模式、签名和依赖。

**FR-PLUGIN-013（P1）热升级限制。** 只有无存活对象、无 Buffer/State 引用且迁移完成时才能卸载旧动态库。

### 15.3 进程插件

**FR-IPC-001（P0）基础控制通道。** 使用平台本地进程间通道完成握手、配置、Operation、心跳、取消和错误传递。

**FR-IPC-002（P0）复制式基线。** 在不启用任何可选扩展时，进程插件必须可通过分块复制传输 Payload，保证功能完整。

**FR-IPC-003（P0）进程管理。** 插件宿主进程负责启动、退出检测、重启、资源限额、日志和 CPU Placement。

**FR-IPC-004（P1）可选零拷贝传输。** 桌面平台大数据进程间传输可启用可选零拷贝扩展；扩展类型不得出现在公共 API。

### 15.4 远程节点

**FR-REMOTE-001（P0）控制/数据双通道。** 控制通道负责生命周期和配置；数据通道负责 Packet Header、Metadata 和 Payload Chunk。

**FR-REMOTE-002（P0）固定 Peer 基线。** v1 支持明确 Endpoint 的点对点连接，不依赖分布式路由。

**FR-REMOTE-003（P0）流控。** 支持 Credit、最大在途字节、超时、取消、断线和重连会话判定。

**FR-REMOTE-004（P0）语义明确。** 断线重试不得隐式宣称 Exactly-Once；根据节点幂等和 Source 能力决定重发策略。

**FR-REMOTE-005（P0）传输加密。** 跨不可信网络时必须使用成熟 TLS 实现或受控安全网关；禁止使用自研密码学。

**FR-REMOTE-006（P1）可选分布式传输。** 当动态发现、路由、Pub/Sub、Store/Query 成为正式需求时，以可选扩展提供分布式传输；图模型不出现特定传输实现的专有概念。

### 15.5 可选扩展与供应链

**FR-DEP-001（P0）可关闭。** 关闭全部可选扩展后，五平台均必须可构建并运行基础图。

**FR-DEP-002（P0）API 隔离。** 公共头文件和插件接口不得暴露任何可选扩展的专有类型。

**FR-DEP-003（P0）供应链清单。** 每个 Profile 输出依赖、许可证、版本、哈希和 CVE 扫描结果。

---

## 16. 录制、回放与调试需求

### 16.1 Recording

**FR-REC-001（P0）选择性录制。** 用户可在节点端口、Edge、Phase 或全 Run 选择录制点。

**FR-REC-002（P0）录制级别。** 支持：

- Header only；
- Header + Metadata；
- 完整 Payload；
- Artifact Manifest；
- Config/Operation/Event/Log Timeline。

**FR-REC-003（P0）触发与过滤。** 支持按设备、Stream Key、Frame ID、时间、错误码、表达式、采样率和异常前后窗口过滤。

**FR-REC-004（P0）环形预录。** 支持保留异常前 N 秒和异常后 M 秒的数据。

**FR-REC-005（P0）资源控制。** 录制必须配置容量、写入带宽、压缩、加密、保留期和磁盘不足策略。

**FR-REC-006（P0）一致性元数据。** Recording 保存 Graph/Run Plan Revision、插件版本、Config/Membership Epoch、Schema、时钟映射和平台信息。

**FR-REC-007（P0）不阻塞实时主路。** 录制路径使用独立有界队列和执行域；当写盘跟不上时按明确策略降级或停止，不得无界占用内存。

### 16.2 Replay

**FR-REPLAY-001（P0）播放控制。** 支持原速、倍速、最快、暂停、逐帧、Seek、区间、循环和指定 Packet 注入。

**FR-REPLAY-002（P0）时间模式。** 支持保留原 Event Time、重映射到当前时间、虚拟时钟和确定性单步时钟。

**FR-REPLAY-003（P0）中间注入。** 可从 Source 或图中任一兼容输入端口开始回放。

**FR-REPLAY-004（P0）版本对比。** 同一 Recording 可运行多个 Graph Revision，比较输出 Hash、数值误差、点云距离、延迟、内存和拷贝。

**FR-REPLAY-005（P0）外部副作用隔离。** 回放模式默认禁止真实设备写入、生产 Sink 和不可逆 Operation，除非显式授权。

### 16.3 调试

**FR-DEBUG-001（P0）节点隔离。** Node Test Harness 可构造输入、配置、状态和期望输出，独立运行节点。

**FR-DEBUG-002（P1）断点。** 支持节点前、节点后、Edge、条件和 Packet ID 断点。

**FR-DEBUG-003（P1）单步。** 支持单 Packet、单 MatchBundle、单节点和单阶段单步。

**FR-DEBUG-004（P1）数据检查。** 显示 Header、Metadata、Matcher 候选和安全 Payload 预览；大数据采用采样、摘要或专用 Viewer。

**FR-DEBUG-005（P1）注入与替换。** 授权用户可丢弃、替换、复制或注入 Packet，并明确标记 Run 已进入调试污染状态。

**FR-DEBUG-006（P0）侵入性提示。** 断点、单步和数据修改会改变实时行为，生产环境默认禁用或限制为只读。

**FR-DEBUG-007（P0）最小复现。** 可从问题 Packet、相关配置和必要上游数据生成最小复现包。

---

## 17. 可观测性需求

### 17.1 指标

**FR-OBS-001（P0）Run/Phase。** 状态、持续时间、重试、失败、进度、配置版本和产物。

**FR-OBS-002（P0）Node。** 输入/输出速率、P50/P95/P99 执行时延、并发、错误、超时和状态大小。

**FR-OBS-003（P0）Edge/Matcher。** 队列深度/字节、等待、丢弃、背压、候选、匹配成功率、超时和迟到。

**FR-OBS-004（P0）Memory。** Pool 使用、分配失败、Payload 拷贝字节、COW、共享内存、Artifact 和 Recording 带宽。

**FR-OBS-005（P0）Execution Domain。** Worker、CPU、Affinity、迁移、队列等待、利用率、QoS 和降级。

**FR-OBS-006（P0）Transport。** RTT、带宽、序列化、压缩、在途字节、重连和错误。

### 17.2 日志、追踪与事件

**FR-OBS-010（P0）结构化日志。** 日志至少包含 Run、Phase、Graph、Node、Packet/Trace、Epoch 和错误码上下文。

**FR-OBS-011（P0）Trace。** Packet 可携带 Trace Context；跨进程/远程边界延续链路。

**FR-OBS-012（P0）事件流。** 运行状态、告警、配置变更、Operation、插件崩溃、CPU 降级和磁盘压力通过统一事件通道发布。

**FR-OBS-013（P0）采样。** 对高频 Packet Trace 提供采样和限流，避免监控反向拖垮数据面。

**FR-OBS-014（P0）诊断包。** 一键导出版本、配置、拓扑、指标、日志、系统信息和可选问题数据；敏感信息按策略脱敏。

---

## 18. Web Studio 产品需求

### 18.1 工作空间

**FR-WEB-001（P0）项目空间。** 管理 Run Plan、Graph、Deployment Profile、插件、录制、Artifact 和权限。

**FR-WEB-002（P0）本机/远程。** Windows/macOS/Linux 可本机访问；所有平台均可由远程浏览器访问 Engine Service。

### 18.2 Run Plan 编辑器

**FR-WEB-010（P0）阶段视图。** 以 Prepare/Main/Finalize/Cleanup 标签或流程视图展示阶段及转移策略。

**FR-WEB-011（P0）Phase Binding。** 可视化配置 Context、Artifact、Snapshot 和初始 Packet 绑定，并实时校验类型。

**FR-WEB-012（P0）策略配置。** 支持阶段超时、重试、跳过条件、异步 Finalize 和 Cleanup 规则。

### 18.3 图编辑器

**FR-WEB-020（P0）组图。** 节点拖拽、端口连线、子图、自动布局、搜索和版本选择。

**FR-WEB-021（P0）Input Group 编辑。** 节点面板展示 Input Group、Matcher、Key、容差、超时、缺失和缓存策略。

**FR-WEB-022（P0）边界可见。** 以明确样式展示进程、共享内存、网络、序列化和 Memory Domain 转换。

**FR-WEB-023（P0）资源检查。** 发布前显示队列内存、带宽、CPU Domain 冲突、插件能力和平台降级。

### 18.4 Deployment Profile 与 CPU 视图

**FR-WEB-030（P0）资源域映射。** 将 Graph 中命名 Execution Domain 映射到机器 CPU、Worker、QoS、NUMA 和失败策略。

**FR-WEB-031（P0）CPU 拓扑图。** 展示 Logical CPU、Physical Core、SMT、NUMA、P/E Core（可用时）和当前占用。

**FR-WEB-032（P0）三态反馈。** 显示 Requested/Resolved/Effective Policy 和降级原因。

### 18.5 发布与运行

**FR-WEB-040（P0）发布流程。** Draft→Validate→Publish→Deploy→Start，步骤和错误可追踪。

**FR-WEB-041（P0）运行控制。** Start、Pause、Resume、Drain、Stop、Cancel、Retry Phase 和 Rollback。

**FR-WEB-042（P0）状态总览。** 同时展示 Run Plan 阶段、图节点状态、Edge 速率和关键告警。

### 18.6 节点与图监控

**FR-WEB-050（P0）图上指标。** 节点显示状态和时延；Edge 显示吞吐、队列、背压和丢弃。

**FR-WEB-051（P0）节点检查器。** 参数来源、状态摘要、Matcher 缓存、Operation、日志、Trace 和资源占用。

**FR-WEB-052（P0）Execution Domain 检查器。** Worker、CPU、Affinity、队列、迁移和 Phase 资源变化。

### 18.7 录制、回放与调试 UI

**FR-WEB-060（P0）录制策略。** 图上勾选录制点，配置级别、过滤、环形窗口、容量和加密。

**FR-WEB-061（P0）时间线。** 展示 Packet、错误、Barrier、Config Epoch、阶段切换和 Operation。

**FR-WEB-062（P1）调试器。** 断点、单步、注入、Payload Viewer 和版本比较。

### 18.8 Web 性能与安全

**FR-WEB-070（P0）数据降采样。** Web 指标和日志采用聚合、分页和采样，不把每帧事件推给浏览器。

**FR-WEB-071（P0）断线恢复。** 浏览器断线后可重新同步 Run 快照和增量事件，不影响引擎执行。

**FR-WEB-072（P0）权限。** 只读、操作、配置、发布、调试和管理员权限分离。

---

## 19. C++ SDK 使用要求

面向应用集成开发者和节点开发者，SDK 需满足：

- 公共 API 基线为 C++17；
- 不强制使用 C++ 异常即可完成错误处理；
- 公开类型不暴露第三方组件类型；
- 对象生命周期和所有权明确；
- 同步和异步 API 并存；
- 允许接入自定义内存分配、日志和平台服务；
- 嵌入式公共 API 与动态插件接口分别版本化。

SDK 至少覆盖以下能力：Engine 创建与配置、Graph 与 Run Plan 的构建与仓库管理、Deployment 管理、Run 控制、配置事务、Operation 调用、Recording 与 Replay 控制、指标与事件订阅，以及 Node SDK 和 Plugin SDK。

---

## 20. 安全、权限与治理需求

**FR-SEC-001（P0）认证。** 远程控制面必须认证；支持本地信任模式和企业身份集成。

**FR-SEC-002（P0）授权。** Project、Graph、Run、配置、Operation、Recording、Debug 和 Artifact 使用细粒度权限。

**FR-SEC-003（P0）TLS。** 非可信网络上的管理接口、RPC 和数据通道必须使用 TLS 或由可信网关终止。

**FR-SEC-004（P0）Secret。** 图和日志只保存 Secret Reference，不保存明文密钥；Secret 解析可对接平台密钥库或外部密钥管理服务。

**FR-SEC-005（P0）插件签名。** 生产 Deployment 可要求动态库、插件宿主包和远程节点镜像签名及允许列表。

**FR-SEC-006（P0）信任级别。** 本地类/动态库视为进程内高信任；不可信插件必须使用进程或远程隔离。

**FR-SEC-007（P0）审计。** 发布、回滚、启停、配置、Operation、调试、数据导出和权限变更均记录审计日志。

**FR-SEC-008（P0）Recording 安全。** 支持录制数据加密、脱敏、访问控制、保留和安全删除策略。

**FR-SEC-009（P0）资源限制。** 插件宿主进程和远程会话支持内存、CPU、磁盘、带宽、并发和超时限额。

**FR-SEC-010（P1）安全模式。** 生产可禁用动态加载、侵入式调试、任意文件 URI 和未签名插件。

---

## 21. 五平台能力矩阵

| 能力 | Windows | macOS | Linux | Android | iOS |
|---|---:|---:|---:|---:|---:|
| Embedded Core | 完整 | 完整 | 完整 | 完整 | 完整 |
| 本地 C++ 类 | 完整 | 完整 | 完整 | 完整 | 完整 |
| 静态库节点 | 完整 | 完整 | 完整 | 完整 | 主要方式 |
| 动态库插件目录 | 完整 | 完整 | 完整 | 受打包/策略限制 | 不作为统一承诺 |
| 独立进程插件 | 完整 | 完整 | 完整 | 条件支持 | 受系统模型限制 |
| 基础复制式 IPC | 完整 | 完整 | 完整 | 条件支持 | 非基线 |
| 零拷贝 IPC（可选扩展） | 可选 | 可选 | 可选 | 不作为生产基线 | 不支持基线 |
| 固定 Peer 远程节点 | 完整 | 完整 | 完整 | 完整 | 完整 |
| 分布式传输（可选扩展） | 后续可选 | 后续可选 | 后续可选 | 需单独验证 | 需单独验证 |
| 本机 Web 管理服务 | 完整 | 完整 | 完整 | 可选/调试 | 非默认 |
| 远程 Web Studio | 完整 | 完整 | 完整 | 完整 | 完整 |
| 精确 CPU Restrict | 支持 | 不承诺 | 支持 | Best-effort | 不承诺 |
| QoS/Prefer | 支持 | 支持 | 支持 | 支持 | 支持 |

### 21.1 平台交付要求

- 每个平台提供最小示例、构建说明、ABI/架构支持列表和能力查询 API；
- 同一 Graph/Run Plan 在能力不足平台部署时必须在启动前报告错误或明确降级；
- 移动端不强制携带 Web 管理服务、动态加载或任何可选扩展；
- iOS 以静态注册、本地类和远程节点为基线；
- Android 与 iOS（真机及模拟器）均纳入持续集成验证；
- 平台差异不得通过静默忽略配置来掩盖。

---

## 22. 非功能需求

### 22.1 轻量化与依赖

**NFR-LIGHT-001（P0）核心依赖。** Embedded Core 不强制依赖第三方 IPC、任务调度、分布式传输、RPC/序列化、HTTP 服务或数据库组件。

**NFR-LIGHT-002（P0）可裁剪。** Recording、Replay、Web、IPC、Remote、Debug 和可选扩展可按构建选项裁剪。

**NFR-LIGHT-003（P0）构建链。** Core 构建仅需 C++17 工具链，不要求额外语言运行时、包管理器或外部代码生成器；Web UI 可作为独立产物构建。

**NFR-LIGHT-004（P1）体积目标。** x86_64 Release Embedded Core 对最终二进制的增量目标不超过 8 MiB（不含符号、C++ Runtime 和可选模块），以实际工具链校准。

**NFR-LIGHT-005（P1）空闲资源。** 无图运行时 Core 空闲常驻内存目标不超过 32 MiB；Engine Service/Web Profile 单独设定预算。

### 22.2 性能

**NFR-PERF-001（P0）零拷贝。** 同一 Host Memory Domain 的只读 Fan-out Payload 拷贝次数为 0。

**NFR-PERF-002（P0）参考吞吐。** 在约定参考桌面硬件上，8 路 × 4 MiB × 30 FPS 的只读转发图持续运行，总输入约 960 MiB/s，不出现无界内存增长。

**NFR-PERF-003（P1）调度开销。** 预热后、本地空操作单跳调度 P99 初始目标 ≤ 200 μs；最终阈值由参考硬件基准校准。

**NFR-PERF-004（P0）指标成本。** 默认指标采集不得使主路径吞吐下降超过 5%；Full Trace 属于显式诊断模式。

**NFR-PERF-005（P0）CPU Placement。** Restrict Domain 的 Worker 不得被普通共享 Domain 复用。

### 22.3 稳定性

**NFR-STAB-001（P0）长稳。** 代表性实时图连续运行 72 小时无持续性内存、句柄或线程增长。

**NFR-STAB-002（P0）故障隔离。** 进程插件崩溃不得导致 Engine 主进程内存破坏；按策略重启、旁路或失败 Run。

**NFR-STAB-003（P0）有界资源。** 所有队列、Matcher、录制、重试和待完成异步请求必须有上限。

**NFR-STAB-004（P0）优雅停止。** 正常 Stop 能完成 Drain、Snapshot/Artifact 和阶段转移；超时后可升级为 Immediate/Abort。

### 22.4 可重复性

**NFR-DET-001（P0）版本固定。** Recording/Run Report 固定图、插件、配置、Schema、平台和随机种子信息。

**NFR-DET-002（P0）顺序可解释。** 在允许并发时，结果若非确定性，节点必须声明并提供比较容差。

**NFR-DET-003（P1）虚拟时钟。** Replay 可使用虚拟时间和确定性 Barrier 推进。

### 22.5 兼容性

**NFR-COMP-001（P0）C++17。** 所有公共 C++ API 基线为 C++17。

**NFR-COMP-002（P0）插件 ABI。** 插件 ABI 版本独立于 SDK 语义版本，可并行支持至少两个相邻 ABI 版本或提供明确迁移工具。

**NFR-COMP-003（P0）向后读取。** 新版本至少能读取上一主要版本的 Graph/Run Plan/Recording 元数据，或提供迁移工具。

### 22.6 Web 与可用性

**NFR-WEB-001（P0）监控延迟。** 默认 Web 状态刷新目标 ≤ 2 秒；告警事件目标 ≤ 1 秒，网络条件允许时。

**NFR-WEB-002（P0）大图。** 500 节点规模下支持分层、搜索、折叠和虚拟化渲染。

**NFR-WEB-003（P0）无 Web 依赖。** Web Studio 不可成为 Runtime 启动或数据面运行的前置条件。

### 22.7 质量保障

**NFR-MAINT-001（P0）依赖边界。** 第三方组件只能出现在可选扩展或可选 Profile 内。

**NFR-MAINT-002（P0）测试。** Core 具备单元、并发、故障注入、长稳、跨平台和性能回归测试。

**NFR-MAINT-003（P0）缺陷检测。** 在平台允许时，持续执行内存错误、未定义行为和数据竞争检测，以及静态分析和 ABI 兼容检查。

---

## 23. 关键端到端流程

### 23.1 设计、发布与运行

```text
创建 Run Plan Draft
→ 编辑各 Phase Graph
→ 配置 Binding、Matcher 和 Execution Domain
→ 选择 Deployment Profile
→ 静态校验与资源规划
→ 发布不可变 Revision
→ 部署并预加载插件
→ 创建 Run
→ 执行 Prepare
→ 初始化/启动 Main
→ Stop/Drain/Snapshot
→ 执行 Finalize
→ 提交结果
→ Completed 或 Cleanup
```

### 23.2 Hot 配置更新

```text
客户端读取 Config Epoch 12
→ 提交多节点 Patch，expected=12
→ Schema/语义校验
→ 节点 PrepareUpdate
→ NextFrame Barrier
→ 原子 Commit
→ Epoch 13
→ 新 Packet 标记 Epoch 13
```

### 23.3 Warm CPU Placement 更新

```text
提交 Domain Update
→ 校验目标 CPU 与权限
→ 建立 Barrier
→ 停止新 Activation 派发
→ Drain Domain
→ 重绑持久 Worker
→ 查询 Effective CPU Set
→ 成功恢复或按 fallback 降级/回滚
```

### 23.4 多节点 Finalize

```text
Main Source Stop
→ Drain 到 Frame 10000
→ Barrier B123
→ 所有参与节点 PrepareFreeze
→ 统一 Freeze
→ 导出 keyframes / pose_graph / local_map
→ Finalize Graph 运行
→ 临时结果校验
→ 原子发布 FinalModel Artifact
```

### 23.5 录制回放

```text
现场触发异常
→ 保留前 30 秒 + 后 10 秒
→ 写入版本/配置/事件
→ 导出 Recording
→ 研发加载同版本或新版本图
→ 虚拟时钟逐帧回放
→ 比较输出与性能
```

---

## 24. 验收标准

### 24.1 P0 功能验收

1. 五平台在全部可选扩展关闭时，能够编译 Embedded Core 并运行基础多进多出图。
2. 同一节点 SDK 能在 SingleShot、FiniteBatch 和 ContinuousStream 中运行。
3. Run Plan 能完成 Prepare→Main→Finalize→Cleanup 的成功、失败和取消路径。
4. Prepare Graph 能提交 PreparedRunContext，并在失败时回滚副作用。
5. Finalize 能在同一 Barrier 上冻结至少 3 个有状态节点，导出 Artifact 并由结束图协作处理。
6. 一个节点可配置至少 3 个不同 Input Group，并同时使用 ExactKey、NearestTimestamp 和 LatestBefore。
7. 自定义 Matcher 的队列、缓存和状态仍由引擎管理并可检查点。
8. 同进程一份 4 MiB Payload Fan-out 到 4 个只读节点，Payload 拷贝为 0。
9. 所有 Edge 和 Matcher 均有界，达到上限时按配置执行背压/丢弃/Spill。
10. Runtime Config 事务支持跨节点原子更新、Epoch Conflict 和 Hot/Warm/Cold 分类。
11. 状态快照包含 Graph、Epoch、Barrier 和 Source Range，并能恢复代表性批处理 Run。
12. 动态插件接口不暴露编译器/标准库相关类型、异常或第三方类型；Windows/macOS/Linux 完成加载与兼容检查。
13. 基础进程插件在未启用可选零拷贝扩展时，可通过复制式 IPC 完成功能和故障隔离。
14. 固定 Peer 远程节点支持流控、取消、超时和断线错误语义。
15. Windows/Linux Restrict Domain 可绑定指定 CPU 并查询 Effective CPU Set。
16. macOS/iOS/Android 对不可满足的绑核请求给出明确降级结果。
17. Recording 可按异常窗口记录完整 Payload；Replay 可逐帧和从中间端口注入。
18. Web Studio 可编辑 Run Plan、Input Group、Deployment Profile，并监控 Phase、Node、Edge 和 Domain。
19. 所有发布、配置、Operation、Debug 和数据导出有权限和审计记录。
20. 代表性实时图通过 72 小时长稳测试。

### 24.2 性能验收

- 参考吞吐图达到约 960 MiB/s 输入目标；
- 进程内只读主路径无 Payload 复制；
- 内存峰值符合静态预算，压力下无无界增长；
- Web/指标开启时性能下降不超过约定阈值；
- Restrict Domain 的 P99 抖动相对 Automatic 有可测改善或至少不恶化，若无改善需分析原因。

### 24.3 可选扩展准入标准

任何可选扩展进入生产前必须满足：

- 在其目标平台完成构建、打包和许可证审查；
- 通过进程崩溃、异常退出、版本并存和资源清理测试；
- 相对基线能力有可度量的收益（如大帧一对多传输性能）；
- 可完全关闭，且不影响 Core 公共 API 和插件 ABI；
- 不改变 Execution Domain、取消、背压和状态语义；
- 扩展专有概念不泄漏到图公共模型；
- 版本升级回归和回退方案明确。

---

## 25. 版本范围与里程碑

### 里程碑 A：核心语义与五平台贯通

- Graph/Node/Port/Packet/BufferHandle；
- 调度执行和基本 Execution Domain；
- Input Group 与内置 Matcher；
- SingleShot/Batch/Stream；
- Run Plan、Prepare/Main/Finalize/Cleanup；
- 配置事务和 Config Epoch；
- 内存/文件状态存储；
- 本地类和静态注册；
- C++ API、CLI 校验；
- 五平台持续集成。

### 里程碑 B：首个三维扫描可用版本

- 动态库插件；
- 基础进程插件与复制式 IPC；
- Recording/Replay；
- Web Studio 组图、发布和监控；
- Windows/Linux CPU Restrict，Apple/移动降级；
- 状态快照和 Finalize Artifact；
- 安全、审计、诊断包；
- 72 小时长稳与参考吞吐基准。

### 里程碑 C：高性能 IPC 与高级调试

- 可选零拷贝 IPC（通过准入后）；
- 断点、单步、数据注入；
- Warm 拓扑/Domain 更新；
- 动态设备模板和 Membership Epoch；
- 远程固定 Peer 数据通道；
- 影子运行和版本比较。

### 里程碑 D：分布式与高级内存域

- 可选分布式传输（需求触发后）；
- 多 Engine 管理；
- GPU Memory Domain 及主流 GPU 计算接口适配；
- NUMA 感知的内存分配；
- 分布式 Artifact Store；
- 更强沙箱和资源编排。

---

## 26. 风险与应对

| 风险 | 影响 | 应对 |
|---|---|---|
| 产品范围膨胀为通用工作流平台 | 延期、复杂度失控 | Run Plan v1 仅支持有限阶段控制流 |
| 调度质量不足 | 死锁、尾延迟、长稳问题 | 从简单有界模型开始，强化并发检测与故障注入测试 |
| 零拷贝生命周期错误 | 数据被提前释放或污染 | 不可变默认、托管句柄、写租约、Debug 引用追踪 |
| 自定义 Matcher 破坏资源上限 | 内存失控 | 受控访问接口、统一预算和强制 Snapshot 契约 |
| Finalize 状态不一致 | 最终模型错误 | 全局 Barrier、两阶段冻结、Source Range 校验 |
| 配置更新产生混合语义 | 数据错误 | Config Epoch、原子事务和 Input Group Epoch 规则 |
| CPU 绑核被误认为硬实时 | 错误承诺 | 明确能力矩阵、Effective Policy 和完整性能指标 |
| 节点内部线程绕过 Domain | 绑核失效 | Thread Service、线程模型声明和 UI 警告 |
| 外部组件锁定 | 平台/升级受限 | 可选扩展隔离、默认关闭、公共 API 零泄漏 |
| 远程协议维护成本 | 兼容与安全风险 | 协议范围最小化、协议版本化、加密采用成熟实现 |
| Web/监控拖累数据面 | 实时抖动 | 独立队列、采样、聚合和可关闭 Profile |
| 移动平台能力差异 | 图不可部署 | 编译期/部署期能力校验和明确降级 |

---

## 27. 成功指标

- 新扫描/标定流程中，可复用节点比例 ≥ 70%；
- 现场问题通过 Recording 成功复现率 ≥ 80%；
- 因隐式多输入匹配导致的同步缺陷显著下降；
- 进程内主路径 Payload 拷贝字节相较旧架构下降 ≥ 80%；
- 图和参数变更无需修改主应用代码的比例 ≥ 80%；
- 关键 Run 失败均可定位到 Phase、Node、Edge、Matcher 或 Resource Domain；
- 可选扩展关闭时五平台 Core 构建保持通过；
- 生产部署中不存在未声明的无界队列或缓存。

---

## 28. 文档结论

FlowEngine 的核心竞争力建立在以下自有语义上：

- Node Graph 与 Run Plan 的分层；
- 每节点 Input Group 的多输入匹配；
- Packet/BufferHandle 的大数据生命周期；
- 有界队列、背压和 Activation 调度；
- Config Epoch 与受控动态变更；
- State/Checkpoint/Artifact；
- Prepare 与 Finalize 的跨节点协作；
- Execution Domain 与跨平台 CPU Placement；
- Recording/Replay/Debug；
- 稳定插件 ABI 和可替换传输。

外部组件只作为可替换的可选扩展存在；核心 SDK 始终保持 C++17、轻量、五平台可构建和公共语义自主可控。
