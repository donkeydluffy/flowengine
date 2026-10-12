# 里程碑 C 实施计划：远程节点、高级调试与动态拓扑

- 依据：`docs/prd.md` §25 里程碑 C、§24.1 P0 验收 #14、§24.3 可选扩展准入；B 计划中推迟到 C 的 §18.7
- 前置：里程碑 B（B1–B11，PR #8–#20）已合入 `main`
- 原则：C1–C13 每个切片单独 PR，合并后 `main` 可编译、测试全绿；后续切片不得要求回改前序公共语义（除非在 PR 中写明理由）

## 起点（2026-10-12 盘点）

| 项 | 现状 | 证据 |
|---|---|---|
| 固定 Peer 远程节点（#14） | 无 | TCP 仅用于 HTTP/SSE（`src/platform/socket.h`）；`validation.h:164` 无远程边界 |
| 零拷贝 IPC | 无 | `Channel` 直接持有 `platform::IpcStream`（`src/process_plugin/protocol.h:164-196`），无传输接口 |
| 断点/单步/注入 | 无 | `packet_tap.h` 只读观察；Debug 权限已有（`control.h:80-101`） |
| 版本对比（FR-REPLAY-004） | 部分 | `compare_replays` 仅两版本摘要比较（`replay.h:342-355`） |
| Warm 配置 | 有 | `src/instance_config.cpp:591` `commit_warm`；checkpoint 与 `InstanceOptions::restore_from` 可复用 |
| Membership Epoch | 仅字段 | `packet.h:60` 等处有字段但无处赋值；`artifact.h:57` 未建模 |
| §18.7 UI | 仅原型 | `design/studio` 有 Record/Replay/Debug 模式；`web/studio` 只有录制状态 |

## 范围

**做**：固定 Peer 远程节点（控制/数据双通道、流控、取消、超时、断线、重连会话判定、重发语义）；进程/远程边界进入校验、编译报告与图编辑器；§18.7 录制策略、时间线与调试器 UI；版本对比补全；断点、单步、数据检查、注入/替换/丢弃/复制、调试污染标记、最小复现包；影子运行；子图与设备模板；Membership Epoch；Warm 图修订切换与 Domain 更新；动态成员；可选零拷贝 IPC（默认关闭，附准入报告）。

**不做**：

| 项 | 去向 | 理由 |
|---|---|---|
| 分布式传输、多 Engine、GPU Memory Domain、NUMA 分配、分布式 Artifact Store | D | §25 归 D |
| 图段级热切换（预加载 + 路由原子切换） | C 之后按需 | C11 先做整实例切换；切换间隙实测不可接受时再做 |
| 代码内 TLS | 不做 | 沿用 B：远程数据通道由可信网关终止 TLS（FR-REMOTE-005 允许"受控安全网关"） |
| Recording 压缩/加密/安全删除（FR-REC-005、FR-SEC-008） | 单独决策 | 加密需密码学依赖，Linux 无平台 API，与"零第三方依赖"冲突 |
| 受控反馈环（FR-GRAPH-010） | 未排期 | 不在 §25 C 列表 |
| YAML、企业身份集成 | 未排期 | 同 B |

## 交付批次

| 批次 | 切片 | 说明 |
|---|---|---|
| C-remote | C1–C3 | 唯一剩余 P0 验收 #14；可单独发布 |
| C-debug | C4–C9 | 依赖 B5/B6/B9/B10；可单独发布 |
| C-topology | C10–C12 | 可单独发布 |
| C-shm | C13 | 依赖 C1；默认关闭，准入失败不影响其他批次 |

## 工程约定（沿用 B，新增如下）

- 构建开关：

  | 开关 | 默认 | 切片 |
  |---|---|---|
  | `FE_WITH_REMOTE` | 五平台 ON（客户端）；`fe_remote_host` 仅桌面构建 | C1–C3 |
  | `FE_WITH_SHM_IPC` | **全部 OFF**（与 B 的默认 ON 不同：可选扩展须通过 §24.3 准入后才可默认开启） | C13 |

  调试能力不设构建开关：运行时开关 + Debug 权限，生产安全模式下默认禁用（FR-DEBUG-006、FR-SEC-010）。
