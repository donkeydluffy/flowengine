# Control API and `flowengine-service`

The control plane of PRD §5.1 and §13.7: the in-process C++ Control API
(`include/flowengine/control/control.h`, library `fe_control`), its JSON commands
(`include/flowengine/control/commands.h`) and their HTTP/1.1 + Server-Sent Events transport
(`include/flowengine/service/service.h`, library `fe_service`, executable
`flowengine-service`). Web Studio ([web-studio.md](web-studio.md)) and any other remote client
use the HTTP endpoints below; the `flowengine` CLI and embedding applications call the same
commands in process.

```
 Web Studio ──HTTP/SSE──▶ flowengine-service (fe_service) ──▶ ControlPlane (fe_control) ──▶ Engine
                                                                  ▲
                                       flowengine CLI, tests ─────┘
```

`fe_service` only authenticates, parses HTTP and streams events. Permission checks, audit,
redaction and every state change happen in `fe_control`, so the CLI, the service and C++
callers behave the same.

## Build and run

| Option | Default | Builds |
|---|---|---|
| `FE_WITH_SERVICE` | ON on Windows, macOS, Linux (needs `FE_WITH_TEXT`); OFF on Android, iOS | `fe_service`, `flowengine-service` |

`fe_control` is built whenever the CLI or the service is. It needs `fe_text`; it uses
`fe_recording` for recording control when that module is built. `fe_core` depends on
neither module.

```bash
flowengine-service --data-dir ./flowengine-data --port 8410 [--profile deployment.json] \
                   [--plugin <library>]... [--plugin-sha256 <digest>]... \
                   [--plugin-requirement <text>] \
                   [--allow-remote-peer <host>[:<port>]]... [--safe-mode] [--no-debug] \
                   [--manage engines.json] [--gateway gateway.json]
```

