# 里程碑 D 实施计划：高级内存域、Artifact Store、多 Engine 与沙箱

- 依据：`docs/prd.md` §25 里程碑 D、§24.3 可选扩展准入；A–C 计划中推迟的项
- 前置：里程碑 C（C1–C13）与修复 PR #42–#50 已合入 `main`（f1cba23）
- 原则：D1–D16 每个切片单独 PR，合并后 `main` 可编译、测试全绿；后续切片不得要求回改前序公共语义（除非在 PR 中写明理由）

## 起点（2026-10-14 盘点）

| 项 | 现状 | 证据 |
|---|---|---|
| 内存域转换（FR-DATA-011） | 只报错，不插入 | `src/graph.cpp:105-108` |
| GPU 域 | 枚举无 GPU 值；`GpuQueueBound` 仅声明 | `include/flowengine/buffer.h:28-35`、`node.h:165` |
| NUMA | CPU 拓扑识别 NUMA；Buffer 无 NUMA 元数据，分配器无节点参数 | `cpu.h:122`、`allocator.h` |
| Artifact Catalog | 仅内存，重启丢失；本地路径或 `memory://`；不跨进程/远程边界；无 Control API | `src/internal/artifact_catalog.h`、`src/artifact.cpp:186` |
| 多 Engine | 一个 service 一个 Engine；Studio 与 service 同源 | `control/control.h:5`、`docs/web-studio.md:4` |
| 认证 | 已有 Bearer token 与角色权限 | `src/control/access.cpp`、`tools/service/main.cpp:79` |
| 沙箱 | 仅内存/CPU 时间限额（rlimit / Job Object）；无命名空间、seccomp、签名校验；macOS 不强制 RLIMIT_AS | `src/platform/process.h:17-23`、`process_posix.cpp:105` |
| 分布式传输 | 无；固定 Peer 点对点 | `remote_node.h:8` |
| 遗留 | FR-PREP-005 未做；repro 修订号只在进程内映射（录制格式当前 1.4） | `docs/membership.md:94`、`recording/reader.h:35` |

## 范围

**做**：遗留（FR-PREP-005、录制格式 1.5）；显式内存域转换；NUMA 元数据与 NUMA 感知分配；GPU Memory Domain 内核与 Metal/CUDA 后端；Artifact Catalog 持久化、保留策略、跨边界与跨 Engine 访问；多 Engine 管理与 Studio 多主机视图；资源限额补全与资源编排、OS 沙箱、插件签名。

**不做**：

| 项 | 理由 |
|---|---|
| 可选分布式传输（动态发现、Pub/Sub、路由，FR-REMOTE-006） | PRD 为"需求触发后"，当前无触发需求；D9 静态清单满足多 Engine 管理。传输接缝（C1 `Transport`）保留 |
| Vulkan / OpenCL 后端 | "主流"先覆盖 Metal 与 CUDA；D6 后端接口允许后续增加 |
| 代码内 TLS、录制加密 | 沿用 C：需要密码学依赖 |
| 图段级热切换、受控反馈环、YAML、企业身份 | 同 C，未排期 |
| 72 h 长稳、参考吞吐正式运行 | 工具已有；需要用户提供参考硬件（见"凭据与外部依赖"） |

## 交付批次

| 批次 | 切片 | 说明 |
|---|---|---|
| D-debt | D1–D2 | 清理 C 遗留 |
| D-mem | D3–D6 | 零第三方依赖，全平台可测 |
| D-artifact | D7–D8 | |
| D-fleet | D9–D11 | D11 依赖 D8、D9 |
| D-sandbox | D12–D14 | |
| D-gpu | D15–D16 | 依赖 D6；默认关闭，需特定硬件 |

每个批次可单独发布，后续批次卡住不影响已发布的批次。

## 工程约定（沿用 C，新增如下）

- 构建开关：

  | 开关 | 默认 | 切片 |
  |---|---|---|
  | `FE_WITH_GPU_METAL` | 全部 OFF | D15 |
  | `FE_WITH_GPU_CUDA` | 全部 OFF | D16 |
  | `FE_WITH_SANDBOX` | 全部 OFF | D13 |

  通过 §24.3 准入后才改默认值；准入报告沿用 `docs/shm-ipc-admission.md` 的结构。NUMA 不设开关（运行时策略，平台不支持时明确降级）；多 Engine 管理在 `FE_WITH_SERVICE` 内；Artifact Store 属于 Core。
