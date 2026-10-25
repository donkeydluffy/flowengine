# Recording container format 1.5

Recordings written by `fe::recording::Recorder` (`include/flowengine/recording/`) and read by
`fe::recording::RecordingReader`. The layout borrows MCAP's ideas (chunks of entries, a
summary that repeats the header records and indexes the chunks, a footer pointing at the
summary) without depending on it. Implementation: `src/recording/format.{h,cpp}`.

## Recording directory

A recording is a directory of segment files named `segment-NNNNNN.ferec`, numbered from 1 in
write order. Every segment is self-describing (it starts with the metadata and every graph,
plan, channel, membership and graph source known so far), so retention and the `DropOldestSegment` disk-full policy can
delete old segments without making the rest unreadable. A reader opens the directory (all
segments in name order) or a single segment file.

## Segment file

All integers are little-endian. Strings are `u64 length` + bytes (UTF-8, not terminated).

```
File header (16 bytes)   magic 89 46 45 52 45 43 0D 0A ("\x89FEREC\r\n"), u16 major, u16 minor,
                         u32 flags (bit 0 = little-endian, always set)
Metadata record          first record of every segment
Graph / Plan / Channel / Membership / Source   header records known when the segment was
                                              opened
ClockSync record
{ Chunk | Graph | Plan | Channel | Membership | Source }*   in write order; header records
                                                   appear before the first chunk that refers
                                                   to them
--- summary (closed segments only) ---
Graph* Plan* Channel* Membership* Source*   every header record of the recording so far
ClockSync, Statistics, Index
Footer                   u64 summary offset, magic
```

### Records

Every top-level record is

| field    | type | |
|----------|------|---|
| op       | u8   | record type |
| reserved | u8[3]| 0 |
| crc      | u32  | CRC-32 (IEEE 802.3, the zlib polynomial) of the body |
| length   | u64  | body length |
| body     | length bytes | |

| op | record | body |
|----|--------|------|
| 1 | Metadata | u32 n, n x (key, value) strings. Keys `fe.*` are written by the SDK (below); others come from `RecordingPolicy::user_metadata` |
| 2 | Graph | name, u64 revision, u32 nodes x (id, type id, u32 major, minor, patch, implementation version, inputs, outputs; ports = u32 n x (id, data type, u32 schema id, u32 schema version)), u32 edges x (id, from node, from port, to node, to port) |
| 3 | Channel | u32 id, u32 point index, u8 point kind, u8 level, graph, u64 revision, u8 phase (0xFF none), u64 plan run id, edge, from node, from port, to node, to port |
| 4 | Chunk | chunk header, then the stored entries (see below) |
| 5 | Plan | name, u64 revision, u32 phases x (u8 phase, graph name, u64 graph revision) |
| 6 | ClockSync | i64 steady-clock ns, i64 system-clock ns read together |
| 7 | Index | u32 n, n x (u64 chunk offset in the segment, u64 stored bytes, chunk header) |
| 8 | Statistics | u32 n, n x (key string, u64 value): recorder counters at segment close |
| 9 | Footer | u64 summary offset, magic (8 bytes); always the last 32 bytes of a closed segment |
| 10 | Membership (1.3) | graph, u64 graph revision, u64 plan run id, u8 phase (0xFF none), u64 Membership Epoch, i64 record time when the recorder first saw the instance |
| 11 | Source (1.5) | graph, u64 graph revision, u64 source revision, u64 Membership Epoch of the instance that ran it |

Readers skip records with an unknown op.

### Chunks

Chunk header: `u64 first sequence, u64 last sequence, i64 min time, i64 max time, u32 entries,
u32 packets, u32 compression codec id, u32 encryption codec id, u64 raw length, u32 n, n x u32
channel` (the channels with packets in the chunk, increasing). The stored bytes are the raw
entries transformed by the compression codec, then the encryption codec (id 0 = none; ids
1..1023 are reserved for codecs shipped with the SDK; this release ships none).

Entries inside a chunk: `u8 type, u64 sequence, i64 time, u64 length, body`. The sequence is
the recording sequence: it increases by one per entry in file order (a chunk's entries have
consecutive sequences). The time is the record time on the recorder clock (the steady clock
unless `RecorderOptions::clock` is set); it does not decrease within a channel.