The data directory holds `tokens` (owner read/write only), `audit.jsonl`,
`repository/`, `recordings/` and `artifacts/` (file artifacts with their persistent catalog,
see [Artifacts](#artifacts)). On the first start an `admin` token is written to `tokens`:

```bash
TOKEN=$(awk '$1 == "admin" {print $3}' flowengine-data/tokens)
curl -s -X POST -H "Authorization: Bearer $TOKEN" http://127.0.0.1:8410/v1/snapshot
```

`--profile` sets the engine's execution domains (they are fixed while the engine runs) and
connects its remote peers, whose node types documents may then use
([remote-nodes.md](remote-nodes.md)). `--allow-remote-peer` (repeatable) lists the
non-loopback remote peers that profiles published through the API may connect
([remote peer allow-list](remote-nodes.md#remote-peer-allow-list)).
Secrets referenced as `{"secretRef": "a/b"}` resolve from the environment variable
`FLOWENGINE_SECRET_A_B`. `--safe-mode` is production safe mode for debugging: breakpoints and
stepping are refused, read-only inspection stays ([Debugging](#debugging)); it also refuses
`--plugin` libraries without a valid code signature unless `--plugin-sha256` pins them
([plugin-sdk.md](plugin-sdk.md#signatures)); `--no-debug`
refuses debug sessions altogether. `--manage` makes the service an engine manager for the peer
services of a manifest ([Engine manager](#engine-manager)). `--gateway` trusts the user and
groups that the listed gateways assert, mapped to grants
([Gateway identity](#gateway-identity)).

### Remote access and TLS

The service binds to `127.0.0.1` by default and refuses a non-loopback `--host` unless
`--allow-remote` is given. It implements no TLS (FR-SEC-003 lets a trusted gateway terminate
it). For remote access, keep the service on loopback and put a reverse proxy that terminates
TLS (nginx, Caddy, a cloud load balancer) on the same host in front of it. The proxy must
pass the `Authorization` header through, must not buffer `text/event-stream` responses
(nginx: `proxy_buffering off;`) and should allow idle reads longer than the 15-second
keepalive interval. When the proxy also authenticates users (enterprise identity), list its
address with `--gateway` and let it set the user and groups headers
([Gateway identity](#gateway-identity)); it must then remove any such headers the client sent,
since on its connections the service believes them.

## Authentication and permissions

A request is authenticated in one of three ways (FR-SEC-001):

| Mode | Who | How |
|---|---|---|
| Token | any HTTP client | `Authorization: Bearer <token>` (below) |
| Gateway identity | clients behind a trusted gateway (`--gateway`) | the gateway asserts the user and groups in headers ([Gateway identity](#gateway-identity)) |
| Local trust | the CLI and C++ callers in the same process | the caller passes its `Principal` directly; nothing is authenticated |

**Precedence.** On a connection whose peer address is a configured gateway, the gateway's
headers decide and the `Authorization` header is not consulted: a gateway request without a
user header is answered `401`, even with a valid token. On any other connection a token
decides, as before; a request that carries an identity header there is refused (`403`, even
with a valid token, and audited). Local trust is in-process and never sees HTTP.

Every request except `GET /v1/health` needs a credential, checked as soon as the headers
arrive (before `100 Continue` or any body is read). Browsers'
`EventSource` cannot set headers, so `GET /v1/events` also accepts `?token=<token>` (prefer a
`fetch()` stream with the header; query strings can end up in proxy logs). A missing or
unknown token is answered `401` with `WWW-Authenticate: Bearer` and recorded in the audit
log. Tokens are compared in constant time.

Each token belongs to a principal with one role. A role grants a fixed set of permissions;
each command needs exactly one:

| Role | read | operate | configure | publish | debug | record | admin |
|---|---|---|---|---|---|---|---|
| `read-only` | ✓ | | | | | | |
| `operate` | ✓ | ✓ | | | | | |
| `configure` | ✓ | ✓ | ✓ | | | | |
| `publish` | ✓ | ✓ | ✓ | ✓ | | | |
| `debug` | ✓ | | | | ✓ | ✓ | |
| `admin` | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ | ✓ |

`debug` covers debug sessions (breakpoints, stepping, inspection, packet intervention), shadow
runs, diagnostic bundles and artifact downloads; `record` covers recordings (start, stop),
version comparison and repro bundles, which read recordings. Reading a recording's status,
listing and timeline (headers and metadata, no payloads) stays `read`. There is no command
that deletes a recording.

A call the caller's permissions do not allow fails with `PermissionDenied` (`403`) before its
arguments are read, and is audited (class `Access`). Operations receive the caller's permission
names on the deployment as their permission tags: an Operation whose descriptor requires
`configure` needs a caller holding `configure` there (admin holds every tag). The CLI runs in
local trust mode as `admin`.

On an engine manager, a command forwarded to a peer engine needs the command's own permission
on the manager, and the peer then checks the role of the manager's token there: the caller
gets at most what both allow ([Engine manager](#engine-manager)). A caller whose grants are
limited to resources is refused forwarding (`403`, audited `Proxy`): the peer would only see
the manager's token. `engines.list` and `engines.health` need `read`.

**Upgrade note (E14).** The `debug` permission was split: recording commands
(`recording.start`, `recording.stop`, `replay.compare`, `debug.repro`) now need the new `record`
permission. The `debug` and `admin` roles hold both, so token files, roles, Operation
descriptors that require `debug`, and the CLI's `as` roles authorize exactly as before; nothing
needs to change. A client that gates its controls on the `debug` permission for recording
(as Web Studio did) should use `record`; `session` lists both for the `debug` role. Identity
headers (`X-Forwarded-User`, `X-Forwarded-Groups`, or the names `--gateway` sets) are now
refused from every peer that is not a configured gateway, also when no gateway is configured:
a reverse proxy that sets them in front of a token-authenticated service must stop sending
them or be configured with `--gateway`.

**Upgrade note (Run Plan graphs).** Starting (`runs.start`) or rerunning (`runs.rerun`) a Run
now also needs read on Graph for every graph its plan runs, by the graph's name (a published
plan inlines its graphs, which were checked only with the publisher's rights). A caller whose
grants are limited to resources and that could start a plan without read on its graphs,
including graphs defined inline in the plan, is now refused with `404` `no graph '<name>'`
(audited `Access` with the reason): add read on those graph names to its grants. Tokens, roles
and local trust are unaffected.

**Upgrade note (subgraphs).** Calls that run, deploy or hand out a published graph or plan
(`runs.start`, `runs.rerun`, `deployments.create`, `deployments.cutover`,
`deployments.membership`, `shadow.start`, `replay.compare`, `debug.repro`) now also need read
on Graph for every subgraph its graphs' instances use, by the subgraph's name (a published
graph inlines its subgraphs, which were checked only with the publisher's rights). This
includes subgraphs a graph defines inline. A caller whose grants are limited to resources and
lacks that read is now refused with `404` `no subgraph '<name>'`, as for a missing subgraph
document (audited `Access` with the reason): add read on those subgraph names to its grants.
Tokens, roles and local trust are unaffected.

**Upgrade note (redacted documents).** `documents.get`, `documents.diff`, `documents.report`,
`documents.validate` and `diagnostics.export` no longer return the bodies of inlined subgraphs
(and, for Run Plans, inline graphs) that a caller whose grants are limited to resources may
not read: they are marked `"redacted": true` or do not resolve, as described in
[Per-resource grants](#per-resource-grants). Such a caller can no longer republish a graph it
fetched with an inlined subgraph it may not read: the marker does not decode. `diagnostics.export`
now needs `read` on every resource besides `debug` (a grant of `debug` on every resource does
not include `read`, and the bundle's logs and events are not filtered per resource). Tokens, roles, local trust and callers that may read every inlined name
get exactly the stored documents, byte for byte.

### Gateway identity

`flowengine-service --gateway gateway.json` trusts the identity a gateway (a reverse proxy that
terminates TLS and authenticates users, as in [Remote access and TLS](#remote-access-and-tls))
asserts in request headers. The service does no cryptography: it trusts the headers only on
connections whose peer address is listed.

> **The trust is the peer address, nothing else.** Every client that can open a connection from
> a listed address can assert any user, without a token. Listing `127.0.0.1` (a gateway on the
> same host, the recommended layout) trusts every local process and OS user, and anything a
> local web application can be made to request (SSRF); listing a CIDR block or a shared load
> balancer trusts everything behind it. List only addresses that nothing but the gateway can
> send from (a dedicated host, network namespace or interface), and make the gateway remove
> and set **both** headers on every request: a gateway that passes a client's
> `X-Forwarded-Groups` through lets the client choose its groups.

```json
{
  "addresses": ["127.0.0.1", "10.20.0.0/16", "fd00::/8"],
  "userHeader": "X-Forwarded-User",
  "groupsHeader": "X-Forwarded-Groups",
  "grants": [
    {"user": "alice", "role": "admin"},
    {"group": "line3-ops", "permissions": ["read", "operate"],
     "resources": [{"kind": "Deployment", "name": "line3-*"},
                   {"kind": "Artifact", "name": "line3-*"}]},
    {"group": "viewers", "role": "read-only"},
    {"user": "*", "permissions": ["read"], "resources": [{"kind": "Graph", "name": "public-*"}]}
  ]
}
```

| Member | Meaning |
|---|---|
| `addresses` | required: the gateways' addresses, IPv4 or IPv6, exact (`10.0.0.5`, `::1`) or CIDR blocks (`10.20.0.0/16`, `fd00::/8`); no host names, zones or bits beyond the prefix. Loopback is trusted only when listed (`127.0.0.1`, `::1`): a gateway on the same host must be listed explicitly. An IPv4 entry also matches the peer `::ffff:a.b.c.d` of a dual-stack socket |
| `userHeader`, `groupsHeader` | header names, any case (defaults `X-Forwarded-User`, `X-Forwarded-Groups`); they must differ and must not be one the service reads itself (`Authorization`, `Host`, ...) |
| `grants` | each entry names a `user` (`"*"` = every user) or a `group`, and a `role` or `permissions`, and optionally `resources` ([Per-resource grants](#per-resource-grants)). A user gets the union of every entry that names it, `*`, or one of its groups |

What the service accepts from a gateway peer:

- The user header: exactly one, 1..256 characters from letters, digits and `. _ - @ + : /`.
  None, or an empty value, is `401` (code `Unauthenticated`).
- The groups header: at most one, optional; a comma-separated list, blanks around each item
  trimmed, duplicates dropped, at most 64 groups of the same characters and length. An empty
  item (`a,,b`, `a,`) is refused: a gateway must send short group names, not distinguished
  names that contain commas.
- A second user or groups header, an oversized or malformed value, or a user that maps to no
  grant is `403` (`PermissionDenied`) and audited.
- From any other peer, a request with either header is `403` and audited (class `Access`,
  action `authenticate`, the asserted user and groups as far as they are valid, the peer in
  `gateway`), on every path including `/v1/health` and Web Studio's files: an identity
  assertion is never ignored. A gateway's own assertion on those two (which need no
  authentication) is not evaluated, so a user without grants still loads Web Studio and sees
  why it is refused.

A gateway identity's event stream has no token to be revoked and stays open until the client
or the service goes away; the configuration is read at start. Gateway users and tokens are
different principals even with the same name (a download token issued to one is not redeemed
by the other); audit records tell them apart by `gateway`. An engine manager reaches its peers
with tokens: do not list a manager's address as a gateway on a peer.

### Per-resource grants

A grant's permissions apply to the resources it lists; without `resources` they apply to
every resource. A resource is one of four kinds, named by a name, a prefix ending in `*`
(`line3-*`) or `*` (every resource of the kind); names compare exactly, with case:

| Kind | Resources | Named by |
|---|---|---|
| `Graph` | repository documents of every kind (graphs, subgraphs, Run Plans, deployment profiles, run configs) | the document name |
| `Deployment` | deployments, and Run Plan Runs | a deployment's graph name; a Run's plan name |
| `Recording` | recordings and repro bundles under the recording root | the directory name (without a recording root, a caller whose grants decide must use a plain name: a prefix grant cannot bound a path) |
| `Artifact` | artifacts of the catalog | the artifact name |

There are no projects. Tokens and the six roles are not scoped: a token's role applies to every
resource. A grant scoped to resources is checked as follows:

- Before the arguments are read the caller needs the command's permission on at least one
  resource (the role check above); then the command checks the resource it acts on.
- A resource the caller may not even **read** answers exactly as a missing one
  (`404 NotFound` "no deployment 3", "no graph 'x'", "artifact #4 is not in the catalog";
  "no recording is active" for `recording.stop`, "has no active shadow run" for
  `shadow.stop`), so nothing tells it exists. A resource it may read but lacks the
  permission for is `403 PermissionDenied`. A name the call would create or replace
  (`documents.put`, `deployments.create`, `runs.start`, `recording.start`, the `directory` of
  `debug.repro`) is `403` outside the grants, whether it exists or not. Every refusal is
  audited as `Access` with the real reason in `detail`.
- Lists leave out what the caller may not read: `documents.list`, `deployments.list`,
  `runs.list`, `artifacts.list` (pages fill from the next visible artifacts), `recordings.list`,
  `snapshot` (deployments, runs, and the recording, shown as none), `recording.status`, and the
  events of `events.list` and `GET /v1/events` (a deployment's events by its graph, a Run's
  by its plan; the engine's own events, such as recordings and domains, and `DiskPressure`
  events need `read` on every resource; `Gap` markers reach everyone, so the event
  count shows through). In-process consumers of `ControlPlane::subscribe()` filter with
  `event_visible()` themselves.
- A recording holds the packets of the deployments and Runs created while it was active, and
  the timeline, events and logs of every one that ran meanwhile. Starting one
  (`recording.start`) and reading its contents (`recording.timeline`, `replay.compare`,
  `debug.repro`) need `read` on every resource besides the permission on the recording; without
  it the recording reads as missing. A `Recording` grant alone serves `recordings.list`,
  `recording.status` and `recording.stop`.
- Calls that act on no single resource need the permission on every resource:
  `domains.update`, `diagnostics.export`, `tokens.*`, `audit.list`, and forwarding to a peer
  engine. `diagnostics.export` needs `read` on every resource as well as `debug`: its logs and
  events are not filtered per resource. `engine.info`, `session` and `recording.validate` need `read` on some resource.
- A command that reads other documents needs `read` on each: the profile and run config of
  `deployments.create`, `runs.start`, `debug.repro` and `documents.validate` / `report`; the
  graphs of `replay.compare` and `shadow.start`. A draft cannot inline what its author may not
  read: graph references and subgraph versions it may not read do not resolve when it is
  published, validated, reported or diffed. A published revision keeps what was inlined when
  it was published; a call that runs, deploys or hands out a graph (the calls whose row below
  says "every subgraph") needs read on every subgraph its instances use, by name, whether the
  graph inlined it from the repository or defines it itself.
- Document grants cover a document's source, not what runs. A caller with a permission on a
  deployment or Run sees the graph it runs, expanded: the nodes and edges that come from its
  subgraphs (flat IDs such as `cam__src`) appear in its metrics, events, debug session and
  recordings, whether or not the caller may read those subgraph documents. To keep a
  subgraph's internals from someone, do not give them a permission on the deployments and Runs
  that use it.
- A returned document leaves out what the caller may not read, by name: the inlined subgraphs
  of a graph (and of the graphs a Run Plan inlines) and the graphs a Run Plan inlines. This is
  not a refusal (the call succeeds and nothing is audited), and it does not depend on whether
  a document of that name exists:
  - `documents.get` (a revision or the draft) replaces such a subgraph with
    `{"schemaVersion", "kind", "name", "version", "redacted": true}` and such a plan graph
    with `{"schemaVersion", "kind", "name", "redacted": true}`; `instances` and `phases`,
    which name them, stay. A draft that is not valid JSON is
    returned as it is.
  - `documents.validate` and `documents.report` check the document without them: they do not
    resolve, as when the caller's own draft names them (`subgraph '<name>' has no published
    version <n>`, `no published graph for reference '<name>'`), so the document reports that
    error and the report has no graphs.
  - `documents.diff` folds every entry of an instance whose subgraph the caller may not read
    (its own entries, the flat nodes and edges it contributed and entries that name one of its
    flat nodes `<instance>__...`) into one entry `instances[<id>]` (`graphs[<g>].instances[<id>]`
    in a plan), category `instance`, and every entry of a plan graph it may not read into one
    entry `graphs[<g>]`, category `graph`: `changed` (`added` or `removed` when every folded
    entry was), with `{"redacted": true}` as the value of each side that has it.

`session` returns the caller's `name`, `role` (`"grants"` for a gateway identity),
`permissions` (held on at least one resource), `grants` (`[{permissions, resources}]`),
`groups` and `gateway` (`null` for tokens). Web Studio shows the asserted user and groups and
hides or disables controls by permission; the server still checks every resource.

### Permission matrix

Every command, the permission it needs and the resource it checks (FR-SEC-002):

| Command | Permission | Resource |
|---|---|---|
| `engine.info`, `session` | read | — (any grant) |
| `snapshot`, `events.list`, `GET /v1/events` | read | filtered: Deployment |
| `documents.list` | read | filtered: Graph |
| `documents.get`, `documents.validate`, `documents.report`, `documents.diff` | read | Graph (the document; the profile); inlined subgraphs and plan graphs the caller may not read are redacted |
| `documents.put` | publish | Graph (named) |
| `documents.publish`, `documents.rollback` | publish | Graph |
| `deployments.list` | read | filtered: Deployment |
| `deployments.get`, `deployments.metrics`, `deployments.provenance`, `deployments.watchOperation` | read | Deployment |
| `deployments.create` | publish | Deployment (named by the graph); read on Graph: graph, profile, run config, and every subgraph the graph uses |
| `deployments.delete` | publish | Deployment |
| `deployments.cutover` | publish | Deployment; read on Graph (the graph, and every subgraph the revision uses) |
| `deployments.membership` | publish | Deployment, and read and publish on Graph (the graph); read on every subgraph the graph uses |
| `deployments.start`, `pause`, `resume`, `drain`, `stop`, `deployments.operation` | operate | Deployment |
| `deployments.config` | configure | Deployment |
| `domains.update` | configure | every resource |
| `runs.start` | operate | Deployment (named by the plan); read on Graph: plan, profile, run config, every graph the plan runs and every subgraph those graphs use |
| `runs.rerun` | operate | Deployment (the Run's plan); read on Graph: every graph the plan runs and every subgraph those graphs use |
| `runs.cancel`, `runs.stopPhase` | operate | Deployment (the Run's plan) |
| `runs.list` | read | filtered: Deployment |
| `runs.get`, `runs.wait`, `runs.metrics` | read | Deployment (the Run's plan) |
| `artifacts.list` | read | filtered: Artifact |
| `artifacts.get` | read | Artifact |
| `artifacts.pin`, `artifacts.unpin`, `artifacts.delete` | operate | Artifact |
| `artifacts.download`, `artifacts.export` | debug | Artifact |
| `GET /v1/artifacts/download/<token>` | debug | the principal the token was issued to |
| `recording.start` | record | Recording (named), and read on every resource |
| `recording.stop` | record | Recording (the active one) |
| `recording.status` | read | filtered: Recording |
| `recording.validate` | read | — (any grant) |
| `recordings.list` | read | filtered: Recording |
| `recording.timeline` | read | Recording, and read on every resource |
| `replay.compare` | record | Recording, and read on every resource; read on Graph: base and candidates, and every subgraph they use |
| `debug.repro` | record | Recording (the recording, and read on every resource; the bundle directory, named); read on Graph: graph, profile, run config, and every subgraph the graph uses |
| `shadow.start` | debug | Deployment; read on Graph (the shadow graph, and every subgraph it uses) |
| `shadow.stop` | debug | Deployment |
| `shadow.status` | read | Deployment |
| `diagnostics.export` | debug | every resource, and read on every resource |
| `debug.open`, `close`, `break`, `unbreak`, `resume`, `step`, `inspect`, `wait`, `inject`, `replace`, `drop`, `duplicate` | debug | Deployment (the deployment's graph or the Run's plan) |
| `debug.status` | read | Deployment |
| `tokens.list`, `tokens.create`, `tokens.revoke`, `audit.list` | admin | every resource |
| `engines.list`, `engines.health` (manager) | read | — (any grant) |
| a command forwarded to a peer engine | the command's | every resource |

A build without the debugger (`FE_WITH_DEBUG=OFF`) still checks `debug.open`'s permission and
resource, then answers `501 Unimplemented`; `debug` stays a valid permission in grants.

## HTTP endpoints

| Method and path | Auth | Body | Response |
|---|---|---|---|
| `GET /v1/health` | none | — | `200 {"status":"ok"}` |
| `POST /v1/<command>` | Bearer, or gateway identity | JSON object of arguments (empty = none) | `200` and the command's JSON result |
| `GET /v1/events` | Bearer or `?token=`, or gateway identity | — | `200 text/event-stream` (see Events) |
| `GET /v1/artifacts/download/<token>` | Bearer (the principal `artifacts.download` issued the token to) and the download token | — | `200 application/octet-stream` with `Content-Length`: the artifact's content (see [Downloads](#downloads)) |
| `GET /` and `GET /<file>` | none | — | Web Studio ([web-studio.md](web-studio.md)): the files embedded in the binary, with a Content-Security-Policy; anything else `404` |

Errors have the body `{"error": {"code": "<StatusCode>", "message": "..."}}`:

| Status | When |
|---|---|
| 400 | malformed HTTP or JSON, bad arguments (`InvalidArgument`, `OutOfRange`) |
| 401 | missing or unknown token; a trusted gateway sent no user (code `Unauthenticated`) |
| 403 | `PermissionDenied`; identity headers from a peer that is not a trusted gateway, or a malformed or unmapped assertion |
| 404 | unknown path or command, `NotFound` |
| 405 | wrong method (`Allow` names the right one) |
| 408 | the request was not received within the request timeout (10 s) |
| 409 | `FailedPrecondition`, `AlreadyExists`, `EpochConflict`, `RequiresNewGraphRevision`, `Aborted`, `Cancelled` |
| 413 / 431 | body over 16 MiB / request line and headers over 16 KiB or 64 headers |
| 417 | an `Expect` other than `100-continue` (which is answered with `100 Continue`) |
| 429 | `ResourceExhausted` |
| 501 | `Transfer-Encoding` (send `Content-Length`), `Unimplemented` |
| 502 | engine manager: the peer engine named by `engine` cannot be reached or refused the manager's token (code `Unavailable`) |
| 503 | over 64 connections or 16 event streams, `Unavailable` |
| 504 | `DeadlineExceeded` |
| 505 | an HTTP version other than 1.0 / 1.1 |

Every response carries `Connection: close`: one request per connection. There is no CORS
support; Web Studio is served from the same origin.

## Commands

Arguments are JSON object members; unknown members are rejected. `kind` is `graph`,
`runplan`, `deployment`, `runconfig` or `subgraph`; a `revision` is a number (0 or absent =
current) or `"draft"`. A subgraph's published revisions are its versions: graph instances name
one (`"subgraph": "camera", "version": 2`), a subgraph draft must not set `version`, and a
published graph or Run Plan stores every subgraph it uses inline, so publishing a new subgraph
version never changes it. Validation, reports, diffs and deployments of graphs resolve
instances against the published subgraph revisions; `documents.report` lists each instance's
expansion (`graphs[].instances`: id, item, subgraph, version, path, parameters, flat nodes,
Operations, `minWorkers`), and `documents.diff` compares expansion results (an added device is
one `instance` entry; entries inside an instance carry its `origin`). IDs are the numbers earlier results returned. `flowengine control commands`
prints this list from the binary.

| Command | Permission | Arguments | Result |
|---|---|---|---|
| `engine.info` | read | — | `apiVersion`, `engineId` (the engine's ID in artifact handles), `capabilities`, `domains` (with their [phase activation](#phase-activation)), `topology` (`source`, `cpus`, `notes`), `nodeTypes` (ports, parameters, Input Groups, `threadModel` and `placementGuarantee`: see [Thread model](#thread-model-and-placement-guarantee); `determinism` (`Deterministic`, `OrderOnly`, `Numeric` or `Arbitrary`) and `tolerance` (`{abs, rel}`, zero unless `Numeric`): what replay comparison applies to the node's outputs, see [Version comparison](#version-comparison); `deadline` (`{budgetNs, onMiss}`: the type's default Deadline Hint, see [Deadline Hint](#deadline-hint))) |
| `session` | read | — | the caller's `name`, `role` (`grants` for a gateway identity), `permissions`, `grants`, `groups` and `gateway` (see [Per-resource grants](#per-resource-grants)) |
| `snapshot` | read | — | `eventSequence`, `deployments`, `runs`, `recording` |
| `events.list` | read | `after`, `limit` (≤ 1000), `timeoutNs` (≤ 30 s), `kinds` | `events`, `lastSequence` |
| `documents.list` | read | — | `[{kind, name, hasDraft, current, revisions}]` |
| `documents.get` | read | `kind`, `name`, `revision` | `{kind, name, document}` |
| `documents.put` | publish | `kind`, `name`, `document` (object or text) | `{}` |
| `documents.validate` | read | `kind`, `name`, `profile` (optional, a deployment profile to check against) | the draft's diagnostics (`ok`, `errors`, `diagnostics`) |
| `documents.report` | read | `kind`, `name`, `revision` (default the draft), `profile` (optional) | the compile report: per graph `boundaries` (process, network, serialization and trust boundaries of plugin, plugin host and remote nodes, with crossing edges and expected bandwidth; a plugin host's `sandbox`, and a plugin's or plugin host's code `signature`: `unchecked`, `signed (<signer>)`), `remoteBandwidth`, `copies`, `placements` (each node's domain, concurrency, `threadModel`, `placementGuarantee`, `determinism` and `tolerance`), `schemaMatches` (per edge between ports that declare a schema: `edge`, `schemaId`, `name`, `registered`, `rule` `exact` or `range`, `producerVersion`, `consumerVersion`, `minReadableVersion`; see Schema versions below), budgets, bottlenecks, `validation` |
| `documents.publish` | publish | `kind`, `name` | `{revision}` |
| `documents.rollback` | publish | `kind`, `name`, `revision` | `{}` |
| `documents.diff` | read | `kind`, `name`, `from`, `to` | semantic diff entries |
| `deployments.create` | publish | `graph`, `revision`, `profile`, `runConfig` | `{id}` |
| `deployments.delete` | publish | `id` | `{}` |
| `deployments.list` | read | — | deployments |
| `deployments.get` | read | `id` | `{id, graph, graphRevision, profile, runConfig, progress, result, outputs, lastCutover}`; `progress.membershipEpoch` is the instance's Membership Epoch, `progress.firstOutputNs` / `lastOutputNs` when the run first and last handed a packet to a graph output (monotonic, 0 = none); `lastCutover` the last [cutover](#revision-cutover)'s report (null = none) |
| `deployments.metrics` | read | `id` | `{nodes, edges}`; each node's `threads` (its Thread Service threads), `threadsStarted`, `warmup` (see [Warmup progress](#warmup-progress)) and `deadline` (see [Deadline Hint](#deadline-hint)); a node served by a process plugin or a remote host also has `transport` (see [Transport metrics](#transport-metrics)); each edge has `id`, `policy`, `maxPackets`, `depth`, `bytes`, `peakDepth`, `pushed`, `popped`, `dropped` (packets discarded by a drop policy, including the oldest packets a `Coalesce` edge evicts to stay within its byte bound), `coalesced` (`Coalesce`: arriving packets merged into the newest queued packet), `spilled`, `maxWaitNs` and `backpressureNs` (cumulative counters) |
| `deployments.start` | operate | `id`, `mode` (`ContinuousStream`, `FiniteBatch`) | `{}` |
| `deployments.pause` / `resume` / `drain` | operate | `id` | `{}` |
| `deployments.stop` | operate | `id`, `mode` (`Graceful`, `Immediate`, `Abort`), `timeoutNs`, `escalateTo` | `{}` |
| `deployments.config` | configure | `id`, `expectedEpoch`, `set` (`{node: {param: value}}`), `reset` (`{node: [param]}`), `boundary`, `barrierName`, `timestampNs`, `warmTimeoutNs` (≤ 30 s; 0 = 30 s) | `{epoch, mode, boundary, barrierId, applied, nodes}` |
| `deployments.provenance` | read | `id`, `node` | parameter values and their layers |
| `deployments.operation` | operate | `id`, `node`, `operation`, `args`, `idempotencyKey` | the Operation record |
| `deployments.watchOperation` | read | `id`, `operation`, `timeoutNs` (≤ 30 s) | the Operation record (`504` while it runs) |
| `deployments.cutover` | publish | `id`, `revision` (of the deployment's graph; 0 = current), `allowStopStart` (default false), `timeoutNs` (per step, 1 ns..30 s; default 30 s) | the cutover report (see [Revision cutover](#revision-cutover)) |
| `deployments.membership` | publish | `id`, `instance` (a device template of the deployment's graph), `add` (`[{key, params}]`), `remove` (item keys), `allowStopStart` (default false), `timeoutNs` (per step, 1 ns..30 s; default 30 s) | `{instance, added, removed, fromRevision, revision, previousMembershipEpoch, membershipEpoch, cutover}` (see [Membership changes](#membership-changes)) |
| `domains.update` | configure | `domain` (an `executionDomains` item of a deployment document: `name`, `workers`, `lowLatency`, `maxInflightPerNode`, `placement`, `cpus`, `onPlacementFailure`, `qos`, `memory`, `activePhases`, `useReleasedCpus`), `timeoutNs` (1 ns..30 s; default 30 s) | `{before, after, instances, heldNs}` (see [Execution domains](#execution-domains)) |
| `runs.start` | operate | `plan`, `revision`, `profile`, `runConfig` (a name or a run config document) | `{id}` |
| `runs.cancel` | operate | `id` | `{}` |
| `runs.stopPhase` | operate | `id`, `timeoutNs` | `{}` |
| `runs.rerun` | operate | `run` (a finished Run), `phase` (`Finalize` or `Cleanup`) | `{id}`: the new Run (see [Rerunning a phase](#rerunning-a-phase)) |
| `runs.list` | read | — | runs |
| `runs.get` | read | `id` | `{id, plan, planRevision, outcome, currentPhase, done, status, debugTainted, rerunOf, rerunPhase, phases}` (`rerunOf`, `rerunPhase`: the Run and phase a rerun reran, else `null`; `phases`: the planned phases in execution order, each `{phase, graph, graphRevision}`, see [Phase graphs](#phase-graphs)) |
| `runs.metrics` | read | `id` | `{phase, attempt, graph, graphRevision, nodes, edges}`: the node and edge metrics of the graph instance the Run's current phase executes, `nodes` and `edges` as in `deployments.metrics`; `phase`, `attempt`, `graph` and `graphRevision` are `null` and the lists empty when no phase instance is live (see [Phase graphs](#phase-graphs)) |
| `runs.wait` | read | `id`, `timeoutNs` (≤ 30 s) | `{runId, outcome, status, debugTainted, rerunOf, rerunPhase, phases}`; each phase has `phase`, `state`, `status`, `attempts`, `detail` (why it was skipped, or `reused from run <id>`) and `outputs` (`504` while it runs) |
| `artifacts.list` | read | `name`, `type`, `runId`, `storage` (`Memory`, `File`), `state` (`Ok`, `Missing`, `Damaged`), `pinned` (bool), `after` (an id), `limit` (1..1000, default 100) | `{artifacts, next}` (`next`: the `after` of the next page, 0 = last page; see [Artifacts](#artifacts)) |
| `artifacts.get` | read | `id` | one artifact |
| `artifacts.pin` / `unpin` | operate | `id` | `{}` (unpin: `FailedPrecondition` when not pinned) |
| `artifacts.delete` | operate | `id` | `{}` (`FailedPrecondition` while pinned, bound by a running Run or leased to an export); revokes the artifact's download tokens |
| `artifacts.download` | debug | `id`, `ttlNs` (1 ns..600 s, default 60 s) | `{token, path, expiresInNs, artifact}`: a single-use download (see [Downloads](#downloads)) |
| `artifacts.export` | debug | `id`, `ttlNs` (1 ns..600 s, default 60 s) | as `artifacts.download`, for another engine: `remoteReadable` and `shareableAcrossRuns` artifacts only (`403` otherwise), leased until the token expires (see [Cross-engine artifacts](#cross-engine-artifacts)) |
| `recording.start` | record | `directory` (service: a name under `<data-dir>/recordings`), `level` (`header`, `metadata`, `payload`), `policy` (required for its capacity `limits.maxTotalBytes`, see [Recording policy](#recording-policy)) | `{}` |
| `recording.stop` | record | — | the recording's final state |
| `recording.status` | read | — | `{active, name, directory, policy, packetsRecorded, ..., stopReason}` (the policy in its canonical form; `directory` is the recording's directory under the recording root, the `directory` argument of `recording.start`); `active` is false once the recording stopped by itself, `stopReason` says why |
| `recording.validate` | read | `policy`, `level` | the policy's canonical form, or the error `recording.start` would return; creates nothing |
| `recordings.list` | read | — | `[{name, active, segments, bytes}]`: the recordings under the recording root |
| `recording.timeline` | read | `recording` (a name; absent = the active or last one), `kinds`, `after`, `limit` (1..1000, default 200), `fromTimeNs`, `toTimeNs`, `buckets` (≤ 2000) | `{recording, entries, next, complete, scanned, overview}` (see [Recording timeline](#recording-timeline)) |
| `replay.compare` | record | `recording` (a name; absent = the active or last one), `base` and `candidates` (1..8 of `{graph, revision}`, published revisions), `comparators` (≤ 64), `pairing`, `timeMode`, `allowPartialPackets`, `timeoutNs` (≤ 30 s; 0 = 30 s), `maxComparedPackets` (≤ 100 000; 0 = 100 000), `maxComparedBytes` (≤ 256 MiB; 0 = 256 MiB) | `{recording, timeMode, pairing, pass, base, candidates}` (see [Version comparison](#version-comparison)) |
| `shadow.start` | debug | `deployment`, `graph` (`{graph, revision}`, a published revision), `injections` (≤ 64 of `{fromNode, fromPort, node, port}`), `comparators` (≤ 64, as for `replay.compare`), `pairing` (`frame` default, `order`), `queuePackets`, `maxPending` (1..4096), `maxHeldBytes` (≤ 1 GiB), `workers` (1..16) | the shadow's report (see [Shadow runs](#shadow-runs)) |
| `shadow.stop` | debug | `deployment` | the final report |
| `shadow.status` | read | `deployment` | the report of the active or last shadow run |
| `diagnostics.export` | debug | `includeDocuments`, `includeLogs` | the diagnostic bundle |
| `debug.open` | debug | `deployment` or `run` (an ID) | the session: `{deployment, run, open, intrusive, tainted, breakpoints, stops}` |
| `debug.close` | debug | `deployment` or `run` | `{}` (breakpoints removed, stops resumed) |
| `debug.status` | read | `deployment` or `run` | the session (`open` false when none) |
| `debug.break` | debug | `deployment` or `run`, `kind` (`BeforeActivation`, `AfterActivation`, `Edge`, `PacketId`, `Phase`), `node`, `edge`, `packetId`, `phase`, `condition` | `{id}` |
| `debug.unbreak` | debug | `deployment` or `run`, `id` | `{}` |
| `debug.resume` | debug | `deployment` or `run`, `stop` (absent = every stop) | `{}` |
| `debug.step` | debug | `deployment` or `run`, `kind` (`Packet`, `Bundle`, `Activation`, `Phase`), `stop` (absent = the oldest) | `{}` |
| `debug.inspect` | debug | `deployment` or `run`, `stop` (absent = the oldest) or `node` (read-only, no stop needed), `maxPackets` (≤ 256), `maxBytes` (≤ 4096), `sample` | `{stop, node, packet, bundle, bundleGroup, bundleReason, bundleKey, outputs, candidates, inputs, truncated}` |
| `debug.wait` | debug | `deployment` or `run`, `timeoutNs` (≤ 30 s) | `{stop}` (`null` when none opened in time) |
| `debug.inject` | debug | `deployment` or `run`, `stop` (absent = the oldest), `edge`, `packet` | `{}` |
| `debug.replace` | debug | `deployment` or `run`, `stop`, `packet` | `{}` |
| `debug.drop` | debug | `deployment` or `run`, `stop` | `{}` |
| `debug.duplicate` | debug | `deployment` or `run`, `stop` | `{}` |
| `debug.repro` | record | `directory`, `packetId` and/or `sequence`; `recording`, `graph`, `revision`, `profile`, `runConfig`, `node`, `history`, `lookahead`, `allowPartialPackets`, `expectCode`, `expectMessage` | `{directory, node, type, packet, port, entrySequence, inputs, expected}` |
| `tokens.list` | admin | — | `[{name, role}]` |
| `tokens.create` | admin | `name`, `role` | `{name, role, token}` (the token is shown once) |
| `tokens.revoke` | admin | `name` | `{}` |
| `audit.list` | admin | `after` (a sequence, default 0), `limit` (default 100) | audit records with a sequence above `after`, oldest first; pass the last sequence as the next `after`. Records from before a restart are read back from `audit.jsonl` (see [Audit log](#audit-log)) |

Notes:

- Publishing loads the draft through the builders and stores its canonical form; a Run
  Plan's graph references (`{"file": "x.json"}`) resolve to the current revision of graph
  `x` and are stored inline, so a published revision never changes.
- A draft is based on the revisions that exist when it is put (or last published). A
  [membership change](#membership-changes) publishes a revision without touching the draft;
  `documents.publish` then refuses the older draft with `409 FailedPrecondition`, as
  publishing it would undo the change: get the current revision, apply the draft's edits, put
  the result and publish it. The base is kept in the repository (`index.json`, `draftBase`).
- A deployment instantiates a published graph (Configure → Prepare → InitializeState →
  Warmup) with the deployment profile's and run config's parameter layers; its runs get the
  run config's `Main` input packets. Graph outputs are counted (`outputs`), not collected.
  A deployment document's `executionDomains` are not applied there: the engine's domains are
  fixed when the service starts (`--profile`). Its `remotePeers` are: publishing the profile,
  deploying it (`deployments.create`) or running a Run Plan with it (`runs.start`) connects
  every peer not connected yet before any graph is loaded, as `--profile` does
  (`ControlOptions::connect_remote_peers`, set by `flowengine` and `flowengine-service`). A
  peer that cannot be connected fails that call; the endpoints are in the call's audit
  record. When the service starts with a repository, the current profiles connect their
  peers again (an unreachable peer is logged). A build without remote nodes refuses such a
  profile with `409 FailedPrecondition`. The endpoints and their `trustedNetwork` come from
  the profile, but the service connects a non-loopback peer only if the operator listed it
  (`--allow-remote-peer`, or the service's own `--profile`). Any other peer fails the call
  with `403 PermissionDenied` before anything is connected, and an `Access` audit record
  names it ([remote-nodes.md](remote-nodes.md#remote-peer-allow-list)). The `flowengine` CLI
  applies no allow-list: its caller is the operator.
- A profile's `resourceBudget` (D12, [plugin-sdk.md](plugin-sdk.md#process-plugins)) is
  checked against the engine's plugin hosts and the profile's remote peers before anything is
  connected: `deployments.create`, `runs.start`, `deployments.cutover` and
  `deployments.membership` (which read the deployment's profile again) with a profile that
  exceeds it, or that leaves a budgeted request unbounded, fail with `409 FailedPrecondition`
  listing every contributor; a refused cutover or membership change leaves the deployment
  running as it was. `documents.validate` and `documents.report` with that profile show the same
  problems as `budget.resource-exceeded` / `budget.resource-unbounded` diagnostics. Without a
  budget nothing changes.
- Plugin libraries are named by their file name, never by their path: the `location` of a
  plugin or plugin host boundary in `documents.report` (`libacme.so`), its `copies`, and the
  diagnostics of `documents.validate` and `documents.report` and the budget refusals above
  (`plugin host for 'libacme.so'`). So are the results of `ControlPlane::validate_draft()` and
  `compile_report()`; the CLI's `flowengine validate` and `report` keep the path.
- A build without the debugger (`FE_WITH_DEBUG=OFF`) answers `debug.open` with
  `501 Unimplemented` (`capabilities.debugger` of `engine.info` is false); no session can exist,
  so the other `debug.*` commands answer as when none was opened ([debugging.md](debugging.md)).
- A build without `fe_recording` (`FE_WITH_RECORDING=OFF`) answers `recording.start`,
  `recording.validate` and `recording.timeline` with `501 Unimplemented`, before it reads
  their arguments; `recording.stop` is `409 FailedPrecondition` (no recording is active),
  and `recording.status` and `recordings.list` work as usual.
- A recording covers the deployments and Runs created after `recording.start`: start the
  recording, then deploy (or start a Run Plan).
- `Recording` and `DiskPressure` events of a recording (and the `recording.start` refusal
  while one is active) name it by its `directory` argument, never by its path under the data
  directory: `recording to 'run-1'`, `cannot write recording file 'run-1/segment-000002.ferec'`.
  So do the Control API's results and errors: `recording.status` and `recording.stop`
  (`directory`, `stopReason`), the `recording` of `snapshot` and `diagnostics.export`, and
  the errors of `recording.start`, `recording.timeline`, `replay.compare` and `debug.repro`
  (`recording 'run-1/segment-000001.ferec': no segment header`, `repro bundle: 'b' exists`).
  Repository write errors name the file under the repository
  (`cannot write 'graph/scan/draft.json.tmp' in the repository`). The in-process
  `ControlPlane::recording()` keeps the path in `RecordingInfo::directory`.
- A recording that stopped by itself (writer queue overflow, disk full or a write error under
  the `StopRecording` policies) is no longer `active` in `recording.status`,
  `recordings.list` and `snapshot`. The control plane releases it as soon as it stops (its
  files are closed; `recording.timeline` and `debug.repro` treat it as a finished
  recording). `recording.stop` still returns its final state, once;
  `recording.start` starts the new recording.
- Config transactions use optimistic concurrency: read `progress.configEpoch` from
  `deployments.get`, then commit with `expectedEpoch`; a stale epoch is `409 EpochConflict`.

### Schema versions (FR-DATA-030)

A port names a schema by `schema_id` and `schema_version`. The host registers schemas in the
`NodeRegistry` the plane uses (`NodeRegistry::schemas()`, `flowengine/schema_registry.h`): an
ID with a name, the current version, and the oldest version a reader still reads. An edge
between ports of the same schema ID is valid when the versions are equal or one is
unspecified, or, for a registered schema, when the producer writes an older version than the
consumer reads and not older than the oldest readable one; newer producer data and versions
above the registered one are rejected. A schema that is not registered keeps the exact-version
rule. `documents.validate` reports a rejected edge as `graph.port-type` naming the schema, both
versions and the oldest readable one, and `documents.report` lists the rule used per edge in
`schemaMatches` (`range` marks an edge accepted only through the registry). Debug packet injection and replay apply the same rule to the schemas that were registered
when the graph was built (`GraphRevision::schemas()`). Schemas are host configuration, like node
types, and are not part of graph documents, so saved documents do not change.

## Artifacts

`artifacts.*` show the engine's Artifact Catalog (`include/flowengine/artifact.h`). An
artifact reads:

```json
{"id": 12, "name": "model", "type": "acme.model", "schemaVersion": 1, "runId": 7,
 "phase": "Main", "attempt": 1, "producer": "train", "storage": "File",
 "location": "run-7/main/model", "handle": "artifact://1791775091694506000-1/12",
 "size": 1048576, "checksum": 1234567890123,
 "sha256": "9f86d0...", "configEpoch": 0, "committedWallNs": 1791775091694506000,
 "state": "Ok", "problem": "", "origin": null, "pins": 1, "retains": 0,
 "recordings": ["scan-0412"],
 "policy": {"keepForNs": 0, "keepLast": 3, "shareableAcrossRuns": true,
            "remoteReadable": false, "failureCleanup": "Keep", "encryption": "none"},
 "freeze": null}
```

- No response carries an absolute path: `location` is a file artifact's path relative to the
  artifact directory (a memory artifact's `memory://` URI), and error messages name files
  relative to it too.
- `handle` names the artifact outside the engine (`artifact://<engine>/<id>`, FR-ART-005):
  process plugins and remote nodes read artifacts by handle
  ([plugin-sdk.md](plugin-sdk.md#artifacts)). `flowengine-service` names its engine by the
  repository's ID (`repository.json`), which stays the same across restarts;
  `EngineOptions::engine_id` sets another name (an embedded engine without it is `local`).
- `checksum` is the 64-bit FNV-1a of the content; `sha256` its SHA-256 for file artifacts
  (empty for memory artifacts and where the platform has no SHA-256).
- `state` is `Missing` or `Damaged` when the engine found the file gone or different from
  its recorded size or checksums at start; `problem` says what. Such entries stay listed
  until deleted; their files are never deleted for it.
- `pins` persist across restarts of `flowengine-service`; `retains` are the references of
  running Runs (bindings, PreparedRunContext) and of exports to other engines (leases), and
  do not.
- `recordings` names the recordings that hold the artifact (FR-ART-004), by their name
  under the recording root (never by path): a recording whose policy records artifact
  manifests (the default policy does) holds every artifact it lists, while it records and
  after it stopped, for as long as its directory exists. These references persist across
  restarts (and a move of the whole data directory). There is no command that deletes a
  recording: removing its directory under `<data-dir>/recordings` deletes it, and its
  references are released by the next cleanup that would otherwise remove the artifact (a
  retention sweep, which also runs at start, or `artifacts.delete`). A recording that holds
  an artifact with `failureCleanup: Delete` when its Run fails keeps it, as a pin does.
  Cached copies of other engines' artifacts are held like any other; the other engine's
  original gets no reference. A version without recording references reads the index but
  drops them when it next rewrites it.
- `origin` is the handle of the original for a cached copy of another engine's artifact
  ([Cross-engine artifacts](#cross-engine-artifacts)), `null` for artifacts produced here.
- `policy` comes from the Run Plan (a phase artifact's `policy`, below). A retention sweep
  runs at engine start and after every phase commit; it removes artifacts past `keepForNs`
  or with `keepLast` newer `Ok` artifacts of their name and type, never a referenced (pinned,
  retained or held by a recording) or non-`Ok` one. An artifact with `failureCleanup: Delete`
  counts as newer (and can be bound across Runs) only once its Run succeeded.
- The catalog's log lines (reload problems, retention removals, index write failures) name
  files relative to the artifact directory too.

`flowengine-service` keeps file artifacts and the catalog's index in `<data-dir>/artifacts`
(`EngineOptions::persist_artifact_catalog`); the CLI and embedders without that option keep
the catalog in memory. An artifact directory belongs to one engine at a time.

### Downloads

The content of an artifact goes through the data endpoint, not the JSON API (FR-DATA-024):

1. `artifacts.download {"id": 12}` (permission `debug` on the artifact: data export, like the diagnostic and
   repro bundles) returns a token, `path` = `/v1/artifacts/download/<token>`, and the artifact.
   The token is 24 random bytes in hex, kept by the service in memory only. It expires after
   `ttlNs` (default 60 s), and at most 1024 are outstanding (`429` beyond).
2. `GET <path>` with the same principal's `Authorization: Bearer` header streams the content:
   `Content-Type: application/octet-stream`, `Content-Length`, `Content-Disposition:
   attachment; filename="<name>"`, `X-Content-SHA256` (when the artifact has one) and
   `Cache-Control: no-store`. The token works once. It is refused with `404` once it was used
   or expired, after the artifact was deleted (deletion revokes its tokens), and for another
   principal (the token then stays valid). Web Studio fetches it with the header, not with a
   plain link. The service streams the file as it is and does not verify it on the way: the
   client checks `X-Content-SHA256` (or `sha256` of the artifact). If the content cannot be
   read completely, the connection ends early: the client receives fewer bytes than
   `Content-Length`.

Both steps are audited as `Export`: `artifacts.download` names the artifact and its expiry,
`artifacts.fetch` names the client address and the artifact (refusals included). The token is
never written to the audit log.

```bash
DL=$(curl -s -X POST -H "Authorization: Bearer $TOKEN" -d '{"id": 12}' \
     http://127.0.0.1:8410/v1/artifacts.download | jq -r .path)
curl -s -H "Authorization: Bearer $TOKEN" -o model.bin "http://127.0.0.1:8410$DL"
```

In a Run Plan document, an artifact declaration takes an optional `policy` object with
the members above (`encryption`: `"none"` only), and an `Artifact` binding with
`"crossRun": true` (and `"selector": "Latest"`, the only selector) binds the latest
shareable artifact named `source` that phase `from` of an earlier Run committed; the plan
need not have phase `from`. With `"handle": "artifact://<engine>/<id>"` as well, it binds
that artifact instead (`storage` must be `File`; see
[Cross-engine artifacts](#cross-engine-artifacts)).

### Cross-engine artifacts

A Run on an [engine manager](#engine-manager) can bind an artifact of a peer engine: an
`Artifact` binding with `"crossRun": true` and the artifact's `handle` (as the peer's
`artifacts.list` shows it; `<engine>` is the peer's `engineId`, not the manifest `id`):

```json
{"kind": "Artifact", "from": "Main", "source": "model", "to": "Finalize", "target": "model",
 "artifactType": "acme.model", "schemaVersion": 1, "storage": "File",
 "crossRun": true, "handle": "artifact://1791775091694506000-2/12"}
```

The artifact must be named `source`, come from phase `from`, have the binding's type, schema
version and `File` storage, be `Ok`, and its policy must say `shareableAcrossRuns` (a handle of
the engine itself binds its own artifact on these terms too). Before the consumer phase is
entered:

1. The manager finds the peer whose last poll reported that `engineId` and calls
   `artifacts.export {"id": <id>}` there with its peer token (which needs the `debug`
   permission on the peer, as downloads do: role `debug` or `admin`). The peer refuses an artifact whose policy is not
   `remoteReadable` and `shareableAcrossRuns` (`403`), and leases the artifact: no retention
   sweep or delete removes it until the token expires (`ttlNs`, 60 s) and while its content
   streams.
2. When the manager's catalog has a cached copy of that handle with the same `sha256`, it is
   used: nothing is fetched (the unused token expires with its lease).
3. Otherwise the content comes from `GET /v1/artifacts/download/<token>` of the peer (the
   data endpoint, never the JSON API) into `<data-dir>/artifacts/.staging/cache-<id>.tmp`.
   Its size, FNV-1a checksum and SHA-256 must equal those the peer listed: a copy that
   differs is deleted and never registered. A verified copy is moved to `cache/<id>` and
   registered with `origin` set to the handle, `runId` 0 and the policy of cached copies:
   kept for 24 hours after the fetch (`keepForNs`), never while a Run binds it, not shareable
   across Runs, not remote readable (no re-export).

The Run holds a reference on the copy until it ends. A required binding that cannot be
resolved fails the consumer phase with `FailedPrecondition`, the message naming the handle and
the reason: the engine has no fetcher (not an engine manager, `flowengine-service` without
`--manage`), no peer has that `engineId` (learned once a peer was reached), the peer is offline
or unreachable, refuses the export or the manager's token, the artifact differs from the
binding, or the copy does not match. A cached copy is used only while the peer confirms its
SHA-256: with the peer offline the binding fails. This is deliberate: the export is the peer's
authorization check (its token, the artifact's `remoteReadable` and `shareableAcrossRuns`, the
artifact still existing unchanged), so a copy is never used once the peer would refuse it.
Resolving waits for the transfer on the Run's driver thread (a cancel takes effect once it
ended). The fetch as a whole (export request and download) takes at most
`ServiceOptions::peer_fetch_timeout_ns`, 10 minutes, and each wait for the peer at most
`peer_request_timeout_ns`, 40 s, so a peer that stalls or keeps sending slowly cannot hold the
Run. Past the overall limit the fetch fails with `DeadlineExceeded` ("the fetch did not finish
within ... ms"; the phase then fails with `FailedPrecondition` naming it, as for any unresolved
binding) and the partial copy in `.staging` is deleted. An artifact that cannot be transferred
in 10 minutes needs a larger `peer_fetch_timeout_ns`. Cached copies never count as newer
versions for this engine's `keepLast`. There is no replication or consistency protocol:
the artifact stays the peer's; the copy is a verified cache. Two Runs that miss the cache at
the same time each fetch a copy.

## Phase graphs

A Run does not execute deployments: each phase instantiates its own graph instance inside the
Run (FR-MAIN-002), so a phase is identified by its graph. `runs.get`, `runs.list` and
`snapshot` list the plan's phases in execution order as `phases: [{phase, graph,
graphRevision}]`:

- `graph` is the graph's name as the plan defines it (a graph the plan references by file is
  the published graph of that name). A Main phase with a device list runs it expanded.
- `graphRevision` is the process-unique revision the engine gave that graph when it loaded the
  plan; it is not a repository revision.
- A rerun lists the phases of its source's plan.
- The list is shown to whoever may read the Run (read on its plan's Deployment resource), as the
  Run's events are, which already name these graphs; it needs no read on the graph documents.

`runs.metrics {"id": 7}` reads the node and edge metrics of the graph instance Run 7's current
phase executes, in the form of `deployments.metrics` (`nodes`, `edges`), with `phase`,
`attempt`, `graph` and `graphRevision` naming that phase, its attempt and the graph instance:

- Metrics exist while the phase's graph instance is live: the phase is `Ready` or `Running`, or
  `Draining` while `runs.stopPhase` drains its graph run. Before the first phase, while a phase
  prepares or commits, between phases and once the Run is done, the answer is OK with `phase`,
  `attempt`, `graph` and `graphRevision` `null` and empty `nodes` and `edges` (not an error, so a
  client can poll it for the whole Run).
- Each attempt and each phase runs a fresh instance: counters start again from zero.
- `graphRevision` is the revision of the instance's graph; for a Main phase with a device list it
  is the expanded graph's, which differs from `phases[].graphRevision`.
- It needs read on the Run's plan, like `runs.get`; a Run the caller may not read answers
  `NotFound`, as an unknown one does.

## Rerunning a phase

`runs.rerun {"run": 7, "phase": "Finalize"}` (FR-RUN-008) starts a new Run that executes only
`Finalize` or `Cleanup` of finished Run 7, without executing Main again, and returns its `{id}`
at once; `runs.wait` and `runs.get` follow it like any Run. It needs `operate`.

- The new Run has the plan, deployment and run config of its source. The phases before the
  rerun phase are reused as the source ended them (`runs.wait` lists them with their source
  state and `detail` `reused from run 7`; the Run's events have one `PhaseReused` record each):
  their values, packets and artifacts feed the phase's bindings, and `PhaseContext::input_snapshot()`
  gives it the point and State Snapshot of Main's freeze. A Finalize rerun does not start
  Cleanup, and no failure of the rerun runs another phase; a Cleanup rerun ends with the
  source's outcome and status (the failure it compensates), with its own result in the Cleanup
  phase's `state` and `status`. A rerun can itself be rerun.
- Its artifacts are its own (`runId` of the new Run); the source's stay. `runs.get` of the new
  Run shows `rerunOf` and `rerunPhase`.
- The new Run holds, until it ends, a reference on every artifact the phase's bindings consume
  from the reused phases (as a cross-Run binding does), and on the State Snapshot of Main's
  freeze. A State Snapshot is released with `Engine::release_snapshot()` (embedding API);
  releasing one that a Run holds takes effect when the last such Run ends, and the Run that
  froze it holds it until it ends.

Refusals leave nothing started or held. The status says why:

| Code | When |
|---|---|
| `400 InvalidArgument` | `phase` is not `Finalize` or `Cleanup` (Prepare and Main cannot run alone), an unknown member |
| `404 NotFound` | no Run with that ID (also a Run the history bound forgot), or the plan has no such phase |
| `409 FailedPrecondition` | the Run has not finished; Main (a plan without Main: Prepare) did not succeed, for `Finalize` (`Cleanup` may follow a failed Main); an input artifact was removed (`artifacts.delete`, a retention sweep, `keepForNs` or `keepLast`), is `Missing` or `Damaged`, or no longer has the binding's type, schema version and storage; the State Snapshot of Main's freeze was released or removed from the state store |

The embedding API's `RerunOptions::plan` can run the phase with another plan; it is refused
(`FailedPrecondition`) when the graph of a reused phase is not the one that ran. The Control API
always uses the source's plan.

## Engine manager

`flowengine-service --manage engines.json` runs a normal service (its own engine, data
directory and tokens) that also manages the peer services of a static manifest, so one Web
Studio origin and one token reach several engines. There is no discovery: the manifest is
read at start.

```json
{
  "engines": [
    {"id": "b", "name": "Line B", "url": "http://127.0.0.1:8411",
     "token": {"secretRef": "peers/b"}},
    {"id": "c", "url": "http://10.0.0.7:8410", "token": {"secretRef": "peers/c"},
     "trustedNetwork": true}
  ]
}
```

| Member | Meaning |
|---|---|
| `id` | names the peer in the `engine` member of command arguments: 1 to 64 letters, digits, `.`, `_`, `-`; unique; not `local` |
| `name` | display name (optional) |
| `url` | `http://<host>:<port>` (`[<IPv6>]` in brackets, an ending `/` allowed); no credentials, path, query or `https` |
| `token` | a token of the peer service as a SecretRef (`FLOWENGINE_SECRET_PEERS_B` for `peers/b`); a plain-text token is refused |
| `trustedNetwork` | required (`true`) for a non-loopback host: the token travels in plain text |

The manager has no TLS client. A peer behind a TLS gateway is reachable only through a plain
HTTP address on a trusted network or loopback (the peer service itself, or the gateway's
internal side). Give the manager's token on each peer the smallest role that serves the
commands it should forward. The peer tokens are redacted from the manager's logs,
diagnostics and audit details like its own tokens, and appear in no response.

Each peer is polled on its own thread every 5 seconds (`POST /v1/engine.info` and
`/v1/session` with the peer token, 2-second timeout), so an offline peer delays no other and
no request waits for a poll.

| Command | Permission | Arguments | Result |
|---|---|---|---|
| `engines.list` | read | — | `engines`: the manager's own engine first (`id` `local`, `local` true), then the peers in manifest order, each with `id`, `name`, `url`, `local`, `engineId` (learned from the peer's `engine.info`; `null` until reached), `status` (`online`, `offline`, `unauthorized` when the peer refuses the manager's token, `unknown` before the first poll), `reachable`, `lastSeenNs` (wall clock of the last successful poll), `version` (the peer's `apiVersion`), `role` (the manager token's role on the peer; the caller's own role for `local`) and `error` (why the last poll failed) |
| `engines.health` | read | — | `status` (`ok` when every engine is online, else `degraded`), `online`, `total` and `engines` (`id`, `status`, `lastSeenNs`, `error`) |

Both exist only on an engine manager (elsewhere `404`). They answer from the last poll and
never wait for a peer.

**Forwarding.** A command whose arguments carry `"engine": "<id>"` naming a peer is forwarded
to that peer: the manager checks the caller's permission for the command (refusals are `403`
and audited as `Access` on the manager), removes `engine` from the arguments, and POSTs them
to `/v1/<command>` of the peer with the peer's token. The peer's status and body come back
unchanged, its errors included. `"engine": "local"` (or no `engine`) runs the command on the
manager's own engine exactly as on any service. Errors of the manager itself:

| Status | When |
|---|---|
| 400 | `engine` is not a string; the command is not forwarded (`session`, `tokens.*`, `audit.list`: the peer's tokens and audit log stay with its operator, and the session there is the manager's; `artifacts.download`, `artifacts.export`: the peer binds its download token to the manager's principal) |
| 403 | the caller lacks the command's permission (checked before the peer is looked up) |
| 404 | `engine` names no peer of the manifest |
| 502 | code `Unavailable`, the message names the engine: the peer cannot be reached ("unreachable": nothing was sent; at once, "offline since its last poll", while the last poll could not connect either, until the next poll is due to end); it answers `401` to the manager's token; or the request was sent but no complete answer came within 40 seconds, the connection broke or the manager stopped ("may have run": check the peer's state before retrying a command that changes it). Long polls wait at most 30 seconds; a forwarded `deployments.cutover`, `deployments.membership` or a stop with a long `timeoutNs` can outlast 40. A peer's own `Unavailable` stays `503` |

A forwarded request ends when its client goes away: the manager checks the client's connection
between waits of at most 200 ms and then closes the peer connection (a client that half-closes
its side after sending the request counts as gone). A peer that comes back is forwarded to
again once a poll reaches it (within 5 seconds).

Forwarded commands that need more than `read` are audited on the manager as `Proxy` (the
caller, the command, `engine <id>` and the peer's outcome), as are forwarded calls answered
`502`; the peer audits them as usual under the principal of the manager's token.
Without `--manage`, an `engine` member is an unknown argument (`400`), as before.

Event streams and downloads are not forwarded: `GET /v1/events?engine=<peer>` is answered
`501` (long-poll `events.list` with `engine` instead, or poll `snapshot`), and
`artifacts.download` is not forwarded (fetch a peer's artifact from that peer's own service;
Runs of the manager bind peers' artifacts through [Cross-engine artifacts](#cross-engine-artifacts)).

## Recording policy

`recording.start` and `recording.validate` take the policy of `fe::recording::RecordingPolicy`
(`include/flowengine/recording/recording.h`, FR-REC-001..005) as JSON. Every member is
optional except the capacity `limits.maxTotalBytes` (FR-REC-005); enumerations are the C++
enumerator names. Without `points` the recording keeps every packet of every graph at `level`,
plus the timeline and artifact manifests, so the smallest policy is
`{"limits": {"maxTotalBytes": 1073741824}}` (or `"unbounded"`). A request without `policy`, or
with a policy without a capacity, is refused (`400 InvalidArgument` naming
`limits.maxTotalBytes`); upgrade note: [recording-format.md](recording-format.md#capacity-and-compression-fr-rec-005).

```json
{
  "points": [
    {"kind": "Edge", "graph": "scan", "edge": "source.out->sink.in", "level": "HeaderMetadata"},
    {"kind": "OutputPort", "graph": "scan", "node": "source", "port": "out", "level": "HeaderOnly"},
    {"kind": "Phase", "phase": "Main", "level": "FullPayload"},
    {"kind": "Run", "level": "Timeline"}
  ],
  "filter": {"streamKeys": [7], "deviceKey": "device", "devices": ["cam1"], "minFrame": 0,
             "maxFrame": null, "minEventTimeNs": null, "maxEventTimeNs": null, "sampleEvery": 1,
             "expression": ""},
  "recordControl": true,
  "mode": "Triggered",
  "trigger": {"preWindowNs": 5000000000, "postWindowNs": 5000000000, "ringPackets": 4096,
              "ringBytes": 67108864, "onErrorEvents": true, "errorCodes": ["DataLoss"]},
  "limits": {"queueRecords": 4096, "queueBytes": 67108864, "overflow": "DegradeLevel",
             "chunkBytes": 1048576, "chunkIntervalNs": 100000000, "segmentBytes": 268435456,
             "maxTotalBytes": 1073741824, "diskFull": "StopRecording", "maxSegments": 0,
             "retentionNs": 0, "writeBytesPerSecond": 0},
  "redactMetadataKeys": [],
  "compression": "fe.lz",
  "encryption": "none"
}
```

| Member | Values |
|---|---|
| `points[].kind` | `OutputPort` (`node`, `port`), `InputPort` (`node`, `port`), `Edge` (`edge`: the edge ID `from.port->to.port`; on an edge with an inserted transfer node, the edge into that node), `Phase` (`phase`), `Run`; `graph` restricts a point to one graph (empty = any) |
| `points[].level` | `HeaderOnly`, `HeaderMetadata`, `FullPayload`; `ArtifactManifest` and `Timeline` for `Phase` and `Run` points only |
| `filter` | stream keys, devices (string metadata `deviceKey`), frame IDs and event times (inclusive; `null` = unbounded), `sampleEvery` (≥ 1). `expression` must be empty: expression filters are not implemented (`501 Unimplemented`) |
| `mode`, `trigger` | `Continuous`, or `Triggered`: the pre/post window around an anomaly (an error event, or one of `errorCodes`), ring bounds |
| `limits` | writer queue and `overflow` (`DropNewest`, `DegradeLevel`, `StopRecording`), chunk and segment size, capacity `maxTotalBytes` (required: bytes ≥ 1 as stored, after compression, or `"unbounded"`, which the canonical form keeps) and `diskFull` (`StopRecording`, `DropOldestSegment`, `DegradeLevel`), retention (`maxSegments`, `retentionNs`), `writeBytesPerSecond` |
| `compression` | `"none"` (default) or `"fe.lz"`, the SDK's chunk compression ([recording-format.md](recording-format.md#codec-felz-version-1)); another name is `400 InvalidArgument` |
| `encryption` | `"none"` only (FR-REC-005; encryption is out of scope, see `docs/plan-milestone-c.md`); anything else is `501 Unimplemented` |

`recording.status` and `recording.stop` return the policy in effect in its canonical form
(every member present), which `recording.validate` also returns; the canonical form of a
canonical policy is itself. The audit record of `recording.start` summarizes the points, the
mode, the capacity and the compression.

## Recording timeline

`recording.timeline` reads a recording through `fe::recording::RecordingReader`
(`include/flowengine/recording/reader.h`); the active recording can be read while it is
written, from the moment `recording.start` returns: until its first chunk is written the
answer has the header and no entries (`complete` true), never an error. A segment the
recorder has just rolled over to and not yet written counts as `truncated` with no entries.
With a recording root (the service) `recording` is a name, never a path.

- `recording`: the header — `name`, `active`, `format`, `truncated`, `segments`, `chunks`,
  `entries`, `packets`, `firstSequence`, `lastSequence`, `minTimeNs`, `maxTimeNs` (record
  time, the recorder's steady clock), `clockSync` (`steadyNs` and `systemNs` read together,
  to map record times to wall time), `metadata` (`fe.*` consistency metadata), `statistics`,
  `graphs`, `plans`, `memberships`, `sources` (the Source records of format 1.5, as recorded:
  `{graph, revision, sourceRevision, membershipEpoch}`, the repository revision a graph
  revision was loaded from; empty for older recordings), `codecs` (the Codec records of format
  1.6: `{id, role, name, version}`, `role` `compression` or `encryption`; empty for older or
  uncompressed recordings), `channels`.
- `entries`: up to `limit` entries with a recording sequence above `after`, in recording
  order, each `{sequence, timeNs, kind, error, entry}` and one of `packet` (channel, level,
  control kind, packet ID, run, stream key, `frame`, event time, Config Epoch, payload count
  and bytes, `metadata` — never payload bytes), `event` (the event as on the event stream,
  with `log` and `details`), `loss`, `trigger`, `artifact`, `levelChange`, `debug` (a debug
  session action: `action`, `runId`, `planRunId`, `phase`, `graph`, `node`, `edge`, `stop`,
  `breakpoint`, `point`, `step`, `packetId`, `message`).
- `kind`: `packet`, `barrier` (Barrier control packets, one per recorded channel, and
  `Checkpoint` events), `config` (`ConfigCommitted`: the Config Epoch timeline), `phase`
  (`RunPlan` and `RunStateChanged`), `operation`, `error` (other events with an error or of
  Error severity), `event`, `marker` (loss, trigger, artifact, level change), `debug` (debug
  session actions, among them the `Tainted` mark of a disturbed run). `error` is
  true for every entry with an error, and the filter `"kinds": ["error"]` matches them
  whatever their kind.
- `next`, `complete`: pass `next` as `after` for the following page; `complete` (and
  `next` null) once the end of the recording or of the window is reached (for the active
  recording: the end of what was written when the call read it; read again for more). A
  call decodes whole chunks, no more than 100 000 entries and 64 MiB of chunk data (at least
  one chunk), whatever the filters drop: with a selective filter a page may come back short
  (or empty) with `complete` false; continue from `next`. `scanned` is the number of
  entries decoded.
- `overview` (with `buckets`): `{fromNs, toNs, packets[], other[]}`, entry counts per bin
  over the window, estimated from the chunk index (each chunk's entries are spread over its
  time range) without reading any chunk, so it costs the same for any recording size.

Reading needs only `read`, like `events.list`; pages are not audited.

## Version comparison

`replay.compare` replays a recording into published graph revisions with
`fe::recording::compare_revisions()` (`include/flowengine/recording/compare.h`,
[replay.md](replay.md#version-comparison-fr-replay-004)): the base first, then each
candidate, each on an engine of its own created with the service's engine options (domains,
secret resolver; resolved secrets are redacted and logs go to the log history like the live
engine's, but each replay has its own in-memory state store and artifact directory), and compares every graph output of each candidate with the base's.

```json
{"recording": "scan-0412",
 "base": {"graph": "scan", "revision": 3},
 "candidates": [{"graph": "scan", "revision": 4}, {"graph": "scan"}],
 "comparators": [{"output": "depth", "kind": "float", "absTolerance": 1e-4},
                 {"output": "cloud", "kind": "pointcloud", "maxChamfer": 0.002,
                  "maxHausdorff": 0.01}],
 "pairing": "order", "timeMode": "deterministic"}
```

| Member | Values |
|---|---|
| `comparators[]` | `output` (required), `kind`: `exact` (default for an output without a member whose node type declares no non-determinism; one that does is compared as [replay.md](replay.md#declared-non-determinism-nfr-det-002) says), `float` (`absTolerance`, `relTolerance`, `element`: `f32` / `f64` to declare the layout of a data type other than `fe.float32[]` / `fe.float64[]`), `pointcloud` (`maxChamfer`, `maxHausdorff`, `declaredLayout`: outputs of a data type other than `fe.points.xyz_f32` hold xyz float32 points) |
| `pairing` | `order` (default) or `frame` (by stream key and frame ID) |
| `timeMode` | `deterministic` (default), `original` or `virtual`; replays run unpaced |
| `maxComparedPackets`, `maxComparedBytes` | Bounds on the packets kept for `float` and `pointcloud` comparators (`CompareOptions::max_compared_packets` per output and replay, `max_compared_bytes` of pool blocks for the whole comparison). A caller may lower them, not exceed the service's maximum (`kMaxComparePackets` = 100 000, `kMaxCompareBytes` = 256 MiB, also the defaults): a larger value is `InvalidArgument`. An output beyond either bound is compared by its digests only, and its `detail` names the bound |

Every replay of a comparison runs one pass and starts running: the request has no loop or
pause member, as `compare_revisions()` refuses an endless loop and a paused start (nothing
would end them before `timeoutNs`).

The result has, for the base and each candidate, `graph`, `revision` (the repository
revision), `packets` replayed, `runState`, `status` and `cost` (`latencyP50SumNs`,
`latencyP99SumNs`, `payloadCopies`, `copiedBytes`, `allocatorPeakBytes`, `queuePeakBytes`);
each candidate also has `pass`, `delta` (the cost minus the base's) and `outputs`: per output
`name`, `comparator` (`missing` when only one side has it), `comparatorSource` (`default`, `rule` for a member of `comparators`, `declared` for the determinism the node type bound to the output declares), for `declared` also `declared` (`{nodeType, determinism, absTolerance, relTolerance}`: what was applied), `pass`, `base` and `candidate`
digests (`{packets, digest}`, null when absent), `pairs`, `unpairedBase`, `unpairedCandidate`,
`metrics` (the comparator's figures) and `detail` (why it failed). Packets never appear.

Bounds: 8 candidates, 64 comparators, 256 outputs per candidate (`truncatedOutputs` counts the
rest), details cut at 512 characters, and the whole call at `timeoutNs` (≤ 30 s, the bound of
every waiting command): the replay running at the deadline is cancelled, comparators stop,
and the call fails with `504 DeadlineExceeded`. It runs on the request's connection. An output a comparator
cannot read (an unknown payload layout) is refused with `400 InvalidArgument` before any
replay runs. Every call, successful or not, is audited as `Debug` with the revisions, the
number of comparators and the outcome.

## Shadow runs

`shadow.start` runs a published graph revision beside a deployment with
`fe::recording::ShadowRun` ([shadow-run.md](shadow-run.md)): the deployment's packets feed it
through a tap (shared, never copied; dropped for the shadow when it falls behind, never
holding the deployment back), side-effect nodes are stubbed, and its graph outputs are compared
online with the deployment's. The shadowed segment roughly doubles its CPU and memory.

```json
{"deployment": 3, "graph": {"graph": "scan", "revision": 5},
 "comparators": [{"output": "cloud", "kind": "pointcloud", "maxChamfer": 0.002,
                  "maxHausdorff": 0.01}],
 "queuePackets": 16, "maxPending": 64, "workers": 2}
```

Each shadow runs on an engine of its own created from the service's engine options without
their execution domains (it never runs on the deployment's CPUs), with `workers` workers, its
own in-memory state store and artifact directory; its logs go to the log history. One shadow
per deployment (`409 FailedPrecondition` for a second) and at most 4 at once
(`429 ResourceExhausted`). A deployment that has not run yet may be shadowed (its first run
feeds the shadow); one whose run ended is refused (`409 FailedPrecondition`), and so is one
being cut over. The shadow ends with the deployment's run, at `shadow.stop`, when the
deployment is deleted, or when a [cutover](#revision-cutover) replaces the deployment's
instance: its last report (`shadow.status`) then has `endReason` naming the new revision.

The report (`shadow.start`, `shadow.status`, `shadow.stop`) has `deployment`, `active`,
`graph`, `revision`, `state` (`Running`, `Stopping`, `Finished`, `Failed`), `status` (null
unless failed), the counters `offered`, `fed`, `dropped`, `droppedBytes`, `queued`, `queuePeak`,
`heldBytes`, `heldPeakBytes`, `pairs`, `differences`, `outputs` (per graph output: `name`,
`inProduction`, `inShadow`, `comparator`, `productionPackets`, `shadowPackets`, `pairs`,
`differences`, `unpairedProduction`, `unpairedShadow`, `pendingProduction`, `pendingShadow`),
`recentDifferences` (the last 64: `id`, `output`, `timeNs`, `streamKey`, `sequence`,
`productionPacketId`, `shadowPacketId`, `comparator`, `metrics`, `detail`), `run` (the shadow
run's progress) and `shadow` (`sourceNode`, `injections`, `removedNodes`, `stubbedNodes`,
`comparedOutputs`). Packets never appear. Differences are also published as `Alert` events with
component `shadow` (at most one per output and second).

`shadow.start` and `shadow.stop` need `debug` and are audited as `Debug` (target `deployment
<id>`; the detail names the revision, injections, comparators and pairing, or the final pairs,
differences and drops); `shadow.status` needs `read`.

## Revision cutover

`deployments.cutover` switches a deployment's active run to another published revision of its
graph with `Engine::cutover()` ([cutover.md](cutover.md)): the run drains at a checkpoint
barrier and pauses, the new revision is instantiated with the deployment's profile and run
config (their current revisions, as `deployments.create` does; the profile's remote peers are
connected first) and restored from the checkpoint, its run starts (same mode, the same input
packets minus those already consumed, outputs counted on), and the old run stops. If a step
fails, the old run continues where it paused and nothing else changes.

```json
{"id": 3, "revision": 5}
```

The revisions must restore each other's state: same node IDs and types, the stateful nodes
of the new revision present in the old one, a state migration path for each changed state
schema version, the same Input Group IDs. Otherwise the call fails with `409
FailedPrecondition` listing the issues, unless `allowStopStart` is true: the cutover is then
downgraded to stop/start (`mode` `StopStart`; the old run stops gracefully within 5 s, the new
instance starts with fresh state and sources start over). Also `409` while a debug session is
open on the deployment (`debug.close` first; `debug.open` is refused during a cutover), while
another cutover of it runs, when it has no active run or its run is paused or stopping, or when
its profile no longer fits its [resource budget](#commands).
`deployments.delete` is refused with `409 FailedPrecondition` while a cutover or membership
change of the deployment runs; a cutover of a deleted deployment is `404 NotFound`.

The report (also `lastCutover` of `deployments.get`, whether the cutover succeeded or not) has
`mode`, `graph`, `fromRevision`, `toRevision` (repository revisions), `membershipEpoch`,
`compatibility` (`compatible`, `issues` of `{node, message}`, `carried` and `migrated` stateful
nodes, and for a [membership change](#membership-changes) the nodes `dropped` and `fresh`), `steps` (`{step, status, startedNs, endedNs}` for each of `Check`, `Checkpoint`,
`Instantiate`, `Start`, `StopOld`, `ResumeOld`, `RestartOld` that ran), `checkpoint` (`id`,
`location`, `barrierId`, `configEpoch`, `exactlyOnce`; null for stop/start), `oldHaltedNs`,
`newRunningNs`, `gapNs` (the switch gap: the old run's halt to the new run's start, monotonic
nanoseconds), `oldLastOutputNs` (the old run's last graph output; with the new run's
`progress.firstOutputNs` it gives the output gap), `skippedInputs` (per graph input, the
packets the old run had consumed; later cutovers of the deployment continue after them until
`deployments.start` starts over) and `oldState`.

A shadow run of the deployment ends with a successful cutover (see [Shadow runs](#shadow-runs));
a recording that observes the deployment holds both instances and the `Cutover` event.
`deployments.cutover` needs `publish` and is audited as `Publish` (target `deployment <id>`;
the detail names the revisions, the mode, the steps and the gap, and whether a shadow run
ended). Engine events: `Cutover` (Warn when downgraded or failed); its message names the
same repository revisions as the report ("cutover from revision 1 to 2"), not the engine's
`GraphRevision` numbers. The event has no revision fields of its own.

## Membership changes

`deployments.membership` adds and removes items (devices, channels) of a device template of the
graph revision a deployment runs, and cuts the deployment over to the result with the next
Membership Epoch ([membership.md](membership.md)):

```json
{"id": 3, "instance": "cams", "add": [{"key": "dev2", "params": {"exposure": 50}}],
 "remove": ["dev0"]}
```

The deployment must run its graph's current revision (`409 FailedPrecondition` otherwise: cut
it over to the current revision first). The edited document is loaded like a published one;
the nodes of the removed items are dropped with their state and buffered packets, those of the
added items start fresh, the other items carry their state over, and every other node follows
the [cutover](#revision-cutover) rules. Only once the cutover succeeded is the document
published as the graph's next revision (by the caller), so a refused or failed change leaves
the deployment, its run and the repository as they were. The revision becomes current unless
another one was made current (published or rolled back to) during the change: that one stays
current, the deployment runs the change's revision, the audit detail says it was not made
current, and the next membership change is refused until the deployment is cut over to the
current revision. A draft put before the change is not published over it (see the notes on
`documents.publish` above). Errors: `400 InvalidArgument` for an
empty change, a key named twice, an instance without `items`, or an edited document that does
not load; `404 NotFound` for an unknown deployment, instance or removed key (or a graph output
naming a removed item); `409 AlreadyExists` for an added key the template has; `409
FailedPrecondition` as for `deployments.cutover`; a failing cutover step's error otherwise.

The result names the template, the `added` and `removed` keys, `fromRevision` and `revision`
(the published one), `previousMembershipEpoch` and `membershipEpoch`, and the `cutover` report,
whose `compatibility` lists the nodes `dropped` and the stateful nodes started `fresh`; it is
also the deployment's `lastCutover` (with `toRevision` 0 when the change failed).
`deployments.membership` needs `publish` and is audited as `Publish` (target `deployment
<id>`; the detail names the template, the keys, the Membership Epochs and the cutover summary).
The engine's `Cutover` event names the epochs and the revision the deployment left; it is
published before the new revision is, so it names that one "a new revision"
("cutover from revision 3 to a new revision").

## Execution domains

`domains.update` changes one execution domain's worker count, CPU placement, failure policy
and QoS with `Engine::update_domain()` ([cutover.md](cutover.md#domain-updates)), on the Warm
config path: every graph instance with nodes on the domain is drained and paused, the workers
are restarted with the new placement, the Effective CPU Set is queried, and the runs resume.

```json
{"domain": {"name": "capture", "workers": 2, "placement": "Restrict",
            "cpus": {"logicalCpus": [6]}, "onPlacementFailure": "Fail"}}
```

The result has `before` and `after` (the domain's metrics as in `engine.info`: `workers`,
`placement`, `onPlacementFailure`, `cpu.requested`, `cpu.resolved`, `cpu.effective`, `cpu.reasons`, `memory`, ...),
`instances` (graph instances held) and `heldNs`. `lowLatency`, `memory`, `activePhases` and
`useReleasedCpus` cannot change (`400`; repeat them as declared); the
`default` domain takes worker count and QoS only; a placement the platform cannot honour fails
under `onPlacementFailure: "Fail"` with nothing changed (macOS and iOS cannot bind:
`Unimplemented`); runs that do not drain within `timeoutNs` fail it with `DeadlineExceeded`.
Moving a node to another domain is a graph change: publish a revision and cut over to it.
Thread Service threads of the domain's nodes keep the placement they started with (the engine
cannot restart node code); their `predatesUpdate` says so (see below).

### Phase activation

A deployment's `executionDomains` item may list the Run phases the domain is active in
(`ExecutionDomainOptions::active_phases`, FR-EXEC-004): `"activePhases": ["Main"]`. Without it
the domain is always active, as before. A domain with phases is active only while some Run of
the engine is in one of them (from entering the phase until the Run enters another phase or
ends; concurrent Runs activate the union of their phases); otherwise it is parked: its workers
stay alive but take no activation, and its CPUs count as released. A phase graph with a node
on a domain inactive in that phase fails to instantiate (`FailedPrecondition`), and so does a
deployment (`deployments.create`) or any other graph instance outside a Run that places a node
on it. `documents.validate` and `documents.report` report it as `domain.inactive-phase` (an
error in a Run Plan; a warning for a graph document) and list such nodes in `domainConflicts`.
The `default` domain cannot have phases.

`"useReleasedCpus": true` (Restrict domains only) also binds the domain's workers, while it is
active, to the released CPUs: the resolved CPUs of parked Prefer or Restrict domains that no
active domain resolved to. The workers rebind themselves between activations, so a domain that
becomes active again shares its CPUs with a borrower's busy workers until each finishes its
current activation; Thread Service threads keep the binding they started with
(`predatesUpdate`), borrowed CPUs included. Where workers cannot be
bound (macOS and iOS, or a placement degraded by `onPlacementFailure`), nothing is reassigned:
placement there is best effort, and `cpu.reasons` says `use_released_cpus is not applied`.

Each domain in `engine.info` (and `snapshot`, `domains.update`) reports:

| Field | Meaning |
|---|---|
| `activePhases` | the declared phases (empty: always active) |
| `active` | whether the workers take activations now |
| `deactivations` | times the domain went from active to parked (a domain with phases starts parked) |
| `useReleasedCpus` | as declared |
| `borrowedCpus` | released CPUs the workers are asked to use now, on top of `cpu.resolved`; `cpu.effective` is what the OS gave them (empty on macOS and iOS) |
| `phases` | per phase (`Prepare`, `Main`, `Finalize`, `Cleanup`): `{phase, active, cpus}`, the domain while one Run is in that phase and no other Run is in another phase; empty `cpus` means any CPU (Automatic) |

Asynchronous Finalize (FR-RUN-007): once `runs.get` reports `currentPhase: "Finalize"`, Main's
nodes were already stopped and destroyed (after its freeze and commit) and domains active only
in Main are parked; Finalize runs in the background on Main's frozen exports and State
Snapshot only, so another Run's Main may take the devices meanwhile. The exact ordering is in `include/flowengine/run_plan.h` ("Asynchronous
Finalize").

### Thread model and placement guarantee

A node type declares its thread model (`ThreadModel`, FR-NODE-022), and that decides what its
execution domain's CPU placement covers (FR-CPU-008). Both are in `engine.info` `nodeTypes`
and in the `documents.report` `placements`:

| `threadModel` | `placementGuarantee` | Meaning |
|---|---|---|
| `EngineManaged` | `AllThreads` | the node runs only on engine threads: the domain's workers (or its DedicatedThread) and threads from the Thread Service (`LifecycleContext::start_thread()`), which apply the domain's placement and QoS |
| `NodeManaged`, `ExternalRuntime` | `EntryThread` | only the engine thread that calls `process()` is placed; threads the node or its runtime create are not |

Plugin and plugin host node types report what they declare (`fe_node_info::thread_model`); the
C plugin ABI has no Thread Service, so a plugin that starts threads declares `NodeManaged`
([plugin-sdk.md](plugin-sdk.md#not-in-abi-version-1)). A plugin host process places its own
workers (`host_domain`).

`deployments.metrics` lists each node's running Thread Service threads in `threads`: `name`,
`runScoped` (started during a run and stopped at its end, else stopped when the node is
destroyed), `predatesUpdate` (the domain was updated after the thread started; `cpu`
describes the placement it kept) and `cpu` (as a domain's: `requested`, `resolved`,
`effective`, `effectivePlacement`, `effectiveQos`, `degradations`, `affinityFailures`,
`reasons`; `effective` is empty on macOS and iOS, where placement is best effort, and for
Automatic domains). `threadsStarted` counts the threads started since the instance was created.

A domain's memory/NUMA hint (`ExecutionDomainOptions::memory`, `NumaPolicy` in
`include/flowengine/buffer.h`) is an `executionDomains` item's `memory`:
`{"numa": "FollowDomain"}` (the NUMA nodes of the CPUs the domain resolved to; Prefer or
Restrict placement only) or `{"numa": "Node", "node": 1}`, with `onFailure` (`Fail`, the
default, `DegradeToPrefer` or `IgnoreWithWarning`). It applies to the pools the engine creates
for the domain's nodes (`fe.transfer`) and to pools nodes create from
`LifecycleContext::numa_placement()`. A domain's metrics report it as `memory`: `numa`,
`onFailure`, `requested` (nodes), `effectiveBinding` (`Bound`, `Preferred` or `None` when the
hint was dropped), `effective` (empty: each pool reports its own nodes in `BufferPoolStats`),
`mismatchedBlocks`, `degradations` and `reasons`. `capabilities.numaPlacement` says whether
the platform has a NUMA placement API (Linux, Windows); a container or a kernel without NUMA
may still refuse it, which is reported in `reasons` (or fails `Engine::create()` under `Fail`).
The command needs `configure` and is audited as `Config` (target `domain <name>`); the engine
publishes a `DomainUpdated` event.

## Transport metrics

A node served by a process plugin or a remote host has a `transport` object in its
`deployments.metrics` entry (FR-OBS-006; nodes in the engine process have none). It describes
the engine's connections to the node's host and is shared by every node of the same plugin or
peer: `control` (the only connection of a process plugin) and, for a remote node, `data`. Each
connection has:

| Field | Meaning |
|---|---|
| `rtt` | `{known, samples, lastNs, minNs, avgNs, maxNs}`: the heartbeat's round trip; min, mean and max over the latest 16 samples. `known` is false (all figures 0) until the first Pong of the current connection, and stays false for a peer that does not echo the Ping |
| `bytesSent`, `bytesReceived`, `framesSent`, `framesReceived` | cumulative since the plugin or peer was loaded, framing and chunk headers included |
| `sendBytesPerS`, `receiveBytesPerS`, `bandwidthWindowNs` | measured bandwidth over the latest at most 5 s of the current connection; `bandwidthWindowNs` is the span it was measured over (0: no window yet) |
| `serializeNs`, `deserializeNs` | cumulative time the engine spent encoding and decoding frame headers, chunk headers with their CRC32C and packets |
| `serializeAvgNs`, `deserializeAvgNs` | the same per frame sent / received |

Counters run across host restarts and remote reconnections; `rtt` and the bandwidth window
start over with each new connection. Definitions, cost and what is not counted are in
[plugin-sdk.md](plugin-sdk.md) (Transport metrics). The Studio shows them in a node's 运行 tab
([web-studio.md](web-studio.md)).

## Events

`GET /v1/events` streams the engine's event stream (`include/flowengine/event.h`):

```
retry: 3000

id: 42
event: RunStateChanged
data: {"sequence":42,"kind":"RunStateChanged","severity":"INFO","runId":7,"runState":"Running",...}

event: gap
data: {"sequence":0,"kind":"Gap","dropped":12,...}

: keepalive
```

- `id` is the event sequence: engine-wide, increasing. `event` is the event kind
  (`RunStateChanged`, `RunPlan`, `Alert`, `ConfigCommitted`, `ConfigRejected`,
  `Operation`, `CpuDegraded`, `Checkpoint`, `DiskPressure`, `Recording`, `PluginProcess`,
  `Debug`, `Cutover`, `DomainUpdated`, `WarmupProgress`). A `Debug` event carries `debug`: `{action, stop, breakpoint, point, step, edge}`
  (actions `SessionOpened`, `SessionClosed`, `BreakpointAdded`, `BreakpointRemoved`,
  `Stopped`, `Resumed`, `Tainted`).
- A `Recording` event (`component` `"recording"`) marks a recording started
  (`recording.start`), stopped (`recording.stop`), stopped by itself (severity `ERROR`, the
  reason in `error`: the writer queue overflowed under `overflow: StopRecording`, or a write
  failed), a level change, or records dropped. A full disk under `diskFull: StopRecording`
  stops it with a `DiskPressure` event of component `"recording"` instead. The events carry
  no recording name or counters: read `recording.status` after one.
- `?kinds=RunStateChanged,Operation` filters by kind.
- `?after=<sequence>` or the `Last-Event-ID` header first replays the retained events after
  that sequence (the engine keeps the last 256 events other than Alerts), then continues
  live. Without either, the stream starts live.
- `event: gap` (no `id`) marks lost events: the client's queue overflowed (1024 events) or the
  replay reached past the retained history. `dropped` is how many.
- A comment line is sent after 15 s without events; a client that sees nothing for longer
  should reconnect.
- Strings in events (messages, errors) are redacted like the diagnostic bundle.
- A stream ends when its token is revoked.

### Warmup progress

A node can report an estimate of its `warmup()` call and its progress
(`LifecycleContext::report_warmup_estimate()` / `report_warmup_progress()`, FR-NODE-014).
`deployments.create` runs warmup, so the deployment does not exist yet while it runs: follow it
in the event stream. A `WarmupProgress` event names the `graph` and the `node` and carries
`warmup`: `{state, estimatedNs, done, total, fraction, elapsedNs}`.

- `state` is `Running` while `warmup()` runs, then `Done` or `Failed` (the event's `error` and
  severity `WARN`). `estimatedNs` 0 means no estimate; `total` 0 means unknown, and `fraction`
  (`done / total`) is then `null`. `Done` sets `done` to `total` when the total is known.
- The engine coalesces the reports: at most one event per node every 250 ms, the first report
  and the end of `warmup()` always. The last report is always in the metrics. Like every kind
  except `Alert`, the events are in the replay history, and a recording does not store them.
- Afterwards each node of `deployments.metrics` has the same object as `warmup`. A node that
  reported nothing (also the plugin nodes of plugin host processes and remote nodes, which
  cannot report) has `state` `Unknown` with zero values.

### Deadline Hint

A node or an edge can declare an expected latency (FR-QOS-003; `NodeOptions::deadline`, the
type's `NodeDescriptor::deadline`, `EdgeOptions::latency_budget_ns`; in graph documents the
node's `deadline` `{budgetNs, onMiss}` and the edge option `latencyBudgetNs`). How a deadline is
derived, how it orders the activations of an execution domain and what each `onMiss` policy
(`Continue`, `Drop`, `Degrade`, `Fail`) does are documented on `DeadlineMissPolicy` in
`flowengine/node.h`. Each node of `deployments.metrics` has `deadline`:
`{activations, misses, drops, degraded, totalLatenessNs, maxLatenessNs}`.

- `activations` counts the process activations that started with a deadline; `misses` those
  that started after it, and `totalLatenessNs` / `maxLatenessNs` how late they started.
- `drops` are misses skipped under `Drop` (their inputs are released, `process()` is not
  called, and they are not in the node's `activations`); `degraded` are misses run under
  `Degrade`. A miss under `Fail` fails the run with `DeadlineExceeded` naming the node.
- A node without deadlines has all zeros. The Studio node inspector shows the counters once
  the node had an activation with a deadline.

### Resynchronization after a reconnect (FR-WEB-071)

1. `POST /v1/snapshot` → state plus `eventSequence`.
2. `GET /v1/events?after=<eventSequence>` (or `Last-Event-ID`) → every event after the
   snapshot, then live events.
3. Apply events in sequence order and ignore sequences already applied: the snapshot is
   taken after `eventSequence` was read, so it may already reflect some of the replayed
   events (delivery is at-least-once, never with a silent hole).
4. On `event: gap`, or when the connection drops, go back to 1.

`events.list` is the same as a long poll (`after`, `limit`, `timeoutNs`) for clients without
streaming.

## Debugging

Breakpoints, stepping and inspection of a deployment or a Run Plan Run
([debugging.md](debugging.md) has the semantics: what a stop holds, backpressure, steps,
the condition language, payload previews, the taint mark). A session is opened with
`debug.open` and kept until `debug.close` or the deployment is removed; the other calls fail
with `409 FailedPrecondition` without it.

```bash
POST /v1/debug.open    {"deployment": 3}
POST /v1/debug.break   {"deployment": 3, "kind": "BeforeActivation", "node": "detector",
                        "condition": "frame >= 100 && stream_key == 2"}
POST /v1/debug.wait    {"deployment": 3, "timeoutNs": 30000000000}   # or watch event: Debug
POST /v1/debug.inspect {"deployment": 3, "maxBytes": 64}
POST /v1/debug.step    {"deployment": 3, "kind": "Activation"}
POST /v1/debug.resume  {"deployment": 3}
```

- A stop holds one node (or, for a Run's `Phase` breakpoint, the Run before a phase); every
  other node keeps running and the held node's full input edges backpressure their
  producers. `deployments.stop`, `runs.cancel` and `runs.stopPhase` release stops.
- The first breakpoint hit or step of a run marks it debug-tainted: `progress.debugTainted`,
  `runs.get` `debugTainted`, a `Debug` event with action `Tainted`, and a `debug` entry of
  an active recording.
- `debug.inspect` returns headers, metadata, matcher candidates and payload previews
  (`hex`, at most `maxBytes` per payload) with metadata keys naming credentials and every
  known secret redacted.

| Policy | `debug.open` | `debug.break` / `step` / `resume`, packet intervention | `debug.inspect` with `node` |
|---|---|---|---|
| default | ✓ | ✓ | ✓ |
| `--safe-mode` (`ControlOptions::engine.debug.safe_mode`) | ✓ (`intrusive: false`) | `409 FailedPrecondition` naming safe mode, audited `Debug` | ✓ |
| `--no-debug` (`engine.debug.enabled = false`) | `409 FailedPrecondition` | — | — |

### Packet intervention

While a stop holds a node (FR-DEBUG-005; semantics in
[debugging.md](debugging.md#packet-intervention)), `debug` callers change its input:

```bash
POST /v1/debug.inject    {"deployment": 3, "stop": 7, "edge": "pass.out->detector.in",
                          "packet": {"header": {"packetId": 9001, "sequence": 100},
                                     "metadata": {"label": "probe"},
                                     "payloads": [{"hex": "0a0b0c"}]}}
POST /v1/debug.replace   {"deployment": 3, "stop": 7, "packet": {"metadata": {"gain": 2.5}}}
POST /v1/debug.drop      {"deployment": 3, "stop": 7}
POST /v1/debug.duplicate {"deployment": 3, "stop": 7}
```

- `stop` defaults to the oldest stop. `debug.inject` needs `edge`, an input edge of the held
  node; `debug.replace`, `debug.drop` and `debug.duplicate` act on the packet an `Edge` or
  `PacketId` breakpoint holds in its edge.
- A packet is `{"header": {packetId, streamKey, sequence (or frame), eventTimeNs,
  ingestTimeNs, schemaId, schemaVersion, configEpoch}, "metadata": {key: bool | integer |
  number | string}, "payloads": [{"hex": "<hex digits>"}]}`, every member optional, at most
  `kMaxDebugPacketBytes` (1 MiB) of payload; anything else is `400 InvalidArgument` naming
  the member. `debug.replace` keeps the held packet's header.
- A schema ID / version or payload memory domain the consuming port does not take is
  `400 InvalidArgument`; an edge without room `429 ResourceExhausted`; a stop that holds no
  packet in an edge (or one already dropped) `409 FailedPrecondition`.
- Each one publishes a `Debug` event (action `Injected`, `Replaced`, `Dropped`,
  `Duplicated`), is written to an active recording as an Intervention entry, and is audited
  `Debug` with the stop, edge and packet ID.

### Minimal repro bundles

`debug.repro` (permission `record`, audited `Export`: data leaves the engine) writes a repro
bundle of a recorded problem packet ([recording-format.md](recording-format.md#repro-bundles))
into `directory`, a name under `ControlOptions::recording_root` (a path when no root is set),
with every string redacted as in diagnostic bundles:

```bash
POST /v1/debug.repro {"recording": "night-run", "packetId": 4211, "directory": "repro-4211",
                      "graph": "inspection", "revision": 0, "profile": "line-3",
                      "runConfig": "night", "node": "detector",
                      "history": 1024, "lookahead": 16, "allowPartialPackets": false,
                      "expectCode": "Internal", "expectMessage": "process failed: ..."}
```

`recording` (default: the last recording; the active one is refused with
`409 FailedPrecondition` until it is stopped), `graph` (default: the only graph the
recording holds), `revision` (the repository revision whose node options go into the bundle;
default 0 = the revision the recording was made with, whichever is current now), `profile`
and `runConfig` (the
deployment profile and run config documents the recorded instance ran with, current
revisions: the node's entries of their parameter layers go into the bundle's `deployment` and
`runConfig`, as `flowengine repro create --deployment --run-config` does; without them the
bundle has the Graph layer only), `node`, `sequence` (instead of
or besides `packetId`), `history`, `lookahead`, `allowPartialPackets` and the expectation
are optional (`history` ≤ 65536, `lookahead` ≤ 4096). The result names the bundle `directory`, the `node` and its `type`, the
problem `packet` header, its `port` and `entrySequence`, the packets per input port
(`inputs`) and the `expected` status. Run it with `flowengine repro run <bundle>`.

A recording names the engine's `GraphRevision` numbers, which are only meaningful in the
process that made it. While it records, the control plane writes a Source record
([recording-format.md](recording-format.md#consistency-metadata-fr-rec-006-nfr-det-001),
format 1.5) for each revision its deployments run (deployed, cut over or changed in
membership): the repository revision. It marks the recordings it starts with metadata
`control.session` (this control plane) and `control.repository` (the repository's ID, kept in
`repository.json` of the repository directory and made on its first start; an in-memory
repository gets a new one per start). Without `revision`, debug.repro takes the revision
from the recording's Source records when `control.repository` names this repository, so it
still works after the service restarts over the same data directory; for a 1.4 recording
(no Source records) only the control plane that made it knows the revisions. A recording
made against another repository, or a 1.4 recording made before a restart, is refused with
`409 FailedPrecondition`, as is one whose graph no deployment ran (a Run Plan's, including a
Main graph expanded from a Prepare device list); one holding several revisions of the graph
(a cutover during the recording) is `400 InvalidArgument`. Name the `revision` then. The
audit detail names the graph revision used.

## Audit log

`audit.jsonl` (`ControlOptions::audit_log`) gets one JSON object per line, flushed per
record; sequences continue across restarts (a line cut short by a crash is closed and
skipped):

```json
{"sequence":17,"wallTimeNs":1791775091694506000,"class":"Config","action":"deployments.config",
 "principal":"alice","role":"configure","target":"deployment 3","outcome":"Ok",
 "detail":"set source.gain=2.5; boundary NextPacket; expected epoch 1; committed epoch 2",
 "grants":"","groups":[],"gateway":""}
```

Every record carries the caller's gateway identity: `groups` (asserted groups) and `gateway`
(the gateway's address, `host:port`), empty for token and CLI callers; for a gateway identity
`role` is `"grants"` and `grants` summarizes them (`"read,operate on Deployment line3-*;
read"`). A refused identity assertion is recorded with the asserted user and groups, as far as
they are valid, and the peer that sent it in `gateway`.

| Class | Recorded for |
|---|---|
| `Publish` | `documents.put`, `documents.publish`, `deployments.create`, `deployments.cutover`, `deployments.membership`, `deployments.delete` |
| `Rollback` | `documents.rollback` |
| `RunStart` | `deployments.start`, `deployments.resume`, `runs.start`, `runs.rerun` (the target is the new Run; a refusal names the source Run, the detail `rerun of run <id> phase <phase>`) |
| `RunStop` | `deployments.pause`, `deployments.drain`, `deployments.stop`, `runs.cancel`, `runs.stopPhase` |
| `Config` | `deployments.config`, `domains.update` |
| `Operation` | `deployments.operation` |
| `Debug` | `recording.start` (with a summary of the policy), `recording.stop`, `replay.compare`, `shadow.start`, `shadow.stop`, `debug.open`, `debug.close`, `debug.break`, `debug.unbreak`, `debug.resume`, `debug.step`, `debug.inspect`, `debug.inject`, `debug.replace`, `debug.drop`, `debug.duplicate` (safe-mode refusals included) |
| `Export` | `diagnostics.export`, `debug.repro`, `artifacts.download`, `artifacts.export`, `artifacts.fetch` (the download itself) |
| `Permission` | `tokens.create`, `tokens.revoke` |
| `Artifact` | `artifacts.pin`, `artifacts.unpin`, `artifacts.delete` (the detail names the deleted artifact) |
| `Access` | calls refused for lack of permission (on a resource too, also when the caller is answered `NotFound`), failed authentications, refused gateway assertions, remote peers refused by the allow-list |
| `Proxy` | commands an engine manager forwarded to a peer engine that need more than `read`, forwarded calls answered `502`, and forwarding refused to a caller whose grants are limited to resources (target `engine <id>`) |

Successful and failed attempts are both recorded (`outcome` is the status code). Details
show parameter values the way `param_value_to_string` does (SecretRefs by name) and are
redacted. Engine-level audit trails stay where they are: the Run Plan phase audit
(`RunEvent`) and the Operation audit (`operation_audit()`, `deployments.operation` results).

## Diagnostic bundle

`diagnostics.export` (CLI: `flowengine control diagnostics.export > bundle.json`) returns one
JSON document:

| Member | Contents |
|---|---|
| `kind` | `"flowengine.diagnostics"` |
| `version` | API version, document schema version, compiler |
| `system` | OS, architecture, hardware concurrency, capabilities, CPU topology summary |
| `config` | execution domains (with CPU placement) and every document with its current revision |
| `deployments` | each deployment's status, node metrics and edge metrics (topology) |
| `runs`, `recording` | Run Plan runs and the recording state |
| `logs`, `events` | the last 1000 log records and the retained events (`includeLogs`) |
| `redaction` | the policy applied |

Redaction (FR-SEC-004): documents hold only SecretRefs; every value the secret resolver
returned and every token are replaced by `[REDACTED]` wherever they appear (log messages,
event messages, audit details, any string of the bundle); members whose name names a
credential are replaced as well (the name split into words at `_`, `-`, `.` and camelCase,
any case: a word containing `password` or `secret`, a last word ending in `token` such as
`accessToken`, or an API key such as `apiKey` or `x-api-key`; counts such as `max_tokens` or
`tokenCount` are kept), whatever their type (a number, a
boolean, an object, an array or `null` becomes `"[REDACTED]"`), except SecretRef objects. Log records are redacted before they
reach the configured log sink. Values shorter than four characters are not treated as
secrets (they would mangle unrelated text).

## CLI

```bash
flowengine control commands                         # the command table
flowengine control documents.list --repo ./repo     # one command; --repo keeps documents
flowengine control documents.put --repo ./repo \
    --args '{"kind": "graph", "name": "g", "document": {...}}'
flowengine control --script steps.json              # a session in one process
```

A script is `[{"command": ..., "args": {...}, "as": "<role>", "expect": "<code>"}]`; an
argument `"$<n>.<member>"` takes a member of step `n`'s result (`"$3.id"`). The CLI exits 1
when a step's outcome differs from `expect` (default `Ok`); `expect` may also be an array of
codes, any one of which passes. `tests/cli/control_script.json` calls every command; its
recording steps also accept `Unimplemented`, so it passes with `FE_WITH_RECORDING=OFF`. `flowengine run <plan.json>` publishes the plan and runs it through the
same Control API.

## Limitations

- One request per connection (no keep-alive), no CORS, no TLS (gateway), no WebSocket.
- Tokens are stored in the token file in plain text, readable by the owner only. Enterprise
  identity comes from a trusted gateway's headers (`--gateway`); there is no OIDC and no
  signature on the assertion: the trust is the peer address, so the network between the gateway
  and the service must be one no one else can send from. Tokens and the six roles are not
  scoped to resources; per-resource grants are for gateway identities. The gateway
  configuration is read at start.
- Recordings store the engine's event timeline as published; nodes must not log secrets
  (the control plane redacts what it forwards, not what a recorder writes).
- Windows sockets (`src/platform/socket_windows.cpp`) are built by the Windows CI job only.
- Failed authentications are audited without a rate limit; the audit log grows with them.
- The artifact index is replaced by rename without fsync, like the repository and token
  files. Artifacts are not encrypted at rest (`encryption` accepts `"none"` only).
- Download tokens live in memory: a service restart drops them.
- Engine manager: peers are a static manifest (no discovery) reached over plain HTTP (no TLS
  client); event streams and artifact downloads of peers are not forwarded. Cross-engine
  artifacts are cached copies verified by SHA-256, not replicas (no consistency protocol); a
  platform without SHA-256 cannot bind other engines' artifacts.
- Repository and token files are replaced by rename without fsync: readers never see half a
  file, but a power loss right after a write can lose that write.
