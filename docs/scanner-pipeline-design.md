# 三维激光扫描流程：需求整理与实现方案

- 状态：第二版草案（已纳入 2026-11-09 的回答），待确认 §10 剩余问题后定稿
- 依据：`docs/prd.md` §3.2 场景 A（多设备实时三维扫描）、§7.3–7.6（Main / Finalize / Binding）；当前 `main`（76749cb）的公共头文件
- 结论：不改引擎核心。新增 `scanner/` 目录实现扫描节点（全部自研，C++17，无第三方依赖），用一个 Prepare → Main → Finalize → Cleanup 的 Run Plan 串起来。

## 1. 需求

### 1.1 已确认的前提

| 项 | 取值 |
|---|---|
| 传感器 | 双目相机 + 多条激光线 |
| 标记点 | 非编码回光反射圆点，与激光**同一帧**曝光 |
| 同步 | 双目硬件触发，共享帧号 |
| 帧率 | 120 / 180 fps |
| 点距（输出分辨率） | 0.5 / 0.2 / 0.1 mm，可选 |
| 单次扫描时长 | 最长 3 小时 |
| 最终规模 | 目标 5000 万点 |
| 平台 | 最终五平台；第一版只做 macOS（本机 Apple M1，8 核，16 GB） |
| 实现 | 放本仓库新目录；尽量自研，有风险的单独提出（见 §8） |

### 1.2 功能

| 编号 | 环节 | 输出 | 实时性 |
|---|---|---|---|
| S-1 | 激光条纹二维识别 | 每路相机的条纹中心（亚像素），已剔除标记点区域 | 每帧 |
| S-2 | 激光点三维重建 | 相机系三维点 + 所属光平面编号 + 质量 | 每帧 |
| S-3 | 标记点二维识别 | 椭圆中心（亚像素）、长短轴、质量 | 每帧 |
| S-4 | 标记点三维重建 | 相机系三维坐标 + 双目 2D 观测（供 BA） | 每帧 |
| S-5 | 拼接 | 每帧位姿（相机 → 世界）；增量维护全局标记点地图 | 每帧，严格按帧序 |
| S-6 | 融合 | ① 预览点云增量；② 最终分辨率的分片（fragment） | 每帧 |
| S-7 | 渲染 | 屏幕上的点云 | 可降级 |
| S-8 | 最终优化 | 优化后的标记点地图、最终点云、网格、质量报告 | 扫描结束后 |

### 1.3 规模推算（决定方案的数字）

| 量 | 推算 | 结论 |
|---|---|---|
| 原始点速率 | 180 fps × 约 2 万点/帧 ≈ 360 万点/s | 预览融合必须是 O(点数) 的哈希插入，不能有全局搜索 |
| 3 小时原始点 | 360 万 × 10800 s ≈ 390 亿点 × 12 B ≈ **470 GB** | **不能保存每帧原始点给 Finalize 重算**（第一版草案的"帧档案"方案作废） |
| 每帧预算 | 1 / 180 s ≈ 5.5 ms | 每个流水线节点单帧耗时必须 < 5.5 ms；节点之间流水并行 |
| 最终点云 | 5000 万点 × 约 32 B（哈希体素累加器） ≈ 1.6–2.5 GB | 16 GB 内存放得下；网格化要按块流式处理 |
| 预览点云 | 预览分辨率固定不细于 0.5 mm：0.1 mm 时点数约为最终的 1/25（约 200 万） | 渲染端负担可控 |
| 标记点观测 | 只保留关键帧的双目 2D 观测（BA 用）和每个分片的可见标记点 ID（分片修正用） | MB 级 |
| 分片存储 | 见 §2.1：与**实际扫描时长**成正比，3 小时满速连续扫描最坏约 120 GB | 需要确认实际扫描占空比（§10） |

相机分辨率尚未确认（§10），以下按"双目各 2 MP、8 bit"估算：输入约 2 × 2 MB × 180 = 720 MB/s。

## 2. 总体结构

```text
Run Plan "laser_scan"
├── Prepare  (SingleShot)       设备发现 → 加载标定 → (可选)加载已有标记点地图
│                               产出：calibration 工件、device inventory
├── Main     (ContinuousStream) 采集 → 识别 → 重建 → 拼接 → ┬→ 预览融合 → 渲染输出
│                                                          └→ 分片融合 → 分片存储(磁盘)
│                               结束时 Freeze：导出 marker_map、marker_obs、fragment_store 工件
├── Finalize (FiniteBatch)      标记点 BA → 每个分片求刚体修正 → 合并分片 → 去离群点
│                               → TSDF + Marching Cubes 网格 → 质量报告 → 原子发布
└── Cleanup                     关闭激光与相机、删除临时文件
```

### 2.1 核心决定：分片融合（fragment）

问题：BA 之后每帧位姿都会微调，按理要用新位姿重新融合原始点；但原始点有 470 GB，存不下。

做法：Main 中把**可见标记点集合基本不变的一段连续帧**融合成一个**分片**。切换规则：可见标记点集合与分片起点相比变化超过阈值时切换，另设时间上限（如 2 s）和体素数上限。按标记点集合切分，而不是按固定时长切分，是为了让"在同一块区域来回扫"的帧落进同一个分片，重复观测在分片内就合并掉。分片内的点用当时的位姿变换到世界系，按最终分辨率体素平均（均值点 + 法向 + 权重），写入磁盘。Finalize 中 BA 修正标记点地图后，用"分片期间可见标记点在旧地图和新地图中的坐标"求一个刚体变换（Kabsch），整体修正这个分片，再合并所有分片。

为什么成立：本方案的每帧位姿都直接对全局标记点地图求解，没有帧间累积漂移；BA 改变的是地图本身。一个分片在 0.5 s 内看到的基本是同一批标记点，地图修正对它近似是一个刚体变换，误差来源只有分片内部的标记点修正不一致，可用分片长度控制。P5 用仿真真值量化这个误差，再定默认分片长度。