- 零第三方依赖不变；远程传输复用 B8 帧格式，不另立协议。
- 平台私有 API 仍只出现在 `src/platform/`（TCP、共享内存）。
- 扩展类型不得出现在公共头与插件 ABI（FR-DEP-002）；CI 公共头扫描覆盖新增目录。
- Git：分支 `c<N>-<slug>`；子 agent 合并前执行 `/waza:check` 并修复发现；主会话以 merge commit 合入；提交与 PR 不含 AI 署名。
- CI 仍受计费阻塞：按现行做法本地验证后合并，并记录未经 CI 的 PR；Windows/Android/iOS 未验证项在每个 PR 中列明。

## 切片

| # | 内容 | 验收 | 依赖 |
|---|---|---|---|
| C1 | 传输抽象：`platform::IpcStream` 改为字节流传输接口，实现 Unix socket / named pipe / TCP；Hello 握手增加传输类型与能力位（共享内存、最大消息）；行为不变 | B8 全部测试不改即通过 | — |
| C2 | 固定 Peer 远程节点：`fe_remote_host` 复用 B8 插件宿主与 C ABI；控制连接与数据连接（Packet Header、Metadata、Payload Chunk）共用帧格式；Credit + 最大在途字节、超时、取消、断线错误；明确 Endpoint 点对点；非回环地址需显式 `trusted_network` 或经网关；Android/iOS 作为客户端 | #14、FR-REMOTE-001/002/005 | C1 |
| C3 | 重连与重发：会话 ID 与重连会话判定；按节点幂等声明与 Source 能力决定重发，不宣称 Exactly-Once；远程会话带宽/并发/超时限额（FR-SEC-009）；校验与编译报告加入进程/远程边界和带宽（FR-GRAPH-004/012）；Web 图编辑器显示进程、网络、序列化与信任边界（FR-PLUGIN-003） | FR-REMOTE-003/004 | C2 |
| C4 | Web 录制策略与时间线：图上勾选录制点，配置级别、过滤、环形窗口、容量；时间线展示 Packet、错误、Barrier、Config Epoch、阶段切换、Operation；Control API 增加时间线查询（分页） | FR-WEB-060/061；#18 全量 | — |
| C5 | 版本对比补全：N 个 Revision；`OutputComparator` 扩展点，内置精确摘要、浮点容差、参考点云比较器（xyz float32 的 Chamfer/Hausdorff）；每次回放的内存峰值；CLI `--compare` 多版本；Control API 入口 | FR-REPLAY-004 | — |
| C6 | 调试内核：断点（节点前/后、Edge、条件、Packet ID）；单步（Packet、MatchBundle、节点、阶段）；数据检查（Header、Metadata、Matcher 候选、Payload 摘要/采样预览）；Run 调试污染标记写入事件与录制元数据；生产安全模式默认禁用侵入式调试；每个调试动作审计 | FR-DEBUG-002/003/004/006；调试关闭时 `flowengine-bench` 单跳 P99 不劣化 | — |
| C7 | 注入/替换/丢弃/复制 Packet（需 Debug 权限，Run 标记污染，审计）；最小复现包：问题 Packet + 相关配置 + 上游必要数据（Recording 子集）+ 图 + Node Test Harness 脚本 | FR-DEBUG-005/007；复现包在 Harness 中复现原失败 | C6 |
| C8 | 影子运行：同进程第二实例，经 tap 共享只读 `BufferHandle`（零拷贝），独立 Domain + 丢弃策略，绝不反压生产；副作用隔离沿用回放规则；输出用 C5 比较器在线比较；文档写明被影子段的 CPU/内存约翻倍 | 生产路径 P99 不劣化；影子队列满时生产无阻塞 | C5 |
| C9 | Web 调试器与版本对比：断点、单步、注入、Payload Viewer、对比结果视图；侵入操作在 UI 上显式提示 | FR-WEB-062 | C4、C6、C7、C5 |
| C10 | 子图与设备模板：版本化子图（外部端口、参数、Operation、资源需求）；模板按设备/通道列表在 Validate/Publish 时展开为扁平图，语义 Diff 识别；Membership Epoch 在 instantiate 时赋值，写入 FreezePoint、checkpoint、Recording（新增记录 op，minor 版本升级） | FR-GRAPH-007/008、FR-REC-006、FR-FINAL-001 全量 | — |
| C11 | Warm 切换：Barrier 上 checkpoint → 以 `restore_from` 实例化新 Revision → 启动 → 停止旧实例；任一步失败旧实例继续运行；切换前检查节点 id 与状态 Schema 兼容，不兼容时报告并降级为停启；Domain 的 CPU 策略与 Worker 数经 `commit_warm` 路径更新；节点跨 Domain 迁移走修订切换；报告切换间隙 | FR-GRAPH-013 | — |
| C12 | 动态成员：设备加入/退出 → 模板重新展开 → Membership Epoch +1 → C11 切换；`EpochRule::SameConfigAndMembershipEpoch` 生效；Control API 与审计 | FR-GRAPH-009 | C10、C11 |
| C13 | 零拷贝 IPC 扩展（`FE_WITH_SHM_IPC`，桌面）：自研共享内存池（POSIX shm / Windows file mapping），跨进程引用租约，宿主崩溃后回收；经 C1 能力位协商，任一端不支持时回退复制；准入报告覆盖 §24.3 全部条目，含对 B8 复制基线的大帧一对多基准 | §24.3 | C1 |