| type | entry | body |
|------|-------|------|
| 1 | Packet | u32 channel, u8 level, u8 flags (1 = degraded, 2 = control packet), packet header (engine packet codec), u32 payload count, u64 payload bytes; HeaderMetadata and FullPayload: metadata (engine packet codec); FullPayload: per payload its layout (engine packet codec) and bytes |
| 2 | Timeline | u8 log, event: u64 engine sequence, u8 kind, u8 severity, i64 time, i64 wall time, u64 run id, u64 plan run id, u8 phase, graph, node, domain, u64 config epoch, u8 has packet, u64 packet id, u64 packet sequence, u64 trace id high, low, component, message, u8 error code, error message, u8 run state, u8 run mode, u64 dropped, then u32 n x (key, value) details |
| 3 | Loss | u32 channel (0 = several / timeline), u64 count, u8 reason (0 queue full, 1 stopped, 2 disk full, 3 event gap) |
| 4 | Trigger | reason, i64 window from, i64 window to |
| 5 | Artifact | artifact metadata (id, name, type, schema version, run, phase, attempt, producer, storage, uri, size, checksum, config epoch, optional freeze point: run, barrier id and name, graph, revision, config epoch, snapshot location, participants, then (1.3) u64 Membership Epoch) |
| 6 | LevelChange | u8 new packet level cap, reason |
| 7 | Debug (1.1) | u64 engine sequence, i64 event time, i64 wall time, u8 action, u64 run id, u64 plan run id, u8 phase (0xFF none), graph, node, edge, u64 stop, u64 breakpoint, u8 stop point, u8 step (0xFF none), u8 has packet, u64 packet id, u64 packet sequence, message |
| 8 | Intervention (1.2) | the Debug body, with action 7 Injected, 8 Replaced, 9 Dropped or 10 Duplicated |

Readers skip entries with an unknown type.

A Debug entry records one `EventKind::Debug` event (`flowengine/debug.h`): actions 0
SessionOpened, 1 SessionClosed, 2 BreakpointAdded, 3 BreakpointRemoved, 4 Stopped, 5 Resumed,
6 Tainted; stop points 0 BeforeActivation, 1 AfterActivation, 2 EdgePush, 3 PacketEmitted,
4 PhaseStart; steps 0 Packet, 1 Bundle, 2 Activation, 3 Phase. Debug events are always
recorded, whatever the recording points, and only as Debug entries (never as Timeline
entries, whose event kind a 1.0 reader would not know): a recording of a run that a
breakpoint or step disturbed carries its `Tainted` entry (`run id`, or `plan run id` for a
Run).

An Intervention entry records a packet intervention of a debug session (`DebugSession::
inject`, `replace`, `drop`, `duplicate`): the stop, the edge and the packet concerned (the
injected one, or the held one). It is a type of its own because a 1.1 reader checks the
Debug action and would report a chunk with an unknown action as corrupt; 1.0 and 1.1 readers
skip type 8. Readers of 1.2 return both types as `EntryKind::Debug`. Packets an intervention
puts into an edge are tapped like pushed packets, so a recording that observes the edge holds
them as Packet entries too.

## Consistency metadata (FR-REC-006, NFR-DET-001)

`fe.format`, `fe.engine.version`, `fe.platform`, `fe.arch`, `fe.compiler`, `fe.byte_order`,
`fe.recording.id`, `fe.recording.created_system_ns`, `fe.clock`, `fe.policy.*` (mode, points,
windows, overflow and disk-full policies, capacity, bandwidth, codecs) and
`fe.segment.index`. Graph records carry the graph revisions with node type IDs, semantic and
implementation versions and port schemas; Plan records the Run Plan revisions; ClockSync
records map record times to wall time (one per segment open, close and at most once a second
between chunks); the Config Epoch timeline is the `ConfigCommitted` timeline entries, which
are always recorded. Membership Epochs (1.3) are Membership records, one per graph instance
(graph revision, Run and phase) whose edges were offered to the recorder (a graph without edges
has none), and appear in each packet header the instance's nodes stamped and in the freeze
point of artifacts a Finalize freeze exported. A 1.3 Artifact body is the 1.2 body plus the
trailing epoch, which 1.2 readers skip; readers of 1.3 read 0 when it is absent. A revision
cutover (`Engine::cutover()`, 1.4) of an instance the recording observes shows as the new
instance's Graph and Membership records, its packets on channels of their own, and a
`Cutover` timeline entry naming the revisions and the switch gap.
Debug-tainted runs are marked by Debug entries (1.1, above), packet interventions by
Intervention entries (1.2).