存储：分片记录数取决于原始点数除以分片内的去重倍数 d，而不是最终表面积。每条记录压缩到约 12 B（块内 3×uint16 偏移 + 八面体编码法向 + 权重）：

```text
分片存储 ≈ 实际扫描秒数 × 360 万点/s ÷ d × 12 B
d≈4 时：约 11 MB/s，约 39 GB/小时；3 小时满速连续扫描约 120 GB
```

d 需要在 P5 用仿真轨迹实测。5000 万点的最终规模与"3 小时满速"差了约 800 倍冗余，说明实际扫描大部分时间在重复扫同一区域或暂停，此时按标记点集合切分会让 d 远大于 4。磁盘预算超限时的退路：把可见标记点集合重合度很高的相邻分片提前合并（它们的修正变换几乎相同）。

否决的方案：

- 保存原始点：470 GB。
- 不做最终重算，直接用预览结果：BA 修正无法作用到点上，精度达不到。

### 2.2 Main 图

```text
cam_source ──frames(双目两张图,一个 Packet 两个 payload)──┬──► laser_extract_L ──┐
 (DedicatedThread, 可绑核)                               ├──► laser_extract_R ──┼──► laser_recon ──points3d──┐
                                                         └──► marker_detect ────┴──► marker_recon ─markers3d─┤
                                                                                                             ▼
                                                                                 tracking (拼接, ExactKey on sequence)
                                                                                     │ posed_frame
                                                              ┌──────────────────────┴───────────────────┐
                                                   (DropOldest)│                              (Block)    │
                                                               ▼                                          ▼
                                                        preview_fusion                            fragment_fusion
                                                               │ (Coalesce)                               │
                                                               ▼                                          ▼
                                             graph output "preview" → on_output → 应用渲染器       fragment_store (磁盘)
```

标记点与激光同帧曝光，标记点内部的条纹点要剔除。为了让三个识别节点互不等待、并行运行，`laser_extract` 不用标记点做掩膜，只提取条纹；剔除放在 `laser_recon`：它的 Input Group 同时接收 L/R 条纹和 `markers2d`（ExactKey on `sequence`），落在标记点椭圆内的条纹点丢弃。

无环：全局标记点地图是 tracking 的私有状态，不回流。

P3 落地的是 tracking 之前的部分（`scanner/graphs/main_graph.cpp`，`build_main_graph()`）：节点 `source`、`extract_left`、`extract_right`、`detect`、`laser_recon`、`marker_recon`、`tracking`，图输出 `posed_frame`，所有边 Block、容量默认 2。源默认是 `scan.frame_replay`（回放 `fe_scan_sim` 预渲染的帧），也可换成 `scan.sim_source`；真机源在 P6。preview_fusion、fragment_fusion 在 P4、P5 接到 `posed_frame` 后面。

P4 接上了 `preview_fusion`（节点名 `preview_fusion`）：tracking → preview_fusion 是 DropOldest 边（容量同其他边），图输出 `preview` 与 `posed_frame` 并列。`preview` 输出用 Coalesce、容量 1，合并函数是 `preview_delta_coalesce()`。容量取 1 的原因（引擎 `edge_queue.cpp` 的语义）：没有合并函数时 Coalesce 会用新包替换最新的包，会丢块，所以必须提供合并函数；容量 > 1 时字节数超过 `max_bytes` 会裁掉最旧的包，同样丢块；容量 1 时队列里最多一个增量，新增量到达就和它合并，不会丢。一个例外：增量后面排着控制包（watermark 或 barrier）时，新到的增量会挤掉较旧的那个，这时渲染端通过增量编号看到缺口（`PreviewMirror::apply()` 返回 `FailedPrecondition`）；扫描节点不发这两种控制包，所以目前不会出现。合并结果放在 1–256 MiB 的缓冲池里；渲染端长时间停顿使合并结果超过 256 MiB 时，单独分配一块正好大小的缓冲，而不是让 run 失败（审查发现，有回归测试）。每次合并都复制整个并集，渲染端持续跟不上时合并开销随积压增长。`posed_frame` 输出仍是 Block。

### 2.3 节点契约

| 节点 | 输入 / Matcher | 输出 | 并发 | StateKind |
|---|---|---|---|---|
| `scan.camera_source` | — | `frames`：2 个 payload，`sequence` = 触发帧号 | DedicatedThread | Stateless，`NotRecoverable` |
| `scan.sim_source` | — | 同上，另带真值位姿（metadata） | DedicatedThread | Stateless，`Offset` |
| `scan.frame_replay`（P3） | — | 同上；按 `fps` 回放预渲染帧，`event_time` = 虚拟相机的采集时刻 | DedicatedThread | Stateless，`NotRecoverable` |
| `scan.laser_extract`（L、R 各一个实例） | `frames`，取第 0 / 1 个 payload | `stripes2d`：条纹中心 + 法向 + 宽度 + 连通段编号 | InstanceSerial，节点内用 Thread Service 按图像条带并行 | Stateless |
| `scan.marker_detect` | `frames` | `markers2d`：L/R 两组椭圆 | InstanceSerial，节点内并行 | Stateless |
| `scan.laser_recon` | `stripes2d_L`、`stripes2d_R`、`markers2d`，ExactKey on `sequence` | `points3d`：相机系点 + 光平面编号 + 质量 | InstanceSerial | Stateless |
| `scan.marker_recon` | `markers2d` | `markers3d`：相机系坐标 + 双目 2D 观测 | InstanceSerial | Stateless |
| `scan.tracking` | `points3d`、`markers3d`，ExactKey on `sequence`，超时丢帧并计数 | `posed_frame`：点 + 标记点 + 位姿 + 状态(ok/lost) | InstanceSerial | Checkpointable：标记点地图、标记点观测流（Freeze 导出 `marker_map`、`marker_obs`）。P3 先用 RunScoped（每次 run 从空地图开始），Checkpointable 和 Freeze 导出在 P5 |
| `scan.preview_fusion` | `posed_frame`（lost 帧不融合；世界纪元变化时清空状态） | `preview_delta`：变化的体素块，每块带全部体素，带增量编号；首个增量和纪元变化后的首个增量带 reset | InstanceSerial | RunScoped（每次 run 从空网格开始） |
| `scan.fragment_fusion` | `posed_frame` | `fragment`：完成的分片（体素记录 + 分片期间可见标记点 ID） | InstanceSerial | RunScoped（当前分片）；扫描停止时在 `flush()` 中输出未完成的最后一个分片（排空发生在 Freeze 之前，它不是 Freeze 参与者） |
| `scan.fragment_store` | `fragment` | — | InstanceSerial | Persistent：追加写文件，Freeze 发布 `fragment_store` 文件工件 |

