# 里程碑 A 实施计划：核心语义与五平台贯通

- 依据：`docs/prd.md` §25 里程碑 A、§24.1 P0 验收
- 原则：A1–A7 每个切片单独 PR，合并后 `main` 可编译、测试全绿；后续切片不得要求回改前序公共语义（除非在 PR 中写明理由）

## 范围

**做**：C++17 Embedded Core（本地类/静态注册节点）、多进多出图、有界 Edge、Activation 调度、命名 Execution Domain（Automatic 放置）、Input Group + 7 个 P0 内置 Matcher、SingleShot/FiniteBatch/ContinuousStream、Run Plan 四阶段、配置事务与 Config Epoch、内存/文件状态存储、`fe_text` JSON 模块、CLI `validate`/`run`、五平台 CI。

**不做**（B/C/D）：动态库插件与插件 ABI、进程插件/IPC、远程节点、Recording/Replay、Web Studio（`design/studio/` 为既有原型，不改动）、CPU Restrict（A 仅 Automatic，能力查询如实报告不支持）、两阶段 Freeze 与 Finalize Artifact 协作、CustomMatcher、性能目标、72h 长稳、安全/权限/审计、YAML。

## 工程约定（所有切片遵守）

- 语言：C++17，公共 API 命名空间 `fe`，公共头位于 `include/flowengine/`，实现位于 `src/`，测试位于 `tests/`，CLI 位于 `tools/cli/`。
- 构建：CMake ≥ 3.20 + Ninja；`CMAKE_EXPORT_COMPILE_COMMANDS` 默认开启。
- 构建选项（A1 建立，后续扩展）：`FE_BUILD_TESTS`、`FE_SANITIZE`（`address`/`undefined`/`thread`）、`FE_DEBUG_BUFFER_TRACKING`、`FE_WITH_TEXT`、`FE_BUILD_CLI`。
- 错误处理：`fe::Status` / `fe::Result<T>`，公共 API 不抛异常；Core 可在 `-fno-exceptions` 下编译。
- 依赖：`fe_core` 零第三方依赖；测试框架 doctest 单头文件置于 `tests/third_party/`，仅测试目标链接。
- 公共头不暴露第三方类型：CI 脚本扫描 `include/`。
- 平台私有 API 只出现在 `src/platform/`。
- 代码风格与检查：
  - `.clang-format`：格式化事实来源，CI 检查 `clang-format --dry-run --Werror`。
  - `.clang-tidy`：静态检查配置，CI 对 `src/`、`include/`、`tools/` 运行。
  - `.clangd`：指向 `build/` 下的 `compile_commands.json`（由 CMake 生成）。
- 本机 LLVM 工具：`/opt/homebrew/opt/llvm/bin/{clang-format,clang-tidy,run-clang-tidy,clangd}`。
- CI：GitHub Actions。A1 起覆盖 Linux + macOS（构建、ctest、TSan、format、tidy）；A7 扩展到 Windows、Android（NDK 交叉编译 + 构建）、iOS 模拟器。
- Git：每个切片一个分支 `a<N>-<slug>`，PR 合入 `main`；提交信息和 PR 正文不含 AI 署名。

## 切片

| # | 内容 | 验收（§24.1） |
|---|---|---|
| A1 | 工程骨架、工具配置、CI；`Status`/`Result<T>`；可注入分配器与日志；BufferPool/BufferHandle/BufferView（Offset/Shape/Stride/ROI）；Packet（Header/Metadata/多 Payload）；写租约与 COW；拷贝计数器；Debug 引用追踪；ASan/TSan 选项 | #8：4 MiB Payload Fan-out 到 4 个只读消费者，拷贝计数为 0 |
| A2 | Node Descriptor（稳定 ID、semver、端口、并发/线程模型）；C++ Builder 组图；有界 Edge 与 8 种队列满策略（SpillToDisk 落本地文件）；Activation 调度；命名 Execution Domain（持久 Worker、独立 Ready Queue）；生命周期 Create→Destroy；SingleShot | #1（macOS/Linux）、#9 |
| A3 | Input Group；ExactKey、NearestTimestamp、ZipByOrder、LatestValue/LatestBefore、WindowJoin、AnyInput、BarrierAll；缺失/迟到策略；Node/Graph/Engine 三级缓存预算；匹配指标 | #6 |
| A4 | FiniteBatch（进度、取消）；ContinuousStream（背压、暂停、排空）；Watermark/EOS/Barrier 有序传播；Graceful/Immediate/Abort Stop；异步节点完成、取消与超时 | #2 |
| A5 | Phase 状态机（9 态）；顺序、条件跳过、失败分支、重试、超时；Phase Binding（Context/Artifact Handle/初始 Packet）；Prepare Validate→Commit 生成 PreparedRunContext 并在失败时回滚；Cleanup 不掩盖主错误；细分结果如 `MainSucceededFinalizeFailed` | #3、#4 |
| A6 | 参数 Schema 与 Hot/Warm/Cold；配置事务 Validate→Prepare→Barrier→Commit；Epoch Conflict；Packet 标记 Epoch；Cold 返回 `RequiresNewGraphRevision`；Warm 走整图 Pause→Drain→Apply→Warmup→Resume；状态命名空间、内存/文件 StateStore、快照元数据（Graph/Epoch/Barrier/Source Range） | #10、#11 |
| A7 | `fe_text`（自研 JSON 读写，带 `schemaVersion`）；FR-GRAPH-004 中 A 范围内的静态校验；编译报告；CLI `flowengine validate` / `flowengine run`；五平台 CI | #1（五平台） |

## 关键决策

1. C++ Builder API 是进程内权威接口（FR-PROTO-001）；JSON 读写在可选模块 `fe_text`，自研，不引入第三方；CLI 依赖 `fe_text`。
2. 调度器起步：每个 Domain 一个 Ready Queue + 固定数量持久 Worker，mutex + condition_variable，不做 work-stealing。
3. 参考：MediaPipe InputStreamHandler（Input Group、不可变共享 Packet）；Flink aligned barrier（Barrier/Epoch/Checkpoint 对齐）；GStreamer queue leaky 模式（队列满策略）。

## 最脆弱假设

简单的有界 Activation 模型加上引用计数 BufferHandle，在异步节点、Fan-out 与取消并发下不会无界增长或提前释放。对策：A1 起提供 Debug 引用追踪与 ASan/TSan；A2 起每个切片包含"异步 + 取消 + Fan-out"压力测试并在 TSan 下运行。

## 每个切片的验证

```bash
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON && cmake --build build && ctest --test-dir build --output-on-failure
cmake -S . -B build-tsan -G Ninja -DFE_BUILD_TESTS=ON -DFE_SANITIZE=thread && cmake --build build-tsan && ctest --test-dir build-tsan --output-on-failure
cmake -S . -B build-min -G Ninja -DFE_BUILD_TESTS=OFF && cmake --build build-min
```

测试覆盖：happy path（对应验收条目）、错误路径（Prepare 失败、Matcher 超时、Epoch Conflict、Phase 失败后 Cleanup）、边界（队列容量 0/1、EOS 与 Barrier 同时到达、取消发生在异步完成前后）。

## 回滚

每个切片一个 PR，不改外部状态；回滚为 revert 对应合并提交。