An Artifact entry names an artifact of the recording engine's catalog by its id. The format
carries no reference: the recorder holds one on each artifact it lists in the engine's catalog,
by the recording's name, for as long as the recording's directory exists, so retention never
removes an artifact a recording lists (FR-ART-004, `include/flowengine/artifact.h` "Reference
counting"). The catalog keeps these references in its own index.

Graph revisions in a recording are the engine's `GraphRevision::revision()` numbers, which are
only meaningful in the process that made it. A Source record (1.5, `Recorder::
describe_source()`) says where one came from: the revision of the document it was loaded from,
and the Membership Epoch of the instance that ran it, one per distinct source. The SDK writes
none by itself; the control plane writes one for each graph revision a deployment runs while
it records (deploy, cutover, membership change: the repository revision), and adds metadata
`control.session` (the control plane, one per process run) and `control.repository` (the
repository the source revisions belong to, kept in its `repository.json`;
[control-api.md](control-api.md#minimal-repro-bundles)). A Run Plan's graphs, including a Main
graph expanded from a Prepare device list ([membership.md](membership.md)), have no Source
record: no deployment ran them. `flowengine recording info` lists them (`source: <graph>@<revision>
from revision <source revision> epoch <Membership Epoch>`; `sources` with `--format json`), as
does the recording header of the Control API's `recording.timeline`.

## Crash tolerance

The writer appends and flushes chunk by chunk. A segment without a valid footer (a crash, a
full disk, a cut-off copy) is read by scanning records from the start and stopping at the
first record that is partial or fails its CRC: everything before it is readable, and the
reader reports the segment as truncated with the offset and reason. A closed segment is read
through its index; a chunk damaged later is reported (`DataLoss`) when it is read.

## Versioning (NFR-COMP-003)

The major version changes only with incompatible layout changes; readers refuse other
major versions with `FailedPrecondition`. Minor versions only add record ops, entry types or
trailing fields, which older readers skip.

| Version | Adds |
|---|---|
| 1.0 | — |
| 1.1 | Debug entries (type 7) |
| 1.2 | Intervention entries (type 8) |
| 1.3 | Membership records (op 10); Membership Epoch after an Artifact entry's freeze point |
| 1.4 | Timeline entries of event kinds 13 `Cutover` and 14 `DomainUpdated` (revision cutovers and execution domain updates; the layout is unchanged, readers of 1.3 and older decode them as an unknown kind) |
| 1.5 | Source records (op 11): the source revision and Membership Epoch of a graph revision; readers of 1.4 and older skip them |

## Repro bundles

A minimal repro bundle (FR-DEBUG-007; [debugging.md](debugging.md#minimal-repro-bundles);
`flowengine/control/repro.h`) is a directory:

| File | Contents |
|---|---|
| `repro.json` | the Node Test Harness script (below) |
| `graph.json` | a graph document (`flowengine.graph`) named `<graph>-repro` holding the node alone with its options (Graph-layer configuration); each input port is bound to a graph input and each output port to a graph output named after the port. Strings are redacted |
| `recording/` | a recording subset in this format: one segment with the source's consistency metadata (plus `fe.repro.source` = the source's `fe.recording.id` and `fe.repro.node`), its graph, plan, membership and source records, the channels into the node, and the kept packet entries in recording order, renumbered from 1 at their recorded level and record times (`recording::write_recording_subset()`) |

`repro.json`:

```json
{
  "schemaVersion": 1,
  "kind": "flowengine.repro",
  "node": "work",
  "type": "r.fail_on",
  "version": "1.0.0",
  "implementationVersion": "test",
  "graph": "graph.json",
  "recording": "recording",
  "inputs": {"in": [3]},
  "deployment": {},
  "runConfig": {"threshold": 2},
  "problem": {"packetId": 103, "sequence": 3, "port": "in", "channel": 3, "entrySequence": 4},
  "expected": {"code": "InvalidArgument", "message": "process failed: bad value 3 ..."},
  "source": {"recording": "/data/rec", "recordingId": "...", "entrySequence": 912,
             "graph": "chain", "graphRevision": 7}
}
```

| Member | Meaning |
|---|---|
| `node`, `type`, `version`, `implementationVersion` | the node and the type it ran (the harness takes the type from its registry) |
| `inputs` | per input port, the channels of the subset whose packets it receives, fed in recording order, then End-of-Stream |
| `deployment`, `runConfig` | the node's parameter values in those layers (`NodeTestCase::deployment`, `::run_config`) |
| `problem` | the problem packet: header packet ID and sequence, port, channel and its sequence in the subset |
| `expected` | the status to reproduce: a `StatusCode` name and the message after the engine's `node '<id>' (type <t>) ` prefix (empty = any) |
| `source` | where it was taken from: recording path and ID, the problem packet's recording sequence there, graph name and revision |

`run_repro_bundle()` (CLI `flowengine repro run <bundle>`) loads `graph.json` with the
registry, runs the node in the Node Test Harness on the subset's packets and reports
`reproduced` when the status code matches and the expected message is found in the actual
one. A newer `schemaVersion` is refused.