边策略：

| 边 | 策略 | 理由 |
|---|---|---|
| cam_source → 三个识别节点 | Block（三条边） | 丢帧只发生在一处：相机 SDK 回调把帧放进 `cam_source` 内部的小环形缓冲（满则覆盖最旧帧并计数），节点被反压时不 emit。若三条边各自 DropOldest，三路会丢掉不同的帧，下游 ExactKey 大量配不上、每次都要等超时 |
| tracking → preview_fusion | DropOldest | 预览可降级 |
| tracking → fragment_fusion → fragment_store | Block | 最终结果的数据源，不得丢；持续反压说明机器跟不上，应报警而非静默丢 |
| preview_fusion → 输出 | Coalesce（合并脏块集合，容量 1，合并函数 `preview_delta_coalesce()`），通过 `GraphBuilder::add_output(name, from, EdgeOptions)` 设置 | 丢增量会让渲染端缺块。DropOldest 丢的是融合前的帧（只让预览少几帧的点），Coalesce 合并的是融合后的增量（不丢块）；节点在 `sequence` 上统计跳号，`export_snapshot` 返回 `sequence_gaps` |

接口落点（已核对头文件）：

- ExactKey 的键用 `PacketField::sequence()`（`input_group.h:297`），帧号放在包头 `sequence`，不需要复制到 metadata。
- 所有端口用 `TrafficClass::Data`（允许任意策略，`node.h:104`）；`Preview` 类默认 LatestOnly、只留一包，不适合增量。
- 标定：Prepare 发布 `calibration` 工件，Run Plan 用 Artifact 绑定给 Main；节点在 `prepare()` 中通过 `LifecycleContext::phase().input_artifact("calibration")`（`node.h:548`、`phase_context.h:103`）读取并解析。P2 定下的回退规则（`laser_recon`、`marker_recon` 相同）：有绑定的 `calibration` 工件就用它（内存工件读内容，文件工件读其 `uri`），否则读参数 `calibration_path` 指向的 `calibration.bin`（`encode_calibration` 格式，`fe_scan_sim` 写出；没有 Prepare 阶段的图和测试用这条路）；两者都没有时 `prepare()` 返回 `FailedPrecondition`。解码后用 `validate_calibration()` 检查（`laser_recon` 还要求至少一个光平面），错误信息带上来源，`prepare()` 失败。输入图像尺寸与标定不一致时 `process()` 返回 `InvalidArgument`，run 失败。

Operation：`tracking.reset_map`（清空扫描）、`preview_fusion.export_snapshot`（导出当前点云：参数 `path` 非空时写二进制 PLY，每体素一个点 `float x y z nx ny nz weight, ushort frames`；返回 blocks、voxels、digest、world_epoch、frames_fused、frames_lost、deltas、resets、sequence_gaps）。

### 2.4 关键算法

**激光条纹提取（S-1）**：先按行/列粗扫找亮度峰所在的窄带 ROI，只在 ROI 内做 Steger（Hessian 求条纹法向和亚像素中心），避免对整幅图做高斯卷积。连通成段，段内点共享后续的光平面判定。

**双目多线匹配 + 重建（S-2）**：多条激光线的难点是左图一段条纹对应哪条光平面、右图哪段条纹。做法：对左图一个条纹段的每个点，依次与每个标定过的光平面求交得到候选三维点，投影到右图，检查附近是否有右图条纹点（极线约束）；以段为单位投票选出唯一一致的光平面编号，歧义段丢弃。最终点由双目三角化得到（比单目 + 光平面更准），光平面只用来消歧。落在标记点椭圆内的条纹点剔除。

P2 实现时补充的约束（只靠“投影附近有右图条纹点”歧义太多）：一个光平面假设要通过三项检查才算一票：右图对应点取极线与右图条纹局部直线的交点，它离光平面预测点不超过 0.5 px；右图条纹方向与光平面预测的方向（光平面与“左相机中心 + 左图切线”平面的交线）相差不超过 10°；条纹与极线夹角不小于 10°。每段最多取 16 个均匀分布的点投票（控制耗时，实测不改变结果），得票最多的光平面需达到投票点的一半且次高票不超过它的 1/4，否则整段丢弃。仿真上剩下约 0.23 % 的错误点来自遮挡：左图看到近处表面上的光平面 j，右图在同一位置看到的却是后方表面上的光平面 k，两个假设都精确自洽（残差约 0.0002 mm），单帧几何无法区分；留给 tracking / 融合阶段按多帧一致性剔除。

**标记点识别与重建（S-3、S-4）**：阈值 → 连通域 → 形状过滤（面积、圆度、长短轴比，排除细长的激光条纹）→ 边缘点亚像素化 → 椭圆最小二乘拟合取中心。双目按极线匹配后三角化。

P2 补充：（1）边缘点沿径向射线取亮度下降的质心；射线外侧偏亮、不平或边缘过宽（附近有激光条纹或明暗交界）时该射线及其两侧 4 px 弧长内的射线不用，剩余覆盖不足 25 % 的标记点不输出。（2）同一极线上的两个标记点可能互相配错：要求两幅图按三角化深度推出的标记点半径都与已知直径（参数 `marker_diameter_mm`，默认 6 mm）相符（容差 10 %，偏离光轴时按 1/cosθ 放宽），仍有多个候选时只保留极线残差明显最小（领先 0.25 px）的一对。（3）倾斜圆盘的椭圆中心不是圆心的投影（20 px 半径时偏差可达约 0.1 px，三维误差约 0.02 mm）：由两幅图的二次曲线各求两个候选圆盘法向，取两相机一致的一对，用法向消失线对二次曲线的极点作为圆心像点再三角化。

