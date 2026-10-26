# 里程碑 E 实施计划：发布完备

- 依据：`docs/prd.md` 全部 FR/NFR 对照审计（2026-10-26，main 6e338d7）；§25 的路线图到 D 为止，E 不再新增大功能，只补齐 PRD 要求与发布条件
- 前置：里程碑 D（D1–D16）与修复 PR #67、#69–#75 已合入 `main`（6e338d7）
- 原则：E1–E14 每个切片单独 PR，合并后 `main` 可编译、测试全绿；后续切片不得要求回改前序公共语义（除非在 PR 中写明理由）

## 起点（2026-10-26 审计）

268 条 FR/NFR 逐条对照代码。P0 中仍为"部分"或"缺失"、且只需写代码的：

| 项 | 现状 | 证据 |
|---|---|---|
| FR-CPU-008 内部线程 / FR-NODE-023 Thread Service | 只有 `ThreadModel` 枚举；没有 Thread Service；Control API 与 Studio 不显示线程模型和保证范围 | `node.h:195-201`；`src/control`、`web/studio` 中无 `thread_model` |
| FR-NODE-014 Warmup | 无预计耗时、无进度 | `node.h:598` |
| FR-DATA-021 分块 | 有分块与 credit；payload/块无序号与校验和（只有 Artifact 读取有） | `protocol.h:9-12,48-57` |
| FR-DATA-030 Schema Registry | 端口 schema 要求版本完全相等；无注册表、无兼容范围 | `graph.cpp:102-105`、`node.h:125-129` |
| FR-OBS-006 Transport | 无 RTT、实测带宽、序列化耗时 | `remote_node.h:155-196` |
| NFR-DET-002 顺序可解释 | 节点无法声明非确定性与容差；容差只能由比较方给 | `node.h:234-276`、`compare.h:157-162` |
| FR-WEB-042 状态总览 | 阶段与节点/边/告警分在两个视图 | `operations.js:361-436` |
| NFR-LIGHT-002 可裁剪 | Debug 只能运行时关闭，不能构建期去掉 | `CMakeLists.txt:16-92` |
| NFR-MAINT-003 缺陷检测 | 无 ABI 布局检查 | `src/plugin/loader.cpp:36-38` 仅 static_assert |
| FR-DEP-003 供应链清单 | 无 | `tools/`、`.github/`、`cmake/` |
| FR-REC-005 资源控制 | 不带任何压缩 codec；容量可为 0（无上限），PRD 要求必须配置 | `include/flowengine/recording/recording.h:205-235` codec 钩子 |

P1 值得做的：FR-RUN-008 单独重跑阶段（部分）、FR-EXEC-004 阶段激活（缺失）、FR-QOS-003 Deadline Hint（缺失）、FR-DATA-032 可插拔 Codec（缺失）、FR-RUN-007 异步 Finalize（行为已有，无保证与测试）、NFR-LIGHT-004/005 体积与空闲资源（未测量）。

审计全文：`prd-audit-e.md`（会话 scratchpad，不入库）。

## 范围

**做**：上表全部 P0 代码缺口；上列 P1；企业身份的网关断言方式与细粒度授权（需用户确认，见"待拍板"）。

**不做**：

| 项 | 理由 |
|---|---|
| 可选分布式传输（FR-REMOTE-006） | 仍为"需求触发后"，无触发需求 |
| 受控反馈环（FR-GRAPH-010）、图段级热切换（FR-GRAPH-013 的段级部分）、存活节点参与 Finalize（FR-FINAL-005） | P1、工作量 L；整实例切换已满足安全切换的基本要求 |
| 录制加密、安全删除（FR-SEC-008、FR-REC-005 加密部分）、OIDC | 需要密码学依赖，与"零第三方依赖"冲突；沿用 C 的决定 |
| Vulkan / OpenCL 后端 | 沿用 D |
| YAML | PRD 写"JSON/YAML"，JSON 已满足；从遗留清单移除 |
| 类型化 Payload 对象（FR-DATA-031） | `BufferView` + layout 已是进程内零序列化的类型安全访问，判定已满足 |
| 72 h 长稳、参考吞吐、调度开销校准、NUMA/GPU/独显实机、MSVC 构建、四个扩展的准入 | 需要参考硬件、CI 计费恢复或评审签字（见"凭据与外部依赖"） |

## 交付批次