- 零第三方依赖不变：NUMA 用裸 syscall（`mbind`、`get_mempolicy`），不依赖 libnuma；seccomp 手写 BPF，不依赖 libseccomp；Metal 在纯 C++ 中经 Objective-C runtime（`objc_msgSend`）调用，不引入 `.mm`、不引入 metal-cpp；CUDA 运行时动态加载 driver API，构建期不需要 CUDA SDK。
- 平台私有 API 仍只出现在 `src/platform/`；GPU 后端放在各自扩展目录。
- 公共头与插件 ABI 只用不透明句柄，不出现厂商类型（FR-DEP-002）；CI 公共头扫描覆盖新目录。
- 格式与协议改动一律 minor 升级，旧读者跳过未知 op/消息（同 C10）。
- Git：分支 `d<N>-<slug>`；子 agent 合并前执行 `/waza:check` 并修复发现；主会话以 merge commit 合入；提交与 PR 不含 AI 署名。
- CI 仍受计费阻塞：本地验证后合并并记录；Linux/Windows/Android/iOS 未验证项在每个 PR 中列明。

## 切片

| # | 内容 | 验收 | 依赖 |
|---|---|---|---|
| D1 | Prepare 输出设备/通道清单 → 引擎按已发布模板展开 Main（复用 C10 展开与 Membership Epoch）；清单经 Schema 校验，不接受可执行内容 | FR-PREP-005 | — |
| D2 | 录制格式 1.5：控制会话、录制修订号、实例 epoch 写入录制元数据；`debug.repro` 改为从录制读取修订号（替代 #49 的进程内映射）；1.4 文件仍可读 | 服务重启后 repro 仍定位录制时的修订 | — |
| D3 | 内置 `fe.transfer` 节点与 `MemoryDomainConverter` 注册表；存在转换器时编译器在跨域边自动插入并写入编译报告，不存在时照旧报错；内置 HostHeap↔SharedMemory/MappedFile；转换次数与字节进入成本指标 | FR-DATA-011、FR-DATA-023；同域图现有测试不改即通过 | — |
| D4 | `BufferHandle` 记录 NUMA 节点（−1 未知）：Linux `get_mempolicy`，Windows `QueryWorkingSetEx`，其他平台 −1；进入指标与 `debug.inspect` | FR-DATA-012 | — |
| D5 | NUMA 感知分配：`BufferPoolOptions` 增加 NUMA 策略（Any / 跟随 Execution Domain / 指定节点）与失败策略（Fail / Degrade / Ignore，同 CPU）；记录 Requested / Effective；Linux `mbind`，Windows `VirtualAllocExNuma`，Apple 与移动端明确降级 | 多 NUMA 节点机器上 Effective 与请求一致；macOS 出现降级报告 | D4 |
| D6 | GPU 域内核：`MemoryDomain::GpuDevice = 6`（追加）；公共 `DeviceBackend` 接口（分配、释放、H2D/D2H、队列 fence、外部内存导入，不透明句柄）；后端自动注册 upload/download 转换器（经 D3）；内置纯 CPU 仿真后端用于测试；进程/远程边界与录制前强制 materialize | 仿真后端上 Source → GPU 节点 → Sink 跑通，转换出现在编译报告 | D3 |
| D7 | Catalog 持久化（索引原子写入、启动重载并校验、临时文件孤儿清理）；校验和升级为 SHA-256（现有平台实现）；保留策略（保留期、每名保留最近 N、固定）；Binding 声明跨 Run 与远程可读（FR-BIND-003）；Control API `artifacts.list/get/pin/unpin/delete` + 权限 + 审计 | FR-ART-004、FR-BIND-003；重启后 Catalog 一致 | — |
| D8 | 跨边界访问：`artifact://<engine>/<id>` 句柄（RemoteBlob 域）；进程/远程宿主经数据通道分块读取（新消息类型 + 能力位，旧宿主照常）；HTTP 下载用服务端存储、带过期的一次性 token（不需要密码学）；任何响应不出现绝对路径 | FR-ART-005、FR-DATA-024 | D7 |
| D9 | 多 Engine 管理：`flowengine-service --manage <engines.json>` 读静态清单（URL + token 的 Secret Reference）；`engines.list/health` 汇总；Control API 请求带 `engine` 字段时代理到目标 service；两端审计；不做发现 | 管理本机加两台回环 service，可列出与启停 | — |
| D10 | Studio 多主机视图：Engine 切换器、汇总状态总览、按 Engine 深链；断线 Engine 显示离线且不阻塞其他 Engine | 浏览器实测 | D9 |
| D11 | 跨 Engine Artifact：解析 `artifact://B/...` 时经 D9 清单向 B 拉取，按校验和验证后本地缓存；B 端保留引用经租约维持；不做复制一致性协议 | Engine A 的 Finalize 消费 Engine B 的 Artifact | D8、D9 |
| D12 | 限额补全：`ProcessLimits` 增加打开文件数、写盘字节、进程数、单次调用墙钟；Linux cgroup v2 已委派时用 memory/cpu/pids.max，否则报告 unsupported。资源编排：Deployment Profile 声明主机预算，部署时汇总插件宿主与远程会话请求，超出则拒绝并写入编译报告 | FR-SEC-009 全量；超预算部署被拒 | — |
| D13 | OS 沙箱（`FE_WITH_SANDBOX`）：Linux no_new_privs + seccomp-bpf 白名单，无特权 userns 可用时加命名空间；macOS `sandbox_init` profile；Windows 受限 token + 低完整性级别。插件声明网络与文件需求；级别 none / standard / strict；LimitReport 列出已应用与不支持项；不可信插件强制进沙箱（FR-SEC-006） | 沙箱插件越权写文件或连网被拒；崩溃隔离测试照常通过 | D12 |
| D14 | 插件签名：Windows `WinVerifyTrust`，macOS `SecStaticCodeCheckValidity`；Linux 无平台 API，保留 SHA-256 白名单并在文档写明；安全模式要求签名 | FR-SEC-005；安全模式下未签名插件被拒 | — |
| D15 | Metal 后端（`FE_WITH_GPU_METAL`，macOS/iOS），纯 C++ 经 `objc_msgSend` 调用；附准入报告 | §24.3；本机 Mac 实测 | D6 |
| D16 | CUDA 后端（`FE_WITH_GPU_CUDA`，Windows/Linux），运行时动态加载 driver API；无 CUDA 的机器上明确降级；附准入报告 | §24.3；需要 NVIDIA 机器，无硬件时以开关关闭状态合入 | D6 |

