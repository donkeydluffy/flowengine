// Wire protocol between an engine and a plugin host process (B8, FR-IPC-001/002). Self-
// written framing over a byte-stream transport (src/platform/transport.h: a Unix domain
// socket, a named pipe or TCP); no third-party code.
//
// Frame: a fixed 32-byte header, the head, then the payload bytes.
//
//   magic u32 'FEPH' | type u16 | reserved u16 | call u64 | head_size u32 |
//   payload_count u32 | payload_size u64
//   head:     payload_count x u64 payload lengths, then the message fields (ByteWriter,
//             native little-endian, as the packet codec of src/internal/packet_codec.h)
//   payloads: payload_size bytes, the payloads back to back, written in chunks of at most
//             the negotiated chunk size
//
// Payload bytes are copied (CopyReason::Ipc) into buffers of the receiver's pool, one copy
// per payload; packets refer to their payloads by index.
//
// Chunk checksums (E3, FR-DATA-021; from version 6). Each inline payload (see below) gets a
// sequence number: the count of inline payloads the sender wrote on that connection before it
// (per direction, starting at 0, across frames). Its bytes then travel as chunks of at most
// the negotiated chunk size, each behind a 20-byte chunk header:
//   payload sequence u64 | chunk index u32 (0, 1, ... within the payload) | chunk length u32 |
//   crc32c u32 (CRC32C, src/internal/crc32c.h, of the 16 header bytes above and the chunk bytes)
// A zero-length payload has no chunk but uses its sequence number. The receiver checks the
// sequence number, the chunk index, the length (1 up to the bytes the payload still lacks) and
// the checksum of every chunk before it uses the bytes; a mismatch, a repeated, skipped or
// reordered chunk or payload is a protocol violation like a malformed header (DataLoss, the
// connection is unusable afterwards). Up to version 5 the payload bytes follow back to back
// without chunk headers. Payloads that travel through shared memory (below) have no bytes in
// the channel, so they have neither a sequence number nor a checksum: the segment is memory
// both processes map, and a copy that never happens cannot be corrupted in transit. With shared
// memory negotiated (C13, FE_WITH_SHM_IPC, the kTransportSharedMemory bit on both ends) a payload
// may instead travel as a location in a shared memory segment: the frame then sets kFrameShared in
// its reserved field, and its head carries a location table (payload_count x kLocationSize bytes:
// place u8, segment u32, block u64, offset u64) between the payload length table and the message
// fields; only Inline payloads have bytes in the payload section. Lengths, payload_size,
// the limits and frame_cost() stay those of the logical payloads, so flow control is the
// same whichever way a payload travels. See process_plugin/shm_link.h. A sender writes a whole
// frame under its send lock, so frames never interleave. Every inbound frame is checked before
// anything is allocated for it: magic, known type, head and payload sizes against the negotiated
// limits, payload lengths adding up; every message field is decoded with bounds checks.
//
// Conversation. The engine starts the host with the endpoint name, accepts its connection
// and sends Hello (protocol versions it speaks, limits, plugin library, loader options, CPU
// placement, resource limits; from version 2 the transport and its capability bits, from 5
// the sandbox). The
// host answers HelloReply with the version it chose, the capabilities and limits it accepts,
// the plugin's node descriptors and the limits and CPU placement it applied (from version 2
// the transport, its capability bits and message limit), or an error. Then the engine sends
// Requests (one per Node call, call ID unique per connection) and the host answers each with
// Reply. While a Process or Flush request runs the host sends Emit (credit-based: at most the
// negotiated window of unacknowledged payload bytes per call; the engine acknowledges with
// EmitAck after the packet reached the engine), Log, SourceDone and Position under that
// call's ID. Credits are frame_cost() units (head, payload and a per-payload charge).
// Ping/Pong carry heartbeats both ways; Cancel asks the host to cancel an instance's work;
// Shutdown ends the host.
//
// Round trips (E5, FR-OBS-006). The engine's Ping carries a sequence number (from 1, per
// connection role, never reused) in the call field of the frame header, and the Pong echoes
// the call field of the Ping it answers, as every host since version 1 does: the engine
// measures the time from writing the Ping to reading the Pong (src/process_plugin/
// transport_stats.h). Nothing on the wire changed, so there is no version or capability bit:
// a peer that answers with call 0, or does not answer, simply leaves the round trip unknown
// (TransportMetrics).
//
// Artifact reads (D8, FR-ART-005; with kTransportArtifactRead on both ends). During a Process
// or Flush call the host may read committed artifacts of the engine by handle, under that
// call's ID and on its channel (a remote session's data channel), pulling the content in
// chunks:
//   ArtifactOpen   transfer u32, handle text
//   ArtifactOpened transfer u32, Status, then when OK: id u64, storage u8, size u64,
//                  checksum u64, sha256 text, name text, type text
//   ArtifactRead   transfer u32, offset u64, length u32 (1..kArtifactReadMax)
//   ArtifactData   transfer u32, offset u64, Status; one payload: the bytes (at most the
//                  length asked for; fewer only at the end of the content)
//   ArtifactClose  transfer u32 (no answer; frames of the transfer still on the way are
//                  dropped)
// The host chooses transfer IDs per call. Credit: at most kArtifactReadsInFlight reads of a
// call are unanswered at once, each at most kArtifactReadMax bytes (and the negotiated
// message limit); the engine treats more as a protocol violation. The host verifies the
// checksums when it reached the end. A transfer the host gave up on before its ArtifactOpened
// arrived stays open on the engine until the call ends. No message carries a path.
//
// Codecs (E10, FR-DATA-032; from version 8). The engine's Hello offers the codecs of the
// registry its loader registers into (name, version) and the data types bound to them (schema
// ID, codec name; flowengine/codec.h); the HelloReply lists the offered codecs the host has too,
// same name and version, in the order offered. On a connection of version 8 or later every
// payload of a packet (put_packet()) carries a codec byte after its payload index: 0 = its
// bytes as they are, n = encoded with the n-th codec of the HelloReply. The payload's layout
// (its length) is the decoded one; the frame's payload length table, the credits and
// frame_cost() count the encoded bytes that travel. Either end encodes a payload whose packet's
// PacketHeader::schema_id is bound to a shared codec, unless the connection shares memory, the
// payload is empty, encoding does not make it smaller, or the decoded bytes of the payloads it
// encoded in the frame would pass the negotiated message limit (the limit bounds the decoded
// frame as it bounds an uncoded one). The receiver takes a buffer of its pool for the layout's
// length first, then decodes with that length as the bound (a payload that does not decode to
// exactly that length, or decoded bytes of a frame beyond the message limit, are a protocol
// violation). With an older peer no codec is shared and there is no codec byte: payloads travel
// as before.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/codec.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"
#include "platform/transport.h"