| 批次 | 切片 | 说明 |
|---|---|---|
| E-gap | E1–E7 | P0 代码缺口；零第三方依赖；可单独发布 |
| E-release | E8–E9 | 构建、供应链、ABI 检查与测量；可单独发布 |
| E-codec | E10 | 依赖 E3 的协议版本；可单独发布 |
| E-run | E11–E13 | P1；可单独发布 |
| E-auth | E14 | 依赖"待拍板"第 2、3 项 |

每个批次可单独发布，后续批次卡住不影响已发布的批次。

## 工程约定（沿用 D，新增如下）

- 分支 `e<N>-<slug>`；每切片一个子 agent、一个 PR，主会话核对后由用户合并；提交与 PR 正文不含 AI 署名。
- 子 agent 不用 Docker；主会话在合并前对合并后的树跑 Linux `-Werror` 构建与全量测试（只拷源码进卷，`-j4`，跑完删卷，先查 `df`）。
- 多个 PR 同时就绪时，先在临时 worktree 合并后统一检查一次。
- 改调度或并发的切片：TSan、ASan 全量 + 新测试压测 `--repeat until-fail:200`；PR 正文给出无死锁论证。
- 改协议或 ABI 的切片：旧版本对端仍可连接（降级行为写进文档与测试）。
- Studio 改动在应用内浏览器实际验证；不能验证的写明。

## 切片

| 切片 | 内容 | 需求 | 规模 |
|---|---|---|---|
| E1 | Thread Service：节点向引擎申请线程，线程继承所在 Execution Domain 的放置；Control API `engine.info`/`documents.report` 与 Studio 节点检查器显示线程模型与保证范围（"仅入口线程" / "全部线程"） | FR-NODE-023、FR-CPU-008 | M |
| E2 | Warmup 进度：`LifecycleContext` 上报预计耗时与进度，事件流与 Studio 显示 | FR-NODE-014 | S |
| E3 | 进程插件与远程协议：payload 序号 + 每块校验和（自写 CRC32C）；进程插件协议 5→6、远程 3→4，旧对端不带校验和照常连接 | FR-DATA-021 | S |
| E4 | Schema Registry：注册 schema id 与兼容版本范围；编译期按范围校验，报告列出实际匹配 | FR-DATA-030 | M |
| E5 | Transport 指标：RTT（复用心跳）、实测收发带宽、序列化/反序列化耗时；进 metrics、Control API、Studio | FR-OBS-006 | S–M |
| E6 | 非确定性声明：`NodeDescriptor` 增加非确定性与默认容差（ABI 追加字段，旧插件视为确定）；回放比较采用节点声明的容差 | NFR-DET-002 | S–M |
| E7 | Studio 状态总览：阶段、节点、边与告警同屏 | FR-WEB-042 | S–M |
| E8 | 构建期裁剪：`FE_WITH_DEBUG`（默认 ON），关闭时断点/单步/注入编译掉并如实报告 Unimplemented | NFR-LIGHT-002 | S |
| E9 | 发布工程：供应链清单生成（依赖、许可证、源码哈希，按构建选项）；插件 ABI 布局检查脚本进 CI；Release 体积增量与空闲 RSS 测量写进 benchmarking.md | FR-DEP-003、NFR-MAINT-003、NFR-LIGHT-004/005 | S |
| E10 | Codec：IPC/远程边界按数据类型注册 codec，版本进协议协商与录制；内置一个自写无依赖的压缩 codec 供录制使用；录制容量必须显式配置 | FR-DATA-032、FR-REC-005 | M |
| E11 | 单独重跑阶段：`runs.rerun`（Finalize/Cleanup），冻结快照可跨 Run 绑定；Studio 重试按钮启用 | FR-RUN-008 | M |
| E12 | 阶段激活：Execution Domain 按阶段激活/停用；异步 Finalize 的保证写进文档并加测试 | FR-EXEC-004、FR-RUN-007 | M |
| E13 | Deadline Hint：节点/边声明期望延迟，调度在同一 Domain 内优先临近截止的激活；超期计入指标 | FR-QOS-003 | M |
| E14 | 网关断言身份（可信网关传入用户与组，按配置映射角色，无密码学）；按资源（Graph、Deployment、Recording、Artifact）限定的授权，Recording 与 Debug 拆成独立权限 | FR-SEC-001、FR-SEC-002 | M |

## 关键决策