**拼接（S-5）**：

1. 有上一帧位姿时，用它预测地图标记点在当前相机系的位置，最近邻配对（快路径）。
2. 无上一帧或快路径失败：用标记点两两距离签名在全地图中检索候选，RANSAC 取三点 + Kabsch/SVD（重定位）。
3. 用全部内点精化；公共点少于 4 个或残差超阈值 → 本帧标为 lost，不融合。
4. 新标记点在世界系下被 ≥2 帧一致观测后加入地图；已有点加权平均更新。
5. 选关键帧（可见标记点集合变化明显时）供 BA 使用。

P3 实现时定下的规则（`scanner/src/track/tracking.cpp`，库函数 `MarkerTracker`，节点 `scan.tracking` 只是包装）：

- **世界系**：地图为空时，第一个有 ≥ 6 个可用标记点（`min_bootstrap_markers`）的帧定义世界系（位姿取单位阵），它的标记点作为候选点进入地图。比 4 个多要求两个，是为了让开头就有足够的点做后续匹配。`tracking.reset_map` 清空地图、世界纪元（`world_epoch`）加 1，下一个合格帧重新定义世界系；`posed_frame` 带纪元号，下游据此区分。
- **快路径**：只在上一帧成功定位且帧号间隔 ≤ 3 时用上一帧位姿预测；配对要求 6 mm 门限内恰好一个目标点，并且一对一（两个帧标记点抢同一个地图点则两者都不用）。快路径不做歧义检查，前提是帧间运动远小于标记点间距；规则网格（间距 s）上预测偏差超过约 s/2 时可能整体错位一格。180 fps 下 s = 20 mm 对应 1.8 m/s，手持扫描达不到，所以不加检查。
- **重定位是确定性的**：不随机采样，而是枚举。签名 = 地图点到半径 400 mm 内其他目标点的距离（排序）；帧标记点取最近的 8 个距离去投票，至少 2 票的地图点作为候选，最多保留 8 个；如果并列第一的候选超过 8 个（重复排列），该帧标记点不用，因为任意截断可能只留下错误的候选。候选最少的 12 个帧标记点组成三角形（边长 ≥ 10 mm），候选三元组距离一致（容差 0.5 mm）时 Kabsch 得到假设，按“落在 1 mm 内恰好一个目标点的帧标记点个数”打分。同一输入总得到同一结果，测试可复现。
- **歧义判定按对应关系，再核对位姿**：两个假设有 ≥ 3 个帧标记点指派到相同的地图点，并且两者把每个帧标记点变换到世界系后相差不超过 6 mm，才算同一个位姿；只比较位姿差（严格阈值）时，三点拟合受噪声影响，同一位姿会被当成两个，导致误判歧义。第二个条件是审查中补上的：共享的 3 个对应点共线时（如沿一条直线排列的标记点），绕这条线翻转 180° 的位姿保留这些对应、却把线外的点换到镜像位置，只看对应关系会把它们合并，漏判歧义。最优假设之外另有不同位姿的得分 > 最优的 0.6 倍时判为歧义，本帧 lost。对称排列（网格、矩形、正方形）因此给出 lost，不会给出错误位姿。
- **精化**：4 次迭代，第一次门限 2 mm（4 × 内点门限），之后 0.5 mm；Huber 权重的拐点取 0.01 mm（原定 0.05 mm 时 σ = 2 的平移 RMS 为 0.0505 mm、旋转 RMS 0.011°，略超目标；0.01 mm 时噪声大的标记点权重更低）。内点 < 4 个或 RMS > 0.15 mm 则 lost。
- **地图**：已确认点按 Huber 权重加权平均更新；未匹配的帧标记点若 0.5 mm 内有候选点就记为它的又一次观测，6 mm 内什么都没有就成为新候选；被观测 2 次的候选成为确认点。一个点只接受帧号比它上次观测更新的帧的观测（重复送来的同一帧不算第二次观测）。同一帧内与另一个标记点相距 ≤ 6 mm 的标记点不建候选（重复点或鬼影成对出现时，两者会互相挡住匹配，永远无法确认）。一帧超过 1024 个标记点直接 lost（重定位的距离表是 n × n）。确认点不足 4 个时候选点也参与匹配（开头几帧）。
- **关键帧**：本帧内点集合与上一关键帧的 Jaccard 重叠 < 0.7 时记为关键帧，保存内点观测，供 P5 的 BA 使用。
- **lost 帧**也输出 `posed_frame`（状态 lost、位姿无意义），下游自行跳过，这样帧序完整、丢帧可见。
- **精度依赖分辨率**：位姿精度主要受标记点三维误差限制。640×480 时标记点三维残差约 0.07 mm，平移 RMS 约 0.25 mm，达不到 0.05 mm 的目标；所以精度测试用 1600×1200（§9 的数字）。真机分辨率确定后（§10 第 1 项）需要复核。

**预览融合（S-6①）**：稀疏体素哈希，分辨率 max(0.5 mm, 输出点距)，每体素累积点和法向；每帧把改动的体素块标脏，输出脏块。预览只显示点云，用法向着色的点精灵渲染，视觉上接近面片。

P4 的实现（`scanner/src/recon/preview_fusion.cpp`，`flowengine_scanner/preview.h`）：