执行顺序：D1 → D2 → … → D16。

## 关键决策

1. **转换器注册表 + 编译期插入。** 借鉴 GStreamer 的 caps 协商与自动插入 upload/download 元素；没有转换器时保持现有报错，已有图行为不变。
2. **GPU 用不透明 `DeviceBackend`。** 借鉴 MediaPipe 的 GpuBuffer：同一句柄承载不同后端；厂商代码只在可选扩展；仿真后端保证全平台可测。
3. **Metal 经 Objective-C runtime 调用。** 不引入新语言或第三方头文件，代价是代码冗长；调用集中在一个文件内。
4. **CUDA 运行时 dlopen。** 构建期零依赖，无 CUDA 的机器明确降级。
5. **多 Engine 用管理代理。** 复用现有 token 与 Control API，Studio 继续同源；不做"一个进程承载多个 Engine"。
6. **跨 Engine Artifact 按需拉取 + 校验和缓存。** 不做分布式一致性存储。
7. **先清遗留。** D1、D2 放在最前；分布式传输不进入 D。

```
Studio ─HTTP─▶ service(manager, D9) ─proxy─▶ service B / C
                    │                              │
                    └─▶ Engine ─▶ Catalog(D7) ◀─pull(D11)─ Catalog B
                          ├─▶ BufferPool ─▶ NUMA(D5) / DeviceBackend(D6) ─▶ Metal(D15) / CUDA(D16)
                          ├─▶ 编译器 ─▶ fe.transfer 插入(D3)
                          └─▶ 插件宿主 ─▶ 限额与预算(D12) ─▶ 沙箱(D13) ─▶ 签名(D14)
```