执行顺序：C1 → C2 → C3 → C4 → C5 → C6 → C7 → C8 → C9 → C10 → C11 → C12 → C13。

## 关键决策

1. **远程复用 B8 协议。** 进程插件与远程节点共用一套帧格式、Credit 与取消语义；不另立远程协议，避免两套流控语义。
2. **整实例切换。** C11 用已有 checkpoint + `restore_from` 实现；"原子"指以 Barrier 为界，切换期间输出有短暂间隙。图段级切换不在 C。
3. **动态成员复用整实例切换。** 设备加入/退出时整图短暂暂停；代价换来实现量最小。
4. **调试用运行时开关 + 权限。** 零配置；"调试关闭时 P99 不劣化"是 C6 的硬合并门槛。
5. **Membership 记录用新 op。** 旧读者跳过未知 op（`recording-format.md:58,107`），revert 后已写文件仍可读。
6. **零拷贝默认关闭。** 准入报告通过前不改默认值。

```
 Web Studio ─HTTP/SSE─▶ fe_service ─▶ Control API ─▶ Engine ─┬─▶ Debug hooks (C6/C7)
                                                             ├─▶ Shadow instance (C8, tap 只读)
                                                             ├─▶ Cutover (C11) ◀─ Membership (C12) ◀─ Templates (C10)
                                                             └─▶ Transport (C1) ─┬─▶ Process host (B8)
                                                                                 ├─▶ Remote host (C2/C3, TCP)
                                                                                 └─▶ SHM (C13, 可选)
```

数据流无环：影子实例只读 tap，不回写生产；Membership 只触发切换，切换不回调 Membership。

## 最脆弱假设

1. **以节点 id 为键的状态能跨 Revision 迁移。** 若新 Revision 改了 id 或状态 Schema，`restore_from` 失败，切换退化为停启。对策：C11 在切换前做兼容检查并在编译报告中列出不可热迁移节点。
2. **零拷贝准入可能失败**（无收益或生命周期缺陷）。对策：C13 放最后、默认关闭，其他批次不依赖它。
3. **Windows/Android/iOS 无法在本地验证。** CI 自 #12 起受计费阻塞；C1–C3、C13 重度依赖 named pipe、socket 与共享内存。对策：每个 PR 列出未验证平台；CI 恢复后先在 `main` 重跑，再继续未合并切片。