namespace fe::process_plugin {

// Protocol version of this build and the oldest one it still speaks (FR-PLUGIN-002).
// Version 2 appends the transport fields to Hello and HelloReply (C1), version 3 the session
// fields (C2: the channel role and the session token that bind a remote node's control and
// data connections), version 4 the further resource limits to Hello (D12), version 5 the
// sandbox to Hello and HelloReply (D13); an older peer neither sends nor reads them. Version
// 6 adds the sequence numbers and chunk checksums of payloads (E3), which change the bytes
// of a frame, not its message fields: both ends use them when the HelloReply version is 6 or
// later (the host answers min(engine's max_version, its own)); with an older peer neither
// end writes or expects chunk headers, and the connection works as version 5 did. Version 7
// appends the determinism declaration of every node type (E6, NFR-DET-002) to HelloReply;
// with an older peer a type is deterministic. Version 8 appends the codecs to Hello and
// HelloReply and a codec byte to every payload of a packet (E10, see the top of this file);
// with an older peer no codec is shared.
inline constexpr std::uint32_t kProtocolVersion = 8;
inline constexpr std::uint32_t kOldestProtocolVersion = 1;
// The first version whose Hello and HelloReply carry the transport fields.
inline constexpr std::uint32_t kTransportFieldsVersion = 2;
// The first version whose Hello and HelloReply carry the session fields.
inline constexpr std::uint32_t kSessionFieldsVersion = 3;
// The first version whose Hello carries the open files, file size, processes and CPU
// bandwidth limits.
inline constexpr std::uint32_t kLimitFieldsVersion = 4;
// The first version whose Hello and HelloReply carry the sandbox fields.
inline constexpr std::uint32_t kSandboxFieldsVersion = 5;
// The first version whose inline payloads travel as chunks with sequence number and CRC32C.
inline constexpr std::uint32_t kChunkChecksumVersion = 6;
// The first version whose HelloReply carries the determinism and tolerance of its node types.
inline constexpr std::uint32_t kDeterminismFieldsVersion = 7;
// The first version whose Hello and HelloReply carry codecs and whose packets carry a codec byte
// per payload.
inline constexpr std::uint32_t kCodecFieldsVersion = 8;
// Codecs a Hello offers, and bindings it carries, at most.
inline constexpr std::size_t kMaxCodecs = 64;
inline constexpr std::size_t kMaxCodecBindings = 4096;

// Transport capability bits of Hello and HelloReply (version 2). A capability is used only
// when both ends set it; unknown bits are ignored.
// The end can share payload memory with its peer instead of copying (C13, FE_WITH_SHM_IPC:
// set by an engine and a plugin host built with it, over a local transport only).
inline constexpr std::uint32_t kTransportSharedMemory = 1U << 0U;
// The end reads artifacts by handle over the data channel (D8, FR-ART-005): an engine that
// can serve them from its catalog, a plugin or remote host of this version. Only then may
// the host send ArtifactOpen, ArtifactRead and ArtifactClose.
inline constexpr std::uint32_t kTransportArtifactRead = 1U << 1U;

// The role of a connection in a session (Hello, version 3). A process plugin has one Control
// connection that carries everything. A remote node session has two (C2, FR-REMOTE-001): the
// Control connection carries the handshake, lifecycle and configuration calls, Operations,
// heartbeats, cancellation and errors; the Data connection carries the activations (Process
// and Flush requests with their packets, the Emits, acknowledgements and replies of those
// calls). Every frame of a call travels on the connection its Request used, so a call's
// frames never overtake each other.
enum class ChannelRole : std::uint8_t {
  Control = 0,
  Data = 1,
};

inline constexpr std::uint32_t kFrameMagic = 0x48504546U;  // "FEPH"
inline constexpr std::size_t kFrameHeaderSize = 32;
// The largest message limit an engine asks for (ProcessPluginOptions::max_message_bytes,
// RemoteNodeOptions::max_message_bytes); a host refuses a Hello with a larger one.
inline constexpr std::uint64_t kMaxMessageBytes = std::uint64_t{256} << 20U;
// Limits before the handshake settled them (Hello and HelloReply only).
inline constexpr std::size_t kHandshakeMaxHead = std::size_t{4} << 20U;
// Payloads per frame.
inline constexpr std::uint32_t kMaxPayloadsPerFrame = 4096;
// Frame header flag (in the reserved u16): the head carries a location table.
inline constexpr std::uint16_t kFrameShared = 1U << 0U;
// Bytes of one location table entry.
inline constexpr std::size_t kLocationSize = 21;
// Bytes of the header in front of every payload chunk from version 6 (see the top of this file).
inline constexpr std::size_t kChunkHeaderSize = 20;
// Artifact reads (D8): the largest ArtifactRead, and the unanswered ArtifactReads a call
// may have at once (the read-ahead credit).
inline constexpr std::uint32_t kArtifactReadMax = std::uint32_t{256} << 10U;
inline constexpr std::uint32_t kArtifactReadsInFlight = 4;
// Transfers a call may have open at once.
inline constexpr std::uint32_t kArtifactTransfersPerCall = 16;

// Sent as u16 on the wire.
enum class MessageType : std::uint8_t {
  // Engine -> host.
  Hello = 1,
  Request = 2,
  EmitAck = 3,
  Cancel = 4,
  Ping = 5,
  Shutdown = 6,
  // Shared memory (C13), only when negotiated: the engine offers a segment of its pools, and
  // withdraws it when the pool ended.
  ShmAttach = 7,
  ShmDetach = 8,
  // Artifact reads (D8), only when negotiated: the answers to ArtifactOpen and ArtifactRead.
  ArtifactOpened = 9,
  ArtifactData = 10,
  // Host -> engine.
  HelloReply = 32,
  Reply = 33,
  Emit = 34,
  Log = 35,
  SourceDone = 36,
  Position = 37,
  Pong = 38,
  // Shared memory (C13), only when negotiated: the host gives payload references back, and
  // answers a ShmAttach.
  ShmRelease = 39,
  ShmAttached = 40,
  // Artifact reads (D8), only when negotiated, during an activation and under its call.
  ArtifactOpen = 41,
  ArtifactRead = 42,
  ArtifactClose = 43,
};

bool known_message_type(std::uint16_t type) noexcept;
const char* message_type_name(MessageType type) noexcept;

// The Node call a Request carries. A Request's fields: kind u16, instance u64, then the
// call's arguments; a Reply's: the Status, then the call's results (Snapshot: the state
// records; Invoke: the result values). Node::on_cancel() travels as a Cancel message
// (instance u64), served by the host's reader at once.
enum class CallKind : std::uint8_t {
  Create = 0,
  Destroy = 1,
  Configure = 2,
  Prepare = 3,
  InitializeState = 4,
  Warmup = 5,
  Start = 6,
  Process = 7,
  Flush = 8,
  Snapshot = 9,
  PrepareFreeze = 10,
  AbortFreeze = 11,
  PrepareUpdate = 12,
  AbortUpdate = 13,
  ApplyUpdate = 14,
  Invoke = 15,
  Stop = 16,
  ValidateParams = 17,
};

inline constexpr std::uint16_t kMaxCallKind = 17;
const char* call_kind_name(CallKind kind) noexcept;

// Limits a receiver applies to every frame.
struct FrameLimits {
  std::size_t max_head = kHandshakeMaxHead;
  std::uint64_t max_payload = 0;
};

// A message to send: the head fields and the payloads its packets refer to.
struct Outgoing {
  MessageType type = MessageType::Ping;
  std::uint64_t call = 0;
  detail::ByteWriter head;
  std::vector<BufferView> payloads;
  // put_packet(): the decoded bytes of the payloads it encoded so far (version 8), kept within
  // the message limit like the payloads that travel as they are.
  std::uint64_t coded_bytes = 0;
};

// What a frame costs the receiver's per-call credit: head bytes (with the payload length
// table), payload bytes, and a fixed charge per payload buffer (zero-length payloads still
// take a buffer). The host's Emit credit and the engine's acknowledgements use it.
inline constexpr std::uint64_t kPayloadCharge = 4096;
inline std::uint64_t frame_cost(std::uint64_t head_bytes, std::uint64_t payload_bytes,
                                std::uint64_t payloads) noexcept {
  return head_bytes + payload_bytes + (payloads * kPayloadCharge);
}

// ResourceExhausted when `message` would exceed `limits` (its head with the payload length
// table, or its payload bytes): the peer would refuse the frame as a protocol violation.
Status check_limits(const Outgoing& message, const FrameLimits& limits);

// How a payload travels (location table, kFrameShared frames).
enum class PayloadPlace : std::uint8_t {
  // Its bytes are in the frame's payload section.
  Inline = 0,
  // In a segment of the sender's shared memory pools the receiver attached (ShmAttach).
  SenderSegment = 1,
  // In a segment of the receiver's pools: a payload the receiver sent by reference, sent back.
  ReceiverSegment = 2,
};

inline constexpr std::uint8_t kMaxPayloadPlace = 2;

// A payload's location: `block` is the offset of its buffer's first byte in the segment,
// `offset` that of the payload's first byte.
struct PayloadLocation {
  PayloadPlace place = PayloadPlace::Inline;
  std::uint32_t segment = 0;
  std::uint64_t block = 0;
  std::uint64_t offset = 0;
};

// A received message. `payloads` hold the copied payload bytes, or the buffers of payloads
// that travelled through shared memory.
struct Incoming {
  MessageType type = MessageType::Ping;
  std::uint64_t call = 0;
  std::vector<std::uint8_t> head;
  // Where the message fields start in `head` (after the payload length and location tables).
  std::size_t fields = 0;
  // Bytes of the location table in `head` (0 without one).
  std::size_t locations = 0;
  std::vector<BufferHandle> payloads;
  // With a location table: the payloads' bytes, one view per payload (a payload sent back by
  // reference is a window of its buffer). Empty otherwise: each payload is its whole buffer.
  std::vector<BufferView> windows;
  // Payload bytes of the frame (logical: shared payloads count with their length).
  std::uint64_t payload_bytes = 0;
  // get_packet(): the decoded bytes of the coded payloads of the frame so far (version 8). The
  // frame is refused once they pass the message limit, as an uncoded frame would be.
  mutable std::uint64_t decoded_bytes = 0;

