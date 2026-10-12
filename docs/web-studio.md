# Web Studio

The browser UI of PRD §18.1–18.6 and §18.8, served by `flowengine-service` from the same
origin as the Control API ([control-api.md](control-api.md)). Recording, replay and debugging
screens (§18.7) are not part of it yet.

```bash
flowengine-service --data-dir ./flowengine-data      # then open http://127.0.0.1:8410/
TOKEN=$(awk '$1 == "admin" {print $3}' flowengine-data/tokens)
```

## Files and serving

| Path | Contents |
|---|---|
| `web/studio/index.html`, `studio.css`, `favicon.svg` | page and styles (derived from the `design/studio/` prototype) |
| `core.js` | logic without the DOM: SSE parsing, resynchronization, layout, collapsing, culling, rates, paging (tested by `tests/studio/core_test.js` with Node.js) |
| `dom.js`, `api.js`, `graph.js` | DOM helpers, Control API client and event stream, graph canvas |
| `studio.js`, `editors.js`, `operations.js` | shell, workspace and access; graph, Run Plan and profile editors; publishing and running |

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

Metrics are aggregated, not streamed: only the deployment being viewed is polled
(`deployments.metrics` and `deployments.get`, once a second), counters become per-second rates
in the browser, and at most 120 samples per node or edge are kept. The browser keeps the last
1000 events; event, node, edge and audit lists are paged.

## Views

| View | Covers |
|---|---|
| 工作空间 | documents by kind (revisions, drafts, rollback, new), deployments, Run Plan runs, endpoint and capabilities, node types (FR-WEB-001/002) |
| Run Plan | phase flow (Prepare → Main → Finalize, Cleanup lane), phase policies (timeout, retries, skip conditions, freeze, cleanup trigger), Phase Bindings with a live type check against the producing phase's declarations, raw JSON (FR-WEB-010..012) |
| 图编辑 | canvas with node library (`engine.info` node types), port-to-port wiring, Input Group brackets and editor, parameters, domains, edge queue options, validation drawer, revision picker; monitor mode with node state and latency and edge rate, queue, back-pressure and drops; node inspector with parameter provenance, config transactions, Operations and events; process, network, serialization and trust boundaries from the compile report (FR-WEB-020..023, 050, 051, FR-PLUGIN-003) |
| 部署与 CPU | engine domains, CPU topology (package, NUMA, core, SMT, P/E, allowed), Requested / Resolved / Effective with reasons, Domain inspector, Deployment Profile editor (FR-WEB-030..032, 052) |
| 发布 | Draft (semantic diff) → Validate → Publish → Deploy → Start for graphs, and Publish → Start for Run Plans; rollback (FR-WEB-040) |
| 运行 | start, pause, resume, drain, stop, delete; Run Plan stop-phase and cancel; progress, node and edge status, alerts, events (FR-WEB-041/042) |
| 权限与审计 | role matrix; for admins, tokens (create, shown once; revoke) and the audit log |

**Large graphs.** The layout is layered (longest path, barycenter ordering). Node IDs that
share a prefix before `-` (`cam1-undistort`, `cam1-detect`) form a group that collapses into
one node; graphs over 150 nodes open collapsed. Only nodes and edges that intersect the
viewport are in the DOM, and below 50% zoom nodes are drawn without text or ports. Search
dims non-matching nodes and Enter centers the first match.

## Limits

- Node positions are not stored: documents have no layout members, so the layout is computed
  on load (dragged positions last until the page is reloaded).
- The engine's execution domains are fixed when the service starts (`--profile`); profile
  documents' `executionDomains` are edited, validated and published for the next start.
- The Control API has no manual phase retry (phases retry per `maxRetries`), no Artifact or
  plugin management and no per-node log stream; the Studio shows what the API offers.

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