用户于 2026-10-26 全部按推荐拍板：E 只做发布完备；企业身份由可信网关断言（不做 OIDC）；授权按资源限定且 Recording 与 Debug 分开；自写压缩 codec（过不了模糊测试则只交付注册表）；录制容量必须显式配置（写进升级说明）；YAML 移出遗留清单、FR-DATA-031 判定已满足；"不做"表维持。

1. **E 只收尾不扩张。** PRD 的路线图到 D 为止；先让每条 P0 有代码与测试，再考虑新能力。
2. **零第三方依赖不变。** 校验和（CRC32C）与压缩 codec 自写；密码学相关（录制加密、OIDC）继续不做。
3. **协议与 ABI 只追加。** E3、E6、E10 都让旧对端/旧插件照常工作，降级写进文档。
4. **企业身份走可信网关。** 与 TLS 的决定一致：网关负责认证，服务只信任来自配置的网关地址的断言头。
5. **Thread Service 先于线程可视化。** E1 一次做完，避免 UI 先显示一个之后会变的保证范围。

```
节点 ─申请线程─▶ Thread Service(E1) ─▶ Execution Domain ─▶ CPU 放置
插件/远程 ─帧─▶ 协议 v6/v4(E3: 序号+CRC) ─▶ Codec 协商(E10) ─▶ 录制(E10 压缩)
编译器 ─▶ Schema Registry(E4) ─▶ 编译报告
Control API ─▶ 网关断言身份(E14) ─▶ 按资源授权(E14)
```

数据流无环。

## 最脆弱假设

1. **CI 计费仍阻塞。** E1（各平台线程放置）、E8、E9 的 Windows/MSVC 部分本机无法验证；每个 PR 列出未验证平台，CI 恢复后先在 `main` 重跑。若 CI 长期不恢复，E9 的 ABI 检查只能作为本地脚本存在。
2. **自写压缩 codec 的正确性。** 压缩错误会损坏录制。E10 要求往返模糊测试、截断/损坏输入不崩溃，且旧录制照常读取；若达不到，E10 只交付 codec 注册表，不内置压缩。
3. **Thread Service 在 Apple/移动平台只能尽力而为。** 这些平台本来就不支持强制放置；E1 如实报告 Effective 状态，不承诺。

## 表面变化

- 构建开关：`FE_WITH_DEBUG`（默认 ON）。
- 公共 API：Thread Service、`LifecycleContext` 进度上报、Schema Registry、`NodeDescriptor` 非确定性字段、codec 注册接口、Deadline Hint 字段、阶段激活字段。
- 插件 ABI：`NodeDescriptor` 追加字段（ABI 主版本不变）。
- 协议：进程插件 5→6、远程 3→4（旧版本照常连接）；codec 协商消息。
- 录制：格式 1.6（codec 版本、压缩）；1.5 及更早照常读取。
- Control API：`runs.rerun`、Transport 指标字段、线程模型字段、按资源授权的错误与权限矩阵、网关身份配置。
- 工具：供应链清单生成、ABI 布局检查脚本。

## 每个切片的验证

- macOS：Debug（`-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`）全量 ctest；改调度/并发时 TSan、ASan 全量。
- Linux（主会话）：RelWithDebInfo `-Werror` 构建 + 全量 ctest 两遍。
- Lint：clang-format；全树 clang-tidy（主会话合并前）；公共头检查。
- 协议/格式：新旧版本互通测试；旧录制读取测试。
- Studio：应用内浏览器实际操作。
- `/waza:check` 后由主会话核对，用户合并。

## 凭据与外部依赖

| 需要 | 用途 | 没有时 |
|---|---|---|
| GitHub Actions 计费恢复 | Windows/MSVC、GCC、sanitizer 矩阵、ABI 检查进 CI | 本地 Linux 容器代替 GCC；MSVC 未验证 |
| 参考硬件（x86_64 Linux） | 72 h 长稳、参考吞吐、调度开销校准、体积增量 | E9 只在本机测量并注明 |
| NVIDIA / 多 NUMA / 独显 Mac | 三个扩展的准入 | 扩展保持默认关闭 |
| 安全与许可证评审签字 | 沙箱、扩展准入 | 同上 |

不需要任何 API key 或第三方账号。

## 回滚

每个切片独立 PR，可单独 revert。协议、ABI、录制格式只追加，revert 后旧数据与旧对端不受影响；E10 产生的 1.6 录制在 revert 后无法读取，PR 中写明。