- **网格**：体素 0.5 mm，8³ 体素一块；块放在开放寻址哈希里（线性探测，按块坐标混合取键）；每块有 512 项的稠密体素索引，以及“已占用”“自上次增量以来收到点”两个位掩码。一个点的代价是一次块查找（通常与上一个点同块）加一次数组访问。体素存点的运行均值、指向相机的视线方向之和、权重（点数）、贡献点的不同帧数（饱和于 65535）和法向。
- **法向**：Points3D 不带法向，单条条纹只给出沿条纹的切向，所以法向在输出块时拟合：取半径 `normal_radius`（默认 1，即 3×3×3）内各体素均值的协方差，最小特征值对应的特征向量，朝向传感器（与视线方向之和点积为正）。3×3 对称矩阵特征值用闭式解，特征向量取 A−λI 两行叉积中最长的一个。样本少于 4 个或邻域近似一条线（中间特征值 < 0.01 × 最大特征值）时保留上一次的法向。只重拟合收到新点且权重比上次拟合时翻倍（或还没有法向）的体素；邻块按需查找。半径 2 时法向更全（内点有法向的比例 98.4 % 对 93.9 %），但耗时约翻倍（中位数 0.76 对 0.43 ms），所以默认 1。
- **增量**：每个变化的块带全部体素发送（不是增量值），应用增量就是替换这些块。两个相邻增量合并时保留两者的所有块，新内容覆盖旧内容，所以无论合并多少次，渲染端应用收到的每个增量后都和生产端完全一致。增量从 1 编号，合并后的增量覆盖 [first_delta, last_delta]，渲染端据此发现缺口。编码有版本号（"FEPV"，版本 1，52 字节头，体素 32 字节），解码器拒绝截断、多余字节、未知标志、重复块、越界坐标、非递增体素序号等。块内容的哈希按 FNV 计算，点云摘要是各块哈希之和，与顺序无关，生产端快照和渲染端镜像用它比较。
- **离群点**：错配光平面的点（距表面 ≥ 17 mm）会在多帧里重复出现，预览不剔除（预览要求低延迟，不做跨帧一致性检查）；它们在体素里的比例见 §9 P4 行。最终结果的去噪在 Finalize（P5）。

**分片融合（S-6②）**：同上，但用输出分辨率，分片结束时整体输出并清空。

## 3. Finalize 图

```text
inputs(工件绑定)：calibration, marker_map, marker_obs, fragment_store
   ▼
scan.bundle_adjust     Finalize 的源节点，读 marker_map / marker_obs / fragment_store 索引
                       变量：标记点三维坐标 + 关键帧位姿；残差：标记点双目 2D 重投影误差（Huber）
                       解法：Levenberg–Marquardt，Schur 消去位姿，在标记点上的约化系统用 PCG（块 Jacobi 预条件）
                       先输出一次 marker_map_final，再逐分片输出 fragment_correction（分片 ID + 刚体变换，
                       由分片可见标记点的 新/旧 坐标 Kabsch 求得）
   │ fragment_correction (Block)
   ▼
scan.fragment_merge    按分片 ID 从 fragment_store 工件读分片数据，按修正变换后合并进全局体素哈希（输出分辨率）
   ▼
scan.outlier_filter    统计离群点去除（体素邻域）
   ├──► scan.mesher    由带法向的点生成窄带 TSDF，按块 Marching Cubes，块边界顶点去重
   └──► scan.quality   BA 前后标记点重投影 RMS、分片修正量分布、覆盖率
   ▼
发布：final_cloud.ply, final_mesh.ply, marker_map_final, report.json（阶段提交时原子 rename）
```

BA 是一次可能持续数分钟的激活：`scan.bundle_adjust` 显式设置 `NodeOptions::activation_timeout_ns`（默认 30 分钟，可配置），迭代循环中检查取消，`on_cancel()` 时提前返回。

BA 选 PCG 而不是稀疏 Cholesky：自研稀疏 Cholesky 需要填充优化排序（AMD 等），风险高；PCG 只需要块矩阵乘法，大规模 BA 中常用。代价是收敛依赖预条件，P5 用仿真数据确认迭代次数。

Finalize 失败后 Run 结果为 `MainSucceededFinalizeFailed`；`Engine::rerun_phase`（`run_plan.h:112`）可以只重跑 Finalize，不需要重新扫描。

## 4. 渲染

引擎不画图。`preview` 是图输出，应用通过 `RunOptions::on_output` 收到脏块，在渲染线程上传 GPU。第一版在 `scanner/` 下做一个 macOS 最小查看器（Metal 点精灵，按块管理顶点缓冲），只用于演示和验收；产品 UI 由应用自己做。

P4 的查看器在 `scanner/tools/viewer_macos/fe_scan_viewer.mm`：只在 APPLE 上、`-DFE_SCANNER_VIEWER=ON` 时构建，不属于 `fe_scanner` 库，也不在默认测试里。它只用系统框架（Cocoa、Metal、MetalKit、QuartzCore、ImageIO、CoreGraphics），着色器从源码字符串编译。它在进程内跑 Main 图（回放预渲染帧），`on_output` 把增量放进队列，渲染线程取出后解码、按块替换顶点缓冲。窗口模式下拖动旋转、滚轮缩放；无界面模式 `--snapshot out.png --after-frames N` 在收到覆盖第 N 帧的增量后离屏渲染一帧写 PNG，并检查镜像摘要等于 `export_snapshot` 的摘要。

## 5. 性能预算（180 fps，每节点单帧 < 5.5 ms）

| 节点 | 目标 | 手段 |
|---|---|---|
| laser_extract（每路） | < 3 ms | 窄带 ROI + Steger，节点内 4 线程按条带并行 |
| marker_detect | < 3 ms | 降采样阈值找候选 + 原分辨率拟合 |
| laser_recon | < 2 ms | 段级投票，点级三角化 |
| tracking | < 0.5 ms | 快路径最近邻 |
| preview_fusion / fragment_fusion | < 2 ms | 开放寻址哈希，块级脏标记 |

P2 实测（M1，1600×1200，test_part 场景，σ = 2，24 帧，预渲染到内存后单独计时各节点的计算函数，`fe_scan_bench`，RelWithDebInfo）：