  detail::ByteReader reader() const noexcept {
    return {head.data() + fields, head.size() - fields};
  }
  std::uint64_t cost() const noexcept {
    return frame_cost(head.size() - locations, payload_bytes, payloads.size());
  }
};

class Channel;
class TransportCounters;

// Payload transfer through shared memory on one channel (C13; the implementations are in
// process_plugin/shm_link.h, built with FE_WITH_SHM_IPC). A channel without one copies every
// payload and refuses kFrameShared frames and the shared memory messages as violations.
class SharedPayloads {
 public:
  SharedPayloads() = default;
  SharedPayloads(const SharedPayloads&) = delete;
  SharedPayloads& operator=(const SharedPayloads&) = delete;
  SharedPayloads(SharedPayloads&&) = delete;
  SharedPayloads& operator=(SharedPayloads&&) = delete;
  virtual ~SharedPayloads() = default;

  // The channel took the link (Channel::share()).
  virtual void start(Channel& channel) = 0;
  // Under the channel's send lock, before every frame is written: where each payload of
  // `message` goes (`places` stays empty when every payload is copied) and the frames to
  // write first.
  virtual void plan(const Outgoing& message, std::vector<PayloadLocation>& places,
                    std::vector<Outgoing>& before) = 0;
  // A received payload of `length` bytes at `place` (not Inline): its buffer and its bytes.
  // DataLoss when the peer could not have sent it; another error when it cannot be taken.
  virtual Status resolve(const PayloadLocation& place, std::uint64_t length, const BufferPool& pool,
                         BufferHandle& buffer, BufferView& window) = 0;
  // A ShmAttach, ShmDetach, ShmAttached or ShmRelease frame, on the reader thread; may answer
  // on `channel`. DataLoss when it breaks the protocol.
  virtual Status control(Channel& channel, const Incoming& message) = 0;
  // The connection lost its peer without a Shutdown: removes what the peer could not.
  virtual void peer_lost(std::int64_t timeout_ns) noexcept = 0;
  // The channel ended: references the peer held are given back, threads stop.
  virtual void close() noexcept = 0;
};

// One end of a connection: thread-safe sends, one reader.
class Channel {
 public:
  // `transport`: the connected byte stream (not null), owned by the channel; `chunk_bytes`:
  // payload bytes per write; `stats` counts the payloads sent (CopyReason::Ipc). Received
  // payloads count in the receiving pool's CopyStats. `counters` (optional, must outlive the
  // channel) counts the bytes and frames the channel writes and reads and the time it spends
  // building and checking frame and chunk headers and checksums (E5, TransportMetrics).
  Channel(std::unique_ptr<platform::Transport> transport, std::size_t chunk_bytes, CopyStats* stats,
          TransportCounters* counters = nullptr) noexcept;
  Channel(const Channel&) = delete;
  Channel& operator=(const Channel&) = delete;
  Channel(Channel&&) = delete;
  Channel& operator=(Channel&&) = delete;
  ~Channel();