数据流无环：代理只转发，不回调管理端；跨 Engine 拉取只读。

## 最脆弱假设

1. **NUMA 与 GPU 能在没有参考硬件时准入。** 本机为 macOS：无多 NUMA 节点、无 CUDA。若不成立，D5、D16 以"代码合入、开关关闭、准入待定"落地，不算完成。
2. **CI 计费仍阻塞。** D4、D5、D12、D13 主要是 Linux/Windows 代码，本机无法编译；每个 PR 列出未验证平台，CI 恢复后先在 `main` 重跑。
3. **macOS `sandbox_init` 已被标记 deprecated。** 无替代 API；若在新系统失效，macOS 沙箱退化为仅限额，并在 LimitReport 中报告。

## 表面变化

- 构建开关：`FE_WITH_GPU_METAL`、`FE_WITH_GPU_CUDA`、`FE_WITH_SANDBOX`（全部默认 OFF）。
- 公共 API：`MemoryDomain::GpuDevice`、`DeviceBackend`、`MemoryDomainConverter`、`BufferHandle::numa_node()`、`BufferPoolOptions` NUMA 字段、`ProcessLimits` 新字段。
- CLI / service：`flowengine-service --manage`。
- Control API / HTTP：`artifacts.*`、`engines.*`、请求的 `engine` 字段、Artifact 下载。
- 权限矩阵：Artifact 管理、跨 Engine 代理各占一行。
- 审计事件：Artifact 固定/删除/下载、代理请求、沙箱拒绝。
- 格式：录制 1.5；进程插件协议新增 Artifact 读取消息与能力位（旧宿主仍可连接）。

## 每个切片的验证

```bash
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DFE_BUILD_TESTS=ON -DFE_SANITIZE=thread && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
cmake -S . -B build-min -G Ninja -DFE_BUILD_TESTS=OFF -DFE_WITH_TEXT=OFF -DFE_WITH_RECORDING=OFF -DFE_WITH_PLUGINS=OFF -DFE_WITH_PROCESS_PLUGINS=OFF -DFE_WITH_SERVICE=OFF -DFE_WITH_REMOTE=OFF -DFE_WITH_SHM_IPC=OFF && cmake --build build-min
```

内存敏感切片（D3、D5、D6、D8、D11、D13）另跑 ASan；带开关的切片在开关 OFF 与 ON 下各跑一次。

切片专项：

- D1：Prepare 输出的清单展开为 Main 图；含非法清单被拒。
- D2：1.4 录制仍可读；服务重启后 `debug.repro` 定位录制时修订。
- D3：同域图测试零改动；跨域边在编译报告中显示插入的转换。
- D4、D5：macOS 上的降级报告；Linux/Windows 在可用硬件上验证 Effective 节点。
- D6：仿真后端端到端；跨进程边界的 GPU Payload 被 materialize。
- D7：重启后 Catalog 一致；被引用的 Artifact 不被删除。
- D8、D11：对端被 kill 时得到断线错误；响应中无绝对路径；校验和不符时拒绝缓存。
- D9、D10：一台 service 离线时其余正常；浏览器实测。
- D12：超预算部署被拒；LimitReport 列出不支持项。
- D13：越权写文件、连网被拒；崩溃隔离测试照常。
- D14：安全模式下未签名插件被拒。
- D15、D16：准入报告，含相对 host 拷贝的基准。

## 凭据与外部依赖

- 无第三方账号。
- 需要用户提供的硬件：多 NUMA 节点 Linux 或 Windows 机器（D5）；NVIDIA GPU 机器（D16）；72 h 长稳与参考吞吐运行环境。
- CI 恢复需要处理 GitHub 计费，由用户负责；恢复前按本地验证合并。

## 回滚

每个切片一个 PR，不改外部状态；回滚为 revert 对应合并提交。可选扩展可直接关闭开关。录制 1.5 与协议新消息均可被旧读者跳过，revert 后已写出的文件仍可读。D7 的持久索引在 revert 后被忽略（旧代码只用内存 Catalog），不影响已有 Artifact 文件。