| 节点 | 目标 | workers = 0 中位数 / p95 | workers = 3 中位数 / p95 |
|---|---|---|---|
| laser_extract（每路） | < 3 ms | 3.66 / 3.78 ms | 1.58 / 1.84 ms |
| marker_detect（两幅图） | < 3 ms | 7.56 / 7.80 ms | 2.33 / 2.62 ms |
| laser_recon | < 2 ms | 1.45 / 1.56 ms（单线程） | — |
| marker_recon | — | 0.03 ms | — |

识别节点的 `workers` 参数（Thread Service 线程数，默认 3）按图像条带并行，结果与线程数无关。三个识别节点在图中同时运行时共 9 个辅助线程加 3 个激活线程，超过 M1 的 8 核，上表是各节点单独运行的数字，并发时的耗时 P2 没有测。

首要验证项：在 M1 上，节点内并行的识别节点能否稳定 < 5.5 ms。不满足时的顺序：(1) SIMD 优化；(2) 识别节点改用 Metal（引擎已有 Metal 后端和 GpuQueueBound 并发模型）；(3) 降到 120 fps。

P3 整图实测（M1 8 核，`fe_scan_graph`，RelWithDebInfo）：200 帧 1600×1200、σ = 2 的预渲染帧（`fe_scan_sim --fps 120`，约 744 MB，测完删除）由 `scan.frame_replay` 按给定帧率回放 3 遍（600 帧），环形缓冲 4 帧，边容量 2，跑完整个 Main 图到 `posed_frame`。“源端丢帧”是环形缓冲溢出覆盖的帧（唯一的丢帧点）；Input Group 超时丢帧和边丢帧在所有组合下都是 0；输出全部按帧序，600 帧中 598 帧 ok、2 帧 relocalized（回放从第 199 帧跳回第 0 帧时），没有 lost。端到端延迟 = 图输出回调时刻 − 该帧的采集时刻。

| fps | workers | 持续帧率 | 源端丢帧 | 端到端延迟 中位数 / p95 / 最大 |
|---|---|---|---|---|
| 120 | 0 | 119.3 | 0 | 25.5 / 43.3 / 44.3 ms |
| 120 | 2 | 119.9 | 0 | 9.1 / 10.0 / 15.9 ms |
| 120 | 3 | 119.9 | 0 | 8.7 / 10.2 / 27.3 ms |
| 180 | 0 | 120.9 | 191 / 600（31.8 %） | 46.0 / 48.9 / 57.0 ms |
| 180 | 2 | 179.9 | 0 | 7.7 / 8.4 / 13.3 ms |
| 180 | 3 | 179.9 | 0 | 7.3 / 11.2 / 16.1 ms |

并发运行时各节点单帧耗时（`NodeMetrics::latency`，桶精度约 12.5 %，中位数 / p95，ms）：

| 节点 | 180 fps，workers 0 | 180 fps，workers 2 | 180 fps，workers 3 |
|---|---|---|---|
| extract_left | 3.93 / 4.19 | 2.88 / 3.41 | 2.88 / 3.93 |
| extract_right | 3.93 / 4.19 | 3.15 / 3.67 | 3.15 / 4.19 |
| detect | 8.39 / 9.44 | 4.19 / 4.72 | 3.67 / 5.77 |
| laser_recon | 1.84 / 1.97 | 1.70 / 1.97 | 1.70 / 3.41 |
| marker_recon | 0.07 / 0.16 | 0.03 / 0.04 | 0.04 / 0.05 |
| tracking | 0.05 / 0.05 | 0.05 / 0.12 | 0.05 / 0.15 |

上表是最终代码的一次运行。审查修改前的另一次运行结论相同（180 fps 下 workers = 2、3 都不丢帧，workers = 0 丢 32.3 %），但延迟有 1–15 ms 的波动（如 120 fps、workers = 0 的中位数 40.7 ms 对 25.5 ms），说明单次运行的尾部数字只能看量级。源节点的耗时包含它等待下一帧采集的睡眠，不是计算时间，表中未列。单独计时（`fe_scan_bench`，24 帧）tracking 中位数 0.025 ms、p95 0.027 ms，目标 < 0.5 ms。

结论：

- **180 fps 达到**（workers = 2 或 3），不需要 §5 的回退。余量不大：workers = 2 时 detect 的 p95 为 4.7–5.2 ms（两次运行），帧间隔 5.56 ms，只剩 6–15 %。P4 加入预览融合后若不够，按上面的顺序先做 marker_detect 的 SIMD。
- **workers = 0 时 detect（约 8.4 ms）是瓶颈**，整图只有 120 fps，180 fps 下源端丢 32 % 的帧；队列被填满，延迟升到 40–50 ms。丢帧只发生在源端环形缓冲，下游没有丢帧，也没有 Input Group 超时，符合 §2.3 的设计。注意 Block 边限制的是队列深度，不是时间：某一路停顿超过 Input Group 的 500 ms 超时时，该帧也会在 `laser_recon` 或 `tracking` 的组里被丢弃并计数，这次测量中没有发生。
- **P3 时 Main 图默认 workers = 2，P4 改为 3（见下）**（`MainGraphOptions::workers`；节点参数本身的默认值仍是 3）。2 和 3 帧率相同，2 的尾部延迟更短（180 fps 时 p95 8.4 ms 对 11.2 ms、最大 13.3 ms 对 16.1 ms；120 fps 时最大 15.9 ms 对 27.3 ms；修改前的一次运行也是同样的排序），线程也更少（3 个识别节点共 6 个辅助线程，3 时是 9 个，超过 8 核）。2 和 3 的中位数差别在测量误差内。

P4 整图实测（同一套 200 帧、回放 3 遍、环形缓冲 4、边容量 2；Main 图加上 preview_fusion 和 `preview` 输出，输出回调立即返回）。“预览延迟” = `preview` 回调时刻 − 增量所含最新帧的采集时刻。