  // Payloads may travel through shared memory from now on (after the handshake negotiated
  // it, before the reader starts).
  void share(std::shared_ptr<SharedPayloads> link);
  bool shared() const noexcept { return shared_ != nullptr; }
  // The peer went away without a Shutdown (SharedPayloads::peer_lost()).
  void peer_lost(std::int64_t timeout_ns) noexcept;

  // Writes `message` as one frame. Unavailable once the stream failed or was shut down.
  Status send(const Outgoing& message);
  // As send(), but returns false at once (sending nothing) while another frame is being
  // written: for heartbeats, which must not wait behind a large frame to a stalled peer.
  bool try_send(const Outgoing& message, Status& status);
  // Reads the next frame (one reader thread at a time). Payloads are copied into buffers of
  // `pool`. Unavailable at the end of the stream; DataLoss for a frame that breaks the
  // protocol or `limits` (the connection is unusable afterwards).
  Result<Incoming> receive(const FrameLimits& limits, const BufferPool& pool);
  // Wakes a blocked reader and writers; later calls fail.
  void shutdown() noexcept;
  void set_chunk_bytes(std::size_t bytes) noexcept;
  // Inline payloads travel as checksummed chunks from now on, in both directions (the
  // handshake settled on version kChunkChecksumVersion or later). Called once per connection,
  // after the HelloReply and before the first frame with a payload is sent or received.
  void set_chunk_checksums(bool on) noexcept { checksums_.store(on); }
  bool chunk_checksums() const noexcept { return checksums_.load(); }
  platform::TransportKind transport_kind() const noexcept { return transport_->kind(); }
  TransportCounters* counters() const noexcept { return counters_; }
  // Monotonic time a frame write started and has not finished; 0 while no write is under
  // way. A peer that stops reading leaves it set.
  std::int64_t writing_since() const noexcept { return writing_since_.load(); }

