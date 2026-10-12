# Recording container format 1.1

Recordings written by `fe::recording::Recorder` (`include/flowengine/recording/`) and read by
`fe::recording::RecordingReader`. The layout borrows MCAP's ideas (chunks of entries, a
summary that repeats the header records and indexes the chunks, a footer pointing at the
summary) without depending on it. Implementation: `src/recording/format.{h,cpp}`.

## Recording directory

A recording is a directory of segment files named `segment-NNNNNN.ferec`, numbered from 1 in
write order. Every segment is self-describing (it starts with the metadata and every graph,
plan and channel known so far), so retention and the `DropOldestSegment` disk-full policy can
delete old segments without making the rest unreadable. A reader opens the directory (all
segments in name order) or a single segment file.

## Segment file

All integers are little-endian. Strings are `u64 length` + bytes (UTF-8, not terminated).

```
File header (16 bytes)   magic 89 46 45 52 45 43 0D 0A ("\x89FEREC\r\n"), u16 major, u16 minor,
                         u32 flags (bit 0 = little-endian, always set)
Metadata record          first record of every segment
Graph / Plan / Channel   header records known when the segment was opened
ClockSync record
{ Chunk | Graph | Plan | Channel }*    in write order; header records appear before the
                                       first chunk that refers to them
--- summary (closed segments only) ---
Graph* Plan* Channel*    every header record of the recording so far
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
| 5 | Artifact | artifact metadata (id, name, type, schema version, run, phase, attempt, producer, storage, uri, size, checksum, config epoch, optional freeze point) |
| 6 | LevelChange | u8 new packet level cap, reason |
| 7 | Debug (1.1) | u64 engine sequence, i64 event time, i64 wall time, u8 action, u64 run id, u64 plan run id, u8 phase (0xFF none), graph, node, edge, u64 stop, u64 breakpoint, u8 stop point, u8 step (0xFF none), u8 has packet, u64 packet id, u64 packet sequence, message |

Readers skip entries with an unknown type.

A Debug entry records one `EventKind::Debug` event (`flowengine/debug.h`): actions 0
SessionOpened, 1 SessionClosed, 2 BreakpointAdded, 3 BreakpointRemoved, 4 Stopped, 5 Resumed,
6 Tainted; stop points 0 BeforeActivation, 1 AfterActivation, 2 EdgePush, 3 PacketEmitted,
4 PhaseStart; steps 0 Packet, 1 Bundle, 2 Activation, 3 Phase. Debug events are always
recorded, whatever the recording points, and only as Debug entries (never as Timeline
entries, whose event kind a 1.0 reader would not know): a recording of a run that a
breakpoint or step disturbed carries its `Tainted` entry (`run id`, or `plan run id` for a
Run).

## Consistency metadata (FR-REC-006, NFR-DET-001)

`fe.format`, `fe.engine.version`, `fe.platform`, `fe.arch`, `fe.compiler`, `fe.byte_order`,
`fe.recording.id`, `fe.recording.created_system_ns`, `fe.clock`, `fe.policy.*` (mode, points,
windows, overflow and disk-full policies, capacity, bandwidth, codecs) and
`fe.segment.index`. Graph records carry the graph revisions with node type IDs, semantic and
implementation versions and port schemas; Plan records the Run Plan revisions; ClockSync
records map record times to wall time (one per segment open, close and at most once a second
between chunks); the Config Epoch timeline is the `ConfigCommitted` timeline entries, which
are always recorded. Membership Epochs (not modelled yet) appear in each packet header.
Debug-tainted runs are marked by Debug entries (1.1, above).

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