| fps | workers | 持续帧率 | 源端丢帧 | 融合前丢帧（DropOldest） | 输出合并（Coalesce） | 增量缺口 | 端到端延迟 中位数 / p95 / 最大 | 预览延迟 中位数 / p95 | preview_fusion 中位数 / p95 |
|---|---|---|---|---|---|---|---|---|---|
| 120 | 2 | 120.04 | 0 | 0 | 0 | 0 | 7.66 / 10.15 / 18.53 ms | 8.24 / 11.22 ms | 0.655 / 1.180 ms |
| 120 | 3 | 119.95 | 0 | 0 | 0 | 0 | 7.33 / 9.79 / 38.12 ms | 7.94 / 10.81 ms | 0.655 / 0.918 ms |
| 180 | 2 | 179.95 | 0 | 0 | 0 | 0 | 8.25 / 13.44 / 22.88 ms | 8.55 / 13.55 ms | 0.655 / 1.442 ms |
| 180 | 3 | 178.85 | 0 | 0 | 0 | 0 | 7.85 / 15.61 / 38.79 ms | 8.07 / 16.28 ms | 0.655 / 1.442 ms |

四种组合都是 600 帧按序输出（598 ok、2 relocalized）、600 个增量、0 缺口，渲染端镜像（67812 个体素）与生产端快照完全一致。180 fps 时并发各节点（中位数 / p95，ms，workers 2）：extract_left 3.41 / 4.19，extract_right 3.67 / 4.72，detect 4.72 / 5.77，laser_recon 1.84 / 3.15，tracking 0.05 / 0.16，preview_fusion 0.66 / 1.44。

- **preview_fusion 单帧 < 2 ms 达到**：单独计时（`fe_scan_bench`，24 帧，每帧约 2750 点，integrate + take_delta + 编码）中位数 0.423 / p95 0.453 / 最大 0.508 ms；准确度测试的 240 帧中位数 0.426 / p95 0.582 ms；整图中 p95 0.92–1.44 ms。每个增量约 280 块、169 KiB。
- **180 fps：上表这次运行 workers = 2 下源端 0 丢帧**，没有做 marker_detect 的 SIMD。余量变小：detect 的 p95（5.2–6.3 ms）已接近或超过 5.56 ms 的帧间隔，靠流水线和 4 帧环形缓冲吸收。优化前的一次运行（机器有其他负载，融合 p95 2.88 ms）180 fps 下源端丢 8 帧（workers 2）和 6 帧（workers 3），另一次优化前的运行 0 丢帧，说明结果对机器负载敏感。
- **复测后 Main 图默认 workers 改为 3**：在同一台 M1、有普通后台负载时，最终代码 180 fps 各跑 600 帧三次，源端丢帧 workers = 2 为 11 / 15 / 3 帧（1.83 % / 2.50 % / 0.50 %），workers = 3 为 2 / 0 / 0 帧；detect 的 p95 在 workers = 2 时 5.2–7.3 ms，workers = 3 时 5.2–5.8 ms。所以 `MainGraphOptions::workers` 和查看器默认都改为 3（9 个辅助线程跑在 8 核上，但只有它在重复运行中稳定保持 180 fps）。要拿回余量，下一步是 marker_detect 的 SIMD（§5）。
- **慢消费者**：图测试用 4 ms 一个增量的消费者、每 300 µs 一帧的源（160 点的补丁），典型一次约 71 帧在融合前被 DropOldest 丢弃、约 63 个增量在输出处被合并，渲染端仍逐字节重建出与 `export_snapshot` 写出的 PLY 相同的点云。

## 6. 帧序

tracking 必须按帧序处理；引擎不保证并发节点按输入顺序输出。所以所有流水线节点都是 InstanceSerial（每条链天然有序），吞吐靠两件事：节点间流水并行，节点内用 Thread Service（`LifecycleContext::start_thread()`）做数据并行。

## 7. 代码组织

```text
scanner/
├── CMakeLists.txt          目标 fe_scanner（静态库，含节点；P1 起），选项 FE_BUILD_SCANNER（顶层构建时默认 ON；无第三方依赖，五平台都能编）
├── include/flowengine_scanner/   公共类型：帧、条纹、点、标记点、位姿、分片的 schema 与序列化
├── src/math/               自研：定长矩阵、3×3 SVD（Jacobi）、Cholesky、Kabsch、LM、PCG
├── src/vision/             自研：Steger、连通域、椭圆拟合、双目三角化、多线匹配
├── src/recon/              自研：体素哈希、分片、TSDF、Marching Cubes、PLY 读写
├── src/nodes/              引擎节点（第 2.3 节），register_all()
├── src/sim/                仿真器：mesh + 轨迹 + 标定 → 双目激光/标记点图像 + 真值
├── graphs/                 Run Plan 与图 JSON
├── tools/viewer_macos/     最小 Metal 查看器（仅 macOS）
└── tests/                  doctest；用仿真真值做精度回归
```

`fe_core` 不依赖 `scanner/`。代码写成可移植 C++17，平台相关只有查看器和将来的相机驱动。

## 8. 自研风险

| 部分 | 风险 | 处理 |
|---|---|---|
| 小矩阵、3×3 SVD、Kabsch、LM | 低 | 自研 |
| Steger、椭圆拟合、多线匹配 | 低–中 | 自研，仿真真值验收 |
| BA（Schur + PCG） | 中 | 自研；不做稀疏 Cholesky |
| 体素哈希、TSDF、Marching Cubes | 低–中 | 自研；Marching Cubes 查找表是公开的标准数据 |
| Poisson 曲面重建 | 高（多层网格解算器） | **不做**，用 TSDF + Marching Cubes |
| 相机驱动 | 不可避免依赖厂商 SDK | P6 再做；做成独立节点，必要时用进程插件隔离崩溃 |
| 标定（双目内外参 + 光平面） | 本方案不含标定算法 | 见 §10 问题 2 |

## 9. 实施切片（每片单独 PR，合入后可用）