 private:
  // transport_->write_all() / read_exact() that count the bytes in counters_.
  Status put(const void* data, std::size_t size);
  Status get(void* data, std::size_t size);
  Status write_locked(const Outgoing& message);
  // `places`: the location of each payload, or empty when all are inline.
  Status write_frame(const Outgoing& message, const std::vector<PayloadLocation>& places);
  // The bytes of an inline payload, in chunks (with chunk headers when checksums are on).
  Status write_payload(const BufferView& view);
  // The next frame, whatever its type.
  Result<Incoming> receive_frame(const FrameLimits& limits, const BufferPool& pool);
  // The payloads of a frame whose head was read, into buffers of `pool` (or resolved
  // through the shared memory link, per `places`).
  Status read_payloads(Incoming& message, const std::vector<std::uint64_t>& lengths,
                       const std::vector<PayloadLocation>& places, const BufferPool& pool);
  // The bytes of an inline payload, into a buffer of `pool`.
  Result<BufferHandle> read_payload(std::size_t size, const BufferPool& pool);
  // The same with chunk headers: sequence number, chunk index and CRC32C checked per chunk.
  Result<BufferHandle> read_checked_payload(std::size_t size, const BufferPool& pool);

  std::unique_ptr<platform::Transport> transport_;
  std::mutex send_mutex_;
  std::size_t chunk_bytes_;
  CopyStats* stats_;
  TransportCounters* counters_;
  std::atomic<std::int64_t> writing_since_{0};
  std::shared_ptr<SharedPayloads> shared_;
  std::atomic<bool> checksums_{false};
  // The sequence number of the next inline payload written (under send_mutex_) and read (by
  // the reader thread). Counted only while checksums are on.
  std::uint64_t write_sequence_ = 0;
  std::uint64_t read_sequence_ = 0;
};

// ---- Field codecs (all decoders return false on malformed input) ----

void put_bool(detail::ByteWriter& out, bool value);
bool get_bool(detail::ByteReader& in, bool& value);
void put_status(detail::ByteWriter& out, const Status& status);
bool get_status(detail::ByteReader& in, Status& status);
void put_strings(detail::ByteWriter& out, const std::vector<std::string>& items);
bool get_strings(detail::ByteReader& in, std::vector<std::string>& items);
void put_u32s(detail::ByteWriter& out, const std::vector<std::uint32_t>& items);
bool get_u32s(detail::ByteReader& in, std::vector<std::uint32_t>& items);

void put_value(detail::ByteWriter& out, const ParamValue& value);
bool get_value(detail::ByteReader& in, ParamValue& value);
void put_params(detail::ByteWriter& out, const ParamSet& params);
bool get_params(detail::ByteReader& in, ParamSet& params);
void put_metadata(detail::ByteWriter& out, const Metadata& metadata);
bool get_metadata(detail::ByteReader& in, Metadata& metadata);

// The descriptor fields the plugin C ABI can express (see src/plugin/descriptor.cpp);
// `has_validator` tells whether the type has a parameter validator. The receiver must
// validate the result (validate_descriptor()). The determinism declaration is not among
// them: it travels at the end of HelloReply from kDeterminismFieldsVersion, where a peer of a
// newer version is still refused with its version named.
void put_descriptor(detail::ByteWriter& out, const NodeDescriptor& descriptor, bool has_validator);
bool get_descriptor(detail::ByteReader& in, NodeDescriptor& descriptor, bool& has_validator);

// The determinism and default tolerance of a descriptor (NodeDescriptor::determinism).
void put_determinism(detail::ByteWriter& out, const NodeDescriptor& descriptor);
bool get_determinism(detail::ByteReader& in, NodeDescriptor& descriptor);

void put_match(detail::ByteWriter& out, const MatchInfo& match);
// `group_id` keeps the bytes MatchInfo::group_id views.
bool get_match(detail::ByteReader& in, MatchInfo& match, std::string& group_id);

void put_update(detail::ByteWriter& out, const ConfigUpdate& update);
bool get_update(detail::ByteReader& in, ConfigUpdate& update);

void put_records(detail::ByteWriter& out, const StateRecords& records);
bool get_records(detail::ByteReader& in, StateRecords& records);

void put_cpu_metrics(detail::ByteWriter& out, const CpuMetrics& cpu);
bool get_cpu_metrics(detail::ByteReader& in, CpuMetrics& cpu);
void put_domain(detail::ByteWriter& out, const ExecutionDomainOptions& domain);
bool get_domain(detail::ByteReader& in, ExecutionDomainOptions& domain);

// A codec as a handshake names it.
struct CodecOffer {
  std::string name;
  std::uint32_t version = 0;
};

// What a connection negotiated about codecs (version 8), for put_packet() and get_packet().
// Set once after the handshake; read-only afterwards.
struct PacketCoding {
  // The connection speaks version 8 or later: every payload carries a codec byte.
  bool fields = false;
  // The shared codecs, in HelloReply order: codec byte n is codecs[n - 1].
  std::vector<std::shared_ptr<const Codec>> codecs;
  // Data types whose payloads this end encodes: schema ID -> codec byte.
  std::map<std::uint32_t, std::uint8_t> bindings;
  // Payloads are encoded (no shared memory), up to this many bytes (the message limit).
  bool encode = false;
  std::uint64_t max_payload = 0;
  // Where encoded payloads are put to be sent.
  BufferPool encode_pool;
  // Decoded payloads are at most this long (the receiver's message limit).
  std::uint64_t max_decoded = 0;

