# Web Studio

The browser UI of PRD §18.1–18.8 (FR-WEB-001..072), served by `flowengine-service` from the
same origin as the Control API ([control-api.md](control-api.md)): recording (FR-WEB-060/061),
the debugger and version comparison (FR-WEB-062). Interactive replay control is not part of
it: the Control API replays only through `replay.compare`.

```bash
flowengine-service --data-dir ./flowengine-data      # then open http://127.0.0.1:8410/
TOKEN=$(awk '$1 == "admin" {print $3}' flowengine-data/tokens)
```

## Files and serving

| Path | Contents |
|---|---|
| `web/studio/index.html`, `studio.css`, `favicon.svg` | page and styles (derived from the `design/studio/` prototype) |
| `core.js` | logic without the DOM: SSE parsing, resynchronization, layout, collapsing, culling, rates, paging, engine selection (tested by `tests/studio/core_test.js` with Node.js) |
| `dom.js`, `api.js`, `graph.js` | DOM helpers, Control API client and event stream, graph canvas |
| `studio.js`, `editors.js`, `operations.js` | shell, workspace and access; graph, Run Plan and profile editors; publishing and running |
| `recording.js`, `timeline.js` | recording policy panel of the graph editor's record mode; recording timeline and the 录制 view |
| `debugger.js`, `compare.js` | the graph editor's debug mode and its Payload Viewer; the 版本对比 view (replay comparison and shadow runs) |

No build step, no packages and no third-party code: the files are plain scripts. They are
**embedded in `fe_service` at build time** (`cmake/EmbedStudio.cmake` writes them into a
generated C++ source as byte arrays), so the binary needs no files beside it and is
relocatable. Editing a file under `web/studio/` and rebuilding updates the service.

The service answers `GET /` (`index.html`) and `GET /<name>` for exactly the embedded names;
a request path is looked up in that table, never joined to a file system path, so `..`,
percent-encoding, `//` and other names are `404`. Only `GET` is allowed (`405` otherwise), no
token is needed (the page signs in itself), and paths under `/v1/` are always API paths.
`ServiceOptions::studio = false` turns the route off.

Responses carry:

```
Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self';
                         connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'
X-Content-Type-Options: nosniff        X-Frame-Options: DENY        Referrer-Policy: no-referrer
Cross-Origin-Opener-Policy: same-origin                              Cache-Control: no-store
```