## 表面变化

- 构建开关：`FE_WITH_REMOTE`、`FE_WITH_SHM_IPC`。
- 可执行文件：`fe_remote_host`。
- CLI：`flowengine replay --compare` 支持多版本与比较器；`flowengine debug repro`（导出最小复现包）。
- Control API / HTTP：录制时间线查询、调试会话（断点、单步、检查、注入）、版本对比、影子运行、修订切换、Domain 更新、成员加入/退出。
- 权限矩阵：调试写操作（注入/替换/丢弃）、切换、成员变更各占一行。
- 审计事件：调试动作、注入类操作、影子运行启停、修订切换、Domain 更新、成员变更。
- 格式：Recording minor 版本升级（Membership 与调试污染记录）；进程插件协议 Hello 增加能力位（版本协商，旧宿主仍可连接）。

## 每个切片的验证

```bash
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DFE_BUILD_TESTS=ON -DFE_SANITIZE=thread && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
cmake -S . -B build-min -G Ninja -DFE_BUILD_TESTS=OFF -DFE_WITH_TEXT=OFF -DFE_WITH_RECORDING=OFF -DFE_WITH_PLUGINS=OFF -DFE_WITH_PROCESS_PLUGINS=OFF -DFE_WITH_SERVICE=OFF -DFE_WITH_REMOTE=OFF -DFE_WITH_SHM_IPC=OFF && cmake --build build-min
```

内存敏感切片（C1–C3、C8、C11、C13）另跑 ASan。

切片专项：

- C1：B8 测试无改动通过；旧协议版本宿主可握手。
- C2：本机回环 `fe_remote_host` 上的流控、超时、取消；对端被 kill 时得到断线错误且 ASan 干净；非回环地址未声明 `trusted_network` 时拒绝连接。
- C3：断线后重连被判定为同一或新会话；非幂等节点不重发；编译报告列出远程边界与带宽。
- C4、C9：浏览器中实际操作：勾选录制点 → 录制 → 时间线；断点命中 → 单步 → 注入 → Run 显示污染。
- C5：同一 Recording 三个 Revision；浮点容差与点云比较器的通过/失败用例。
- C6：每类断点与单步；生产安全模式下调试请求被拒绝并审计；调试关闭时 `flowengine-bench` 单跳 P99 与 `main` 对比。
- C7：注入/替换/丢弃/复制后 Run 带污染标记；复现包在 Node Test Harness 中复现原失败。
- C8：影子段人为变慢时生产无阻塞、内存有界；输出差异被报告。
- C10：模板展开结果的 Diff；Membership Epoch 出现在 FreezePoint、checkpoint、Recording；旧 Recording 仍可读。
- C11：切换成功路径；新实例启动失败时旧实例继续运行；状态不兼容时明确降级；Domain 更新后 Effective CPU Set 变化。
- C12：设备加入/退出后 Epoch +1，跨 Epoch 的 Packet 不被同一 MatchBundle 匹配。
- C13：§24.3 全部条目：进程崩溃、异常退出、版本并存、资源清理；相对复制基线的大帧一对多基准；开关关闭时公共 API 与 ABI 无变化。

## 凭据与外部依赖

- 无第三方账号。
- 远程跨网络加密由部署方网关提供，不在仓库范围内。
- C13 准入基准需要参考硬件，由用户提供运行环境。
- CI 恢复需要处理 GitHub 计费，由用户负责；恢复前按本地验证合并。

## 回滚

每个切片一个 PR，不改外部状态；回滚为 revert 对应合并提交。`FE_WITH_REMOTE`、`FE_WITH_SHM_IPC` 可不 revert 而关闭；调试能力可经运行时开关关闭。C10 的格式变化为新增记录 op，revert 后已写入的 Recording 仍可被旧读者读取。