| 片 | 内容 | 合入后能做什么 | 验收 |
|---|---|---|---|
| P1 | `scanner/` 骨架、数据类型、自研数学库、仿真器（mesh + 轨迹 → 双目图像 + 真值）、`scan.sim_source` 节点。只定义 P1 自己用到的类型（图像、双目标定、位姿、每帧真值）；只有后续切片才消费的 Stripes2D、Points3D、Markers3D、PosedFrame、PreviewDelta、Fragment **不在 P1 定义**，由首个使用它们的切片引入 | 无硬件跑测试 | 仿真图像中条纹、标记点位置与真值一致 |
| P2 | 识别与重建四个节点 | 单帧图像 → 相机系三维点/标记点 | 仿真上三维点、标记点误差低于阈值；M1 上单帧耗时报告。P2 采用的阈值（1600×1200，8 帧，σ = 0 和 2）：条纹中心召回（误差 ≤ 0.3 px）≥ 95 %、中位误差 < 0.1 px（实测 99.4 %、0.002–0.005 px）；未被激光或明暗交界接触的可检测标记点全部检出、中心误差最大 < 0.05 px（σ = 2 时 < 0.1 px），被接触的检出 ≥ 98 %，无误检；三维点内点（≤ 0.5 mm）RMS < 0.03 mm，离群点和错配光平面各 < 0.3 %（遮挡造成，见 §2.4）；未被接触的标记点三维 RMS < 0.02 mm、无错配。“可检测”指两幅图中短半轴 ≥ 3 px 且视线与法向夹角余弦 ≥ 0.35 |
| P3 | tracking + Main 图（仿真源） | 输出每帧位姿和标记点地图 | 位姿误差、丢失与重定位用例。P3 实测（M1，1600×1200，σ = 2，240 帧，test_part 环绕轨迹，世界系 = 第 0 帧相机系，与真值做一次刚体对齐后比较）：240 帧全部定位、0 帧 lost，每帧平均 18 个标记点；平移误差 RMS 0.0184 mm、最大 0.0522 mm（目标 RMS < 0.05 mm），前后半段 RMS 0.0180 / 0.0188 mm，漂移斜率 2.2e-5 mm/帧；旋转误差 RMS 0.00407°、最大 0.01017°（目标 < 0.01°）；地图 45 个点中 43 个确认，误差 RMS 0.027 mm、最大 0.136 mm（目标 RMS < 0.05 mm）；8 个关键帧；跳回第 60、200 帧重定位误差 0.013 / 0.020 mm、0.003° / 0.004°；`track()` 中位数 0.021 ms。合成用例覆盖：两次观测才入图、重复帧不算新观测、同帧相距过近（鬼影）的点不入图、超过 1024 个标记点 lost、少于 4 个标记点 lost、跳帧与间隔、垃圾输入、对称排列（网格、矩形、正方形、沿一行标记点的镜像）lost 而非错位、`reset()`。图测试覆盖帧序、回放丢帧计数、Input Group 超时丢帧、`tracking.reset_map`。整图吞吐见 §5 |
| P4 | preview_fusion + 输出 + macOS 查看器 | 实时看到点云增长 | 180 fps 仿真流下不丢预览块、端到端延迟报告。P4 实测（M1，1600×1200，σ = 2，240 帧经 P2 识别重建和 P3 跟踪，轨迹与真值做一次刚体对齐，体素位置与 test_part 真值 mesh 比较，`normal_radius` = 1）：114006 个体素；内点（距表面 ≤ 0.5 mm）RMS 0.0081 mm、中位数 0.0036 mm、p95 0.0113 mm、最大 0.373 mm；离群点 1920 个（1.68 %），最近的离表面 17.05 mm，全部来自错配光平面（§2.4），在 ≥ 3 帧见过的体素中占 0.79 %；把离群点算进去（每个上限 50 mm）的 RMS 是 5.41 mm。原定目标“RMS ≲ 0.1 mm”只对内点成立，所以测试分别检查：内点 RMS < 0.03 mm、p95 < 0.05 mm，离群点 < 2.5 % 且都离表面 > 5 mm（不会被误认为细节）。法向：93.9 % 的内点有法向，与真值夹角中位数 0.26°、p95 1.96°、0.57 % 超过 30°（目标中位数 < 10°；测试阈值：有法向 ≥ 90 %、中位数 < 2°、p95 < 10°）。覆盖率（已定位帧的真值激光点每 4 个取 1 个，0.5 mm 内有内点体素的比例）92.77 %（阈值 > 0.9）。图测试覆盖：增量按帧序到达、慢消费者下 DropOldest 和 Coalesce 都触发且重建结果与快照逐字节一致、世界纪元变化时 reset、lost 帧不融合。整图吞吐见 §5 |
| P5 | fragment_fusion/store + Freeze + Finalize（BA、分片修正、合并、去噪、网格、报告） | 扫描结束得到最终点云和网格 | 对真值 mesh 的 Chamfer 距离；分片近似误差；`rerun_phase` 重跑 |
| P6 | 真实相机节点 + Prepare（设备发现、标定加载）+ Cleanup | 接真机 | 扫标准件（球棒、平面）对比标称尺寸 |

## 10. 仍需确认

1. **相机**：分辨率、位深、型号/SDK？决定识别节点能否在 5.5 ms 内完成，以及 P6 的驱动工作量。
2. **标定**：已有双目内外参和光平面标定结果吗？格式是什么？如果没有，标定工具需要单独立项（它也适合用本引擎的 Run Plan 做，PRD 场景 B）。
3. **激光线数**：几条线（如 7 / 14 / 26 条交叉线）？影响多线匹配的歧义程度和每帧点数。
4. **扫描占空比**：3 小时里实际满速扫描（激光开、在移动）大约多少时间？决定分片存储是几 GB 还是上百 GB（§2.1）。

## 11. 本阶段不做

- 无标记点的几何拼接（ICP / 特征拼接）。
- 纹理/颜色、实时网格预览。
- Android / iOS / Windows / Linux 的验证（代码保持可移植，第一版只在 macOS 上测）。
- 引擎核心改动。