No inline script or style is allowed, so the page sets styles through the CSSOM only. Fonts
are local: Archivo and Martian Mono (DESIGN.md §3) are used when installed, system fonts
otherwise (the prototype's Google Fonts link is not allowed by the policy).

## Security (FR-WEB-072, §18.8)

- **Token.** Entered on the sign-in page and sent as `Authorization: Bearer`, also for the
  event stream (a `fetch()` stream, not `EventSource`, so the token never appears in a URL).
  It lives in memory; the user may keep it in `sessionStorage` for the tab ("在此标签页保留"),
  never in `localStorage`. A `401` anywhere signs out with a message.
- **Gateway identity.** Behind a trusted gateway (`flowengine-service --gateway`,
  [control-api.md](control-api.md#gateway-identity)) the Studio first calls `session` without a
  token: when the gateway's headers authenticate, it signs in as the asserted user, sends no
  `Authorization` header, and shows the user, its groups and the gateway in the top bar and its
  grants under 权限与审计. A refused assertion (`403`) is shown on the sign-in page; without a
  gateway the service answers `401` and the token form appears as before.
- **Rendering.** Every element is built with `createElement` and text nodes; server data
  (names, messages, documents) never goes through `innerHTML`.
- **Permissions.** `session` returns the caller's permissions; controls the role lacks are
  disabled and name the missing permission. The service still decides: a `403` is shown with
  the server's message.

## Live state and resynchronization (FR-WEB-070, FR-WEB-071)

`POST /v1/snapshot`, then `GET /v1/events` with `Last-Event-ID: <eventSequence>`; events at or
below the last applied sequence are skipped. A `gap` event, a dropped connection, or more
than 32 s without data (the service sends a keepalive every 15 s) starts over from the
snapshot, with a back-off of 0.5 s to 8 s while the service is unreachable. The sequence is
assigned from each snapshot (not maxed), so a restarted service is followed. While
disconnected a banner says the engine keeps running and shows the snapshot time; the
connection chip in the top bar drops the stream on demand.

A `Recording` event, or a `DiskPressure` event of component `recording`, makes Studio read
`recording.status` once (at most every 300 ms), so a recording started or stopped by another
client or the CLI, or one that stopped by itself, shows at once in every view: the 时间线
tab's REC badge, the 录制 view's list (录制中 / 最近一次) and the workspace's 录制 line. Record
mode's panel still polls for its counters.

A `Cutover` event (it names the graph) makes Studio read the graph's deployments and the
document list again (a membership change published a revision), and a `DomainUpdated` event
reads `engine.info` again, so a cutover, membership change or domain update made by another
client or the CLI shows without a reload.

Warmup (FR-NODE-014) runs inside `deployments.create`, before the deployment exists. While
the 发布 view's 部署 step waits for it, Studio lists the graph's nodes whose latest
`WarmupProgress` event is `Running`: the node, a progress bar when the node reported a total,
the elapsed time and the node's estimate. The list disappears when the call returns. Afterwards
the node inspector's 运行 tab (monitor mode, a deployment selected) shows 预热（Warmup） from the
node's metrics: 已完成 / 失败 with the percentage, elapsed and estimated time, or 节点未上报 for
a node that reported nothing (plugin nodes of process hosts and remote nodes never do).

Metrics are aggregated, not streamed: only the deployment being viewed is polled
(`deployments.metrics` and `deployments.get`, once a second), counters become per-second rates
in the browser, and at most 120 samples per node or edge are kept. The browser keeps the last
1000 events; event, node, edge and audit lists are paged.

## Views

| View | Covers |
|---|---|
| 工作空间 | documents by kind (revisions, drafts, rollback, new), deployments, Run Plan runs, endpoint and capabilities, node types (FR-WEB-001/002) |
| Run Plan | phase flow (Prepare → Main → Finalize, Cleanup lane), phase policies (timeout, retries, skip conditions, Main's freeze and device template, cleanup trigger), Phase Bindings with a live type check against the producing phase's declarations, raw JSON (FR-WEB-010..012) |
| 图编辑 | canvas with node library (`engine.info` node types), port-to-port wiring, Input Group brackets and editor, parameters, domains, edge queue options, validation drawer, revision picker; monitor mode with node state and latency and edge rate, queue, back-pressure and drops; node inspector with parameter provenance, config transactions, Operations and events, the node type's thread model and CPU placement guarantee, its declared output determinism and tolerance, and its Thread Service threads; process, network, serialization and trust boundaries from the compile report (FR-WEB-020..023, 050, 051, FR-PLUGIN-003) |
| 部署与 CPU | engine domains, live domain updates (`domains.update`), CPU topology (package, NUMA, core, SMT, P/E, allowed), Requested / Resolved / Effective with reasons, a domain's memory/NUMA hint (Requested nodes, binding, reasons; `domains.update` sends it back unchanged), Domain inspector (its sparkline plots utilization per 2 s poll from `busyNs`; the table's `utilization` is the average since the domain was created), Deployment Profile editor (FR-WEB-030..032, 052) |
| 发布 | Draft (semantic diff) → Validate → Publish → Deploy → Start for graphs, and Publish → Start for Run Plans; rollback (FR-WEB-040) |
| 运行 | the 状态总览 (see [Status overview](#status-overview)); start, pause, resume, drain, stop, delete; revision cutover and membership changes with the last cutover's report; Run Plan stop-phase and cancel; progress, node and edge status, alerts, events (FR-WEB-041/042) |
| 录制 | recordings under the service's recording root (`recordings.list`) and the timeline of the chosen one (FR-WEB-061) |
| 版本对比 | `replay.compare` of a recording into a base and up to 8 candidate revisions; shadow runs of a deployment (FR-WEB-062) |
| 权限与审计 | role matrix; for admins, tokens (create, shown once; revoke) and the audit log |
| 引擎总览 | engine manager only: every engine with status, address, last poll, API version, role, last error, deployments and Runs (see [Several engines](#several-engines)) |

**Drafts and run controls.** An editor opening a document the cached list lacks reads the list
again first (another client may have created it). `documents.put` has no precondition, so 保存草稿
reads the stored draft again and, when another client created or changed it after it was
loaded, overwrites it only after a confirmation. The 运行 controls are enabled as the engine's
run state machine accepts them (`engine.h`): 启动 when no run is active, 暂停 from Running,
Draining or Drained, 恢复 from Pausing, Paused, Draining or Drained, 排空 from Running, Pausing
or Paused, 停止 in every active state (in Stopping only Immediate or Abort, which escalate).

**Large graphs.** The layout is layered (longest path, barycenter ordering). Node IDs that
share a prefix before `-` (`cam1-undistort`, `cam1-detect`) form a group that collapses into
one node; graphs over 150 nodes open collapsed. Only nodes and edges that intersect the
viewport are in the DOM, and below 50% zoom nodes are drawn without text or ports. Search
dims non-matching nodes and Enter centers the first match.

The status overview scales to 500 nodes (NFR-WEB-002): graphs over 150 nodes open on 仅异常, so a
healthy graph is the tiles and the state strip; only one page of 48 node cards and 20 edge rows is
in the DOM. Measured on a 500-node, 499-edge deployment: the view builds in about 2 ms and is in the
page about 6 ms after (48 cards and 20 edge rows shown), the `deployments.metrics` answer is 314 KiB.

## Status overview

FR-WEB-042: the 运行 view opens on 状态总览 (the first entry of its list), which shows the Run
Plan phases, the nodes, the edges and the alerts on one page, refreshed from the metrics poll
(once a second) and the event stream (250 ms), so a change shows within 2 s (NFR-WEB-001).

- **Run Plan 阶段.** The phase strip (Prepare, Main, Finalize, Cleanup) of the chosen Run (by
  default the newest one still running): each phase's latest `RunPlan` event (state, attempt),
  the current phase and each phase's graph from `runs.get`. The browser keeps the events since
  the page loaded; a phase that began before has no event and says so instead of showing 未开始.
  While the chosen Run has a phase whose graph instance is live, the section also shows that
  instance's node and edge tiles and node strip (`runs.metrics`, polled once a second while the
  Run is not done), named by the phase and its graph; otherwise it says that no phase graph is
  running. Its counters start again with each phase and attempt. The strip only shows state:
  the Run's instance has no monitor view to open.
- **部署.** The chosen deployment (by default the first running one). A Run's phases do not run
  deployments: each runs its own graph instance inside the Run (`runs.get` `phases` names its
  graph), so the Run and the deployment are chosen separately.
  - Tiles: nodes by state, edges by health, the summed Edge push rate with drops, and the
    Thread Service threads of all nodes.
  - A strip with one cell per node (the worst 1200 when there are more), coloured by state; a
    click opens the node in the graph's monitor mode.
  - 节点状态: the nodes worst first, with 全部 / 仅异常 / 预热中 and an ID filter. A node's
    state is derived, because `deployments.metrics` has none: 失败 (errors in the last second, or
    a failed warmup), 曾出错 (errors counted before), 预热中 (inside `warmup()`; the card shows
    the progress from the node's `warmup`), 处理中 (Packets in flight or activations in the
    last second) and 空闲. A card shows the node's Thread Service thread count; its tooltip names
    the node's type, Domain and the type's placement guarantee.
  - Edge 速率与队列: 仅异常 (default) or 全部, worst first: 丢弃 (drops in the last second),
    背压 (a producer blocked for at least 1% of the last second), 队列将满 (depth at 80% of `maxPackets`) or 正常.
  - 关键告警: `Alert` events and warnings and errors of the deployment's graph and Run and of
    the chosen Run, the latest 8.
- **Metrics that stop arriving.** The view says how old the numbers are (more than 3 s: the
  service is unreachable or slow) and keeps polling; it continues by itself when the service
  answers again. The top bar's connection chip and banner are the event stream's.

The deployment's own page (`#/run/<id>`) shows the same node, edge and alert panels under the
run controls; a Run Plan run's page shows its phases, alerts and events.

## Limits

- Node positions are not stored: documents have no layout members, so the layout is computed
  on load (dragged positions last until the page is reloaded).
- The engine's execution domains are created when the service starts (`--profile`) and
  changed one at a time with 在线调整 Domain; profile documents' `executionDomains` are
  edited, validated and published for the next start.
- A phase is retried per `maxRetries` inside a Run; the Control API reruns a finished Run's
  Finalize or Cleanup as a new Run (`runs.rerun`, the 重跑 Finalize / 重跑 Cleanup buttons of
  the Run view, see [Rerunning a phase](control-api.md#rerunning-a-phase)). The buttons are
  off while the Run runs and, for Finalize, after a failed Prepare or Main; when the service
  refuses (an input artifact was removed or expired, Main's State Snapshot was released, the
  plan has no such phase) the toast shows its reason. The new Run opens in the Run view with a
  link to its source, and its phase strip marks the reused phases. The API has no plugin
  management and no per-node log stream; the Studio shows what the API offers. The
  `artifacts.*` commands have no Studio view yet, and the Run Plan editor's binding check
  does not know cross-Run bindings (`crossRun`) and flags them.

## Several engines

Served by an engine manager (`flowengine-service --manage`, [control-api.md](control-api.md#engine-manager)),
the Studio reaches the manager's engine and every peer of its manifest with one sign-in. After
sign-in it calls `engines.list`; a service without `--manage` answers `404` and the Studio is
the single-engine Studio described above (no switcher, no overview, no `engine` member sent).

- **Switcher.** The top bar names the selected engine in a list of every engine with its status
  (在线, 离线, 未授权 when the peer refuses the manager's token, 未知 before the first poll).
  Choosing one selects it in place: the token and the page stay, what was shown of the
  previous engine (deployments, Runs, forms, debug confirmations, recording policies) is
  forgotten, and the current view opens again without its argument (deployment IDs and
  document names belong to an engine).
- **Forwarding.** With a peer selected every command carries `"engine": "<id>"`, except those a
  manager never forwards: `session`, `tokens.*` and `audit.list` stay with each engine's
  service, so 权限与审计 shows the role matrix and, instead of tokens and the audit log, says so
  and offers the local engine (`artifacts.download` has no Studio view). Controls are gated
  by what both allow: the caller's permissions on the manager and the role of the manager's
  token on the peer (`role` in `engines.list`); the services still decide.
- **Deep link.** The selected engine is the page's `?engine=<id>` (outside the hash, so every
  route and link keeps it): `http://127.0.0.1:8410/?engine=b#/run/3` opens engine `b`'s
  deployment 3 after a reload or from a bookmark. An unknown ID, or one on a service without
  `--manage`, shows the local engine and says so.
- **Live state of a peer.** A manager answers `GET /v1/events?engine=` with `501`, so for a peer
  the Studio takes `snapshot` and then long-polls `events.list` from its sequence through the
  manager (each poll returns at the first event or after 10 s; at most two polls a second).
  Status changes therefore show within the event's arrival plus the 300 ms refresh debounce,
  inside the 2-second target (NFR-WEB-001). A `Gap` event or a failed poll starts over from
  the snapshot with a back-off of 0.5 s to 8 s (FR-WEB-071). The local engine keeps the event
  stream. Metrics polling is as for one engine.
- **Offline engines.** The Studio reads `engines.list` every 5 s (the manager polls each peer
  every 5 s and answers from that), so a stopped peer shows 离线 within about 10 s, in the
  switcher and the overview. A peer that cannot be read when it is selected shows a page
  saying the manager cannot reach it (or that it refuses the manager's token) instead of every
  view but 引擎总览 and 权限与审计; it is read again when the manager reports it online. A
  peer that goes offline while selected keeps its last state on screen under a banner. A
  `502` from a command is reported as the engine's connection problem ("may have run" adds:
  check its state before retrying), distinct from the caller's `401` (sign-out) and `403`
  (the message names both roles). Other engines are not affected. Views keep their polls
  (metrics once a second) while the selected peer is offline; the manager forwards each and
  answers `502` after at most its 2-second connect timeout.
- **引擎总览.** Status, address, last successful poll, API version, the manager token's role
  and the last poll error come from `engines.list`; the deployments (by state) and Runs (in
  progress / all) of each engine come from one forwarded `snapshot` per online engine every
  10 s while the overview is open; offline and unauthorized engines are not asked (their last
  counts are shown dimmed). 打开 selects an engine.

## Boundaries in the graph editor (FR-PLUGIN-003)

The graph editor reads `documents.report` for the stored document it shows (the saved draft,
else the current revision; a read-only revision reports itself) and draws its execution
boundaries: a node served by a remote host, a plugin host process or an in-process dynamic
plugin gets a tag (`远程 · <endpoint>`, `进程 · <library>`, `插件 · 进程内`) and an outline;
an edge into or out of a remote or plugin-host node is drawn as a network or IPC edge with an
`S` glyph (its packets are serialized and their payloads copied). A legend explains the marks.
The summary panel lists the boundaries with the boundaries each crosses and the expected
bandwidth; choosing a deployment profile there adds its declared `maxBandwidthBytesPerS`. The
node inspector's 部署 tab and the edge inspector show the same. Unsaved edits are not in the
report until the draft is saved; saving and 校验 refresh it.

The node inspector's 部署 tab (and the 线程 block of its 运行 tab in monitor mode) also shows
the node type's thread model and what its domain's CPU placement covers (FR-CPU-008), from
`engine.info` `nodeTypes` (`threadModel`, `placementGuarantee`), so it needs no saved draft:
`EngineManaged` reads 全部线程 (the entry thread and the node's Thread Service threads),
`NodeManaged` and `ExternalRuntime` read 仅入口线程 (threads the node or its runtime create
are not placed). The same tab's 输出确定性 row shows `engine.info` `determinism` and `tolerance`
(NFR-DET-002): what version comparison applies to the node's outputs. The comparison view
names a comparator picked by such a declaration with the node type and tolerance. In monitor mode the 线程 block lists the node's running Thread Service
threads from `deployments.metrics` with the placement each applied (Effective mode and CPUs,
QoS), whether it belongs to the run or the instance, and whether it predates a domain update.

For a node served by a process plugin or a remote host, monitor mode also shows a 传输 block
in the 运行 tab with the `transport` of `deployments.metrics` (FR-OBS-006): per connection
(控制连接, and 数据连接 for remote nodes) the heartbeat RTT (last, min, mean, max, number of
round trips; 未知 while none was measured or when the peer does not echo the Ping), the
measured send and receive bandwidth over its window, bytes and frames in each direction, and
the cumulative and per-frame serialization and deserialization time. Nodes of one plugin or
peer share the figures. The edge inspector of an edge that crosses the boundary adds a 传输
line (RTT and bandwidth of the connection the activations travel on).


## Recording policy and timeline (FR-WEB-060, FR-WEB-061)

**Record mode.** The graph editor's 录制 mode puts a toggle (a ring, filled when on) on every
edge (an `Edge` recording point), beside every output port (`OutputPort`: each packet once,
whatever the fan-out) and every input port (`InputPort`). Points are listed in the right-hand
policy panel with their level (Header only, Header + Metadata, full Payload). The panel also
sets whole-run (`Run`) and phase (`Phase`) points of the graph, the timeline and artifact
manifest points, filters (stream keys, devices, frame IDs, event times — the form takes
integers up to 2^53, the browser's exact range; the Control API takes the full 64-bit
range — and 1-in-N sampling),
continuous or triggered mode with the pre/post window, ring bounds and the error codes that
trigger, and capacity, write bandwidth, retention, segment count, disk-full and queue-full
policies, and the compression (无, or `fe.lz`). The capacity is required (FR-REC-005): a size
in MiB, or 不限容量 ticked to send `"unbounded"`; 校验策略 and 开始录制 refuse an empty one with
a warning, as the engine would. Expression filters and encryption are shown disabled: the
engine has no expression filter, and recording encryption is out of milestone C scope
(`docs/plan-milestone-c.md`). The timeline's recording details name the compression codec
and its version (format 1.6). 校验策略 calls `recording.validate`; 开始录制 calls
`recording.start` with the policy (`record` permission; the button is disabled and names the
permission otherwise). The panel shows the active recording's counters (polled once a second
while it runs), stops it, and loads its policy back into the form.

A recording covers graph instances created after it started: the panel's 部署当前版本并启动
creates a deployment of the current revision and starts it (`publish` and `operate`). The
editable policy is kept per graph while the page lives; it is not stored on the service.

**Timeline.** The editor's drawer (时间线 tab, opened by record mode) and the 录制 view show a
recording's timeline with lanes for phase and run-state transitions, Packets, errors,
Barriers (Barrier control packets and checkpoints), Config Epoch commits, Operations and other
events and markers. The browser never loads a whole recording: the Packet lane is the
service's overview of the visible window (`buckets`, estimated from the chunk index), and
entries are fetched page by page (300 per call, at most 5000 held) for the visible window
only; 加载更多 continues from the cursor. The wheel zooms around the pointer, dragging pans,
and the window is refetched 160 ms after it stops moving. Kind chips filter the lanes and the
list (Packets are listed one by one only when their chip is on). Selecting an entry on a lane
or in the list shows its header and metadata, the channel it was recorded on and, through
the recording's clock sync, its wall time; payloads are not shown. The source can also be the
live event stream (the last 1000 events the browser holds), for a run that is not recorded.
An active recording cannot be read until its first segment is written: while recording.status
says it is active, a server error or a lost connection is retried after 250 ms, doubling to
2 s (8 tries, about 12 s) before the error is shown.

## Debugger and version comparison (FR-WEB-062)

**Debug mode.** The graph editor's 调试 mode (also 运行 → 调试, which opens the deployment's
running revision) debugs one target chosen in the top bar: a deployment of the graph or a Run
Plan run in progress (`debug.*` with `deployment` or `run`, [debugging.md](debugging.md)).
打开调试会话 calls `debug.open`; the panel then follows the session with `debug.status`
(permission `read`, not audited) after every `Debug` event and every 2 s while it is open.
Leaving the view does not close the session: 关闭会话 (`debug.close`) removes its breakpoints
and resumes every stop.

- **Breakpoints.** Every node carries a mark left of its header and every edge one at its
  middle; an empty mark adds a node-before (`BeforeActivation`) or `Edge` breakpoint, a filled
  one selects the node or edge, whose breakpoints the panel lists with their hits and a remove
  button. The panel's form adds every kind: node before / after, Edge, Packet ID (optionally
  scoped to an edge or node; the form notes that IDs are set by the producing node and the
  reference sources leave them 0, [debugging.md](debugging.md#breakpoints)), Phase (Run
  targets), each with an optional condition (`frame >= 100 && meta.label == "left"`). The
  canvas is the graph document shown; when the deployment runs another revision the panel
  says so and links to it. A Run's breakpoints name node and edge IDs of the plan's graphs,
  so the canvas marks those of the graph it shows.
- **Stops and steps.** Stops are listed (point, node, packet, the breakpoint or step that made
  them); the held node is outlined and labelled 已停住 and the held edge drawn dashed. A Run
  stop in another phase's graph carries a Graph chip: when no stop is on the canvas the editor
  switches to that graph once per stop (read-only from the Run Plan revision when the graph is
  inline in it, as the run view's 调试 opens it) with the stop selected, and clicking such a
  stop switches too. 继续
  resumes the selected stop (`debug.resume` with its `stop`), 全部继续 every stop; 单 Packet,
  单 MatchBundle, 单次激活 and 单阶段 are `debug.step` `Packet`, `Bundle`, `Activation` and
  `Phase` (Phase only for Run targets and Phase stops).
- **Inspection.** A new stop is inspected once (`debug.inspect`, audited; never polled): the
  held or emitted packet, the MatchBundle, an activation's outputs, matcher candidates and the
  input edges with their first packets, each packet with header and metadata. 只读检查 inspects
  the selected node without a stop (`node`; also in safe mode). The preview size per payload
  (64 B to 4096 B, the service's maximum) and sampling are chosen in the panel.
- **Payload Viewer.** 查看字节 opens a payload in the drawer's Payload Viewer: offset, hex
  and ASCII, 256 bytes a page, and on contiguous previews a little-endian reading as u8, i16,
  u16, i32, u32, f32 or f64 chosen by the user (a packet carries no element type). It states
  how many of the payload's bytes the service returned, and for a sampled preview the stride
  (offsets are positions in the payload). Payloads in device memory are listed as unreadable.
  A payload's NUMA node (`numaNode`) is shown next to its memory domain when it is known.
- **Packet intervention and repro bundles.** 丢弃, 复制 and 替换 act on the packet an Edge or
  Packet ID breakpoint holds in its edge; 注入 appends a packet (header numbers, metadata JSON,
  payload hex) to an input edge of the held node, chosen from the edges the stop's inspection
  lists (so a transfer node the compiler inserted, and the node behind it, offer their real
  input edges, which the document does not show). Unavailable actions are disabled with the
  reason. 生成最小复现包 calls `debug.repro` with the held packet's ID and node prefilled and
  shows the bundle and the command that runs it.

**Intrusive operations.** Before the first breakpoint or step on a target a confirmation says
the run will be marked debug-tainted and how a stop backpressures upstream (once per target
while the page lives); every intervention asks again, naming the edge and what changes. A
tainted run carries a persistent 调试污染 mark in the debug panel and top bar, the run view
(header banner and list), and the workspace's deployment and run tables
(`progress.debugTainted`, `runs.get` `debugTainted`). What is allowed comes from the server:
without the `debug` permission every control is disabled and names it (repro bundles need
`record`); a service started with
`--safe-mode` opens read-only sessions (`intrusive: false`), and the panel disables breakpoints,
steps and interventions saying so (node inspection stays); with `--no-debug` the
`debug.open` error is shown.

**版本对比.** The comparison form takes a recording (default: the active or last one), a graph
with a base revision and up to 8 candidates (graph and revision; empty = current), comparator
rows (`exact`, `float` with absolute / relative tolerance and element type, `pointcloud` with
Chamfer / Hausdorff bounds), pairing, time mode, partial packets and a timeout (≤ 30 s), and
calls `replay.compare` (permission `record`). The result shows the verdict, per revision the
packets, run state and cost (latency sums, payload copies, copied bytes, allocator and queue
peaks) with the candidates' deltas, and per candidate and output the comparator, verdict, both
digests, pairs, unpaired packets, the comparator's metrics and why it failed. The shadow
section shows `shadow.status` of a chosen deployment (counters, per-output pairs and
differences, the last differences), polled every 2 s while it is active; it starts a shadow of
a published revision with comparators, pairing and resource bounds, and stops it, each after a
confirmation stating the cost (about twice the shadowed segment's CPU and memory) and that
production is neither modified nor tainted.

## Cutover, membership and domain updates

The 运行 view of a deployment has 版本切换与成员变更 under the run controls (`publish`
permission; the buttons are disabled and name the permission otherwise):

- **切换版本** (`deployments.cutover`): a revision of the deployment's graph and whether an
  incompatible revision may be downgraded to stop/start. The Control API has no dry run, so
  before the confirmation Studio reads `debug.status` (an open debug session refuses the
  cutover: Studio says so and sends nothing), `shadow.status` (a shadow run ends with the
  cutover) and the semantic diff of the two revisions. A refusal because the revisions cannot
  restore each other's state leaves the run as it was; Studio then shows the issues from the
  deployment's `lastCutover` and offers 以停止/启动方式切换 (`allowStopStart`, after a second
  confirmation that state is lost and sources start over).
- **成员变更** (`deployments.membership`): the device templates (instances with `items`) of
  the revision the deployment runs; items to remove are ticked, items to add are a key and
  parameters as a JSON object. It is disabled while the deployment does not run its graph's
  current revision. A refusal over compatibility offers the stop/start retry as above.
- **最近一次切换**: the deployment's `lastCutover`: outcome, mode, revisions, Membership
  Epoch, switch gap, checkpoint, skipped inputs, the stateful nodes carried, migrated, dropped
  (left) and fresh (joined), the compatibility issues and each step with its duration.

部署与 CPU has 在线调整 Domain (`domains.update`, `configure` permission) for the selected
domain. The update replaces the domain as a whole, so the form starts from its current worker
count, placement, failure policy (`onPlacementFailure`; `Fail` for an engine that does not
report it), requested CPUs and QoS; `lowLatency` is sent unchanged, and the `default` domain takes worker
count and QoS only. After a confirmation that the domain's runs pause while the workers
restart, the result shows the domain before and after, the instances held and for how long;
a refusal (macOS cannot bind CPUs) shows the service's message and changes nothing.