  // "fe.lz/1", ... of the shared codecs.
  std::vector<std::string> names() const;
};

// The coding of a connection of protocol `version`: of `offered`, the codecs `shared` names (by
// name and version; each must be offered, at most once: InvalidArgument otherwise naming it),
// and `bindings` to them. `encode_pool` is created when a binding can encode.
Result<PacketCoding> negotiate_coding(std::uint32_t version,
                                      const std::vector<std::shared_ptr<const Codec>>& offered,
                                      const std::vector<CodecOffer>& shared,
                                      const std::vector<CodecBinding>& bindings, bool encode,
                                      std::uint64_t max_message_bytes,
                                      const std::string& pool_name);

// A packet: header, metadata and payload descriptions; the payload bytes travel as payloads
// of `message`, encoded per `coding` (none when null: a connection before version 8).
void put_packet(Outgoing& message, const Packet& packet, const PacketCoding* coding = nullptr);
// The packet's payloads are views of `message.payloads`, or of buffers of `pool` the coded ones
// were decoded into (per `coding`; null: before version 8). False for a malformed packet
// (unknown payload index or codec, a length or layout that does not fit the payload, a coded
// payload that does not decode to its length, or `pool` without a free buffer for it).
bool get_packet(detail::ByteReader& in, const Incoming& message, PacketRef& packet,
                const PacketCoding* coding = nullptr, const BufferPool* pool = nullptr);

// ---- Handshake ----

// Hello: what the engine asks of the host.
struct Hello {
  std::uint32_t min_version = kOldestProtocolVersion;
  std::uint32_t max_version = kProtocolVersion;
  std::string library;
  // PluginLoaderOptions (flowengine/plugin_loader.h).
  bool allow_dynamic_loading = true;
  bool has_allowlist = false;
  std::vector<std::string> allowlist;
  bool require_matching_build_mode = true;
  // Limits of every later frame (head and payload bytes), payload bytes per write, and
  // unacknowledged Emit cost (frame_cost()) per call.
  std::uint64_t max_message_bytes = 0;
  std::uint64_t chunk_bytes = 0;
  std::uint64_t emit_window = 0;
  // The host exits when it hears nothing from the engine for heartbeat_timeout_ns.
  std::int64_t heartbeat_interval_ns = 0;
  std::int64_t heartbeat_timeout_ns = 0;
  std::uint64_t max_memory_bytes = 0;
  std::uint64_t max_cpu_time_ns = 0;
  // The host's worker threads and their CPU placement (FR-CPU-009).
  ExecutionDomainOptions domain;
  // Version 2 (sent when max_version >= 2): the transport the engine connected over and its
  // capability bits (kTransport*). Unknown and 0 from a version 1 engine.
  platform::TransportKind transport = platform::TransportKind::Unknown;
  std::uint32_t transport_capabilities = 0;
  // Version 3 (sent when max_version >= 3): the role of this connection and, for a Data
  // connection, the session token the host's HelloReply on the Control connection gave. A
  // Data connection's Hello carries nothing else the host reads. Control and 0 from an older
  // engine.
  ChannelRole channel = ChannelRole::Control;
  std::uint64_t session = 0;
  // Version 4 (sent when max_version >= 4): further limits of the host process
  // (platform::ProcessLimits; 0 = none). 0 from an older engine.
  std::uint64_t max_open_files = 0;
  std::uint64_t max_file_bytes = 0;
  std::uint64_t max_processes = 0;
  std::uint64_t max_cpu_millicores = 0;
  // Version 5 (sent when max_version >= 5): the sandbox of the host (fe::SandboxOptions;
  // level and network as their enum values) and whether it may run with a sandbox the
  // platform cannot fully enforce (SandboxFailurePolicy::Degrade). None from an older engine.
  std::uint8_t sandbox_level = 0;
  std::uint8_t sandbox_network = 0;
  std::string sandbox_scratch_dir;
  std::vector<std::string> sandbox_read_paths;
  bool sandbox_degrade = false;
  // Version 8 (sent when max_version >= 8, on the Control connection): the codecs the engine
  // offers and the data types bound to them. None from an older engine.
  std::vector<CodecOffer> codecs;
  std::vector<CodecBinding> codec_bindings;
};

void put_codec_offers(detail::ByteWriter& out, const std::vector<CodecOffer>& offers);
// False for more than kMaxCodecs.
bool get_codec_offers(detail::ByteReader& in, std::vector<CodecOffer>& offers);

void put_hello(detail::ByteWriter& out, const Hello& hello);
bool get_hello(detail::ByteReader& in, Hello& hello);

// One node type the host serves.
struct RemoteType {
  NodeDescriptor descriptor;
  bool has_validator = false;
};

// HelloReply: the host's answer. `status` not OK: the host refuses (nothing else is set).
struct HelloReply {
  Status status;
  std::uint32_t version = 0;
  std::int64_t pid = 0;
  // Negotiated capabilities (FR-PLUGIN-002): "cancel", "checkpoint", "operations",
  // "config-update", "freeze".
  std::vector<std::string> capabilities;
  // PluginInfo of the loaded library.
  std::string name;
  std::string version_text;
  std::string vendor;
  std::string path;
  std::string sha256;
  std::uint32_t abi_version = 0;
  std::vector<RemoteType> types;
  std::vector<std::string> limits_applied;
  std::vector<std::string> limits_unsupported;
  CpuMetrics cpu;
  // Version 2 (sent when version >= 2): the transport as the host sees it, the host's
  // capability bits (kTransport*) and the largest message (head or payload bytes) it
  // accepts. Unknown, 0 and 0 from a version 1 host.
  platform::TransportKind transport = platform::TransportKind::Unknown;
  std::uint32_t transport_capabilities = 0;
  std::uint64_t max_message_bytes = 0;
  // Version 3 (sent when version >= 3): the session token a remote host gives a Control
  // connection (its Data connection presents it), echoed on the Data connection; 0 from a
  // plugin host, which has no second connection, and from an older host.
  std::uint64_t session = 0;
  // Version 5 (sent when version >= 5): the sandbox level in force (fe::SandboxLevel), the
  // sandbox measures in effect and those that could not be applied, with the reason.
  std::uint8_t sandbox_level = 0;
  std::vector<std::string> sandbox_applied;
  std::vector<std::string> sandbox_unsupported;
  // Version 8 (sent when version >= 8): the offered codecs the host has too, in the order
  // offered. None from an older host.
  std::vector<CodecOffer> codecs;
  // Not on the wire: the library's code signature as the engine checked it before it started
  // the host (D14; Unchecked unless the loader options require one, and for remote hosts).
  PluginSignature signature;
};

void put_hello_reply(detail::ByteWriter& out, const HelloReply& reply);
bool get_hello_reply(detail::ByteReader& in, HelloReply& reply);

}  // namespace fe::process_plugin
