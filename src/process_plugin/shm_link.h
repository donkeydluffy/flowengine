// Zero-copy payloads between an engine and a plugin host through shared memory (C13,
// FE_WITH_SHM_IPC, FR-IPC-004; built only with the option). The engine is the owner: the
// payloads of its MemoryDomain::SharedMemory pools (internal/shared_memory.h) travel as
// locations in their segments. The host is the borrower: it maps the segments read-only and
// wraps the bytes as buffers of its receive pool, without a copy. Everything else is copied
// as before (FR-IPC-002), which is also the fallback whenever a step below fails.
//
// Negotiation: the engine sets kTransportSharedMemory in its Hello when it can share (built
// with the option, a local transport, not turned off with FLOWENGINE_SHM_IPC=0); a host that
// can as well sets it in its HelloReply. Both then share; an older or other peer neither sets
// nor reads the bit, and payloads are copied.
//
// Per segment and connection: the first payload in a segment the host has not attached is
// copied, preceded by ShmAttach (segment u32, name text, size u64). The host maps the segment
// and answers ShmAttached (segment u32, ok u8); a refusal (it cannot map it) keeps that
// segment's payloads copied on this connection. Once attached, payloads travel as
// PayloadPlace::SenderSegment locations. When the segment's pool ends, the engine's next frame
// on the connection (a heartbeat at the latest) is preceded by ShmDetach (segment u32), and the
// host unmaps the segment.
//
// Leases: for every location it sends, the engine holds a reference to the buffer (a pin) until
// the host gives it back with ShmRelease (count u32, then segment u32 and block u64 per
// reference), which the host sends when the last local reference to the wrapped buffer goes.
// So the buffer cannot be recycled, or taken over by a WritableLease, while the host may read
// it. When the connection ends (the host exits or crashes, or the engine gives up on it and
// kills it) the engine drops every pin of it at once: a host being killed may then still read
// recycled bytes for a moment, but whatever it sends is discarded. The host never writes the
// segments: they are mapped read-only, and a wrapped buffer is never handed out as an exclusive
// lease (copy-on-write copies it).
//
// A payload the host sends that lies in a segment it attached (a plugin forwarding its input)
// goes back as a PayloadPlace::ReceiverSegment location: the engine finds the pinned buffer
// and uses it without a copy.
//
// Cleanup: when the engine's connection ends without a Shutdown, the host reaps the engine's
// segments once the engine process has ended (platform::reap_owner_of()); every process that
// creates segments reaps those of crashed owners first (platform/shm.h).
#pragma once

#include <cstdint>
#include <memory>

#include "platform/transport.h"
#include "process_plugin/protocol.h"

namespace fe::process_plugin {

// Whether this process may offer shared memory on `transport`: a local transport, and the
// FLOWENGINE_SHM_IPC environment variable is not "0", "off" or "false".
bool shared_memory_offered(platform::TransportKind transport) noexcept;

// The engine's link (owner) and the plugin host's (borrower).
std::shared_ptr<SharedPayloads> make_owner_link();
std::shared_ptr<SharedPayloads> make_borrower_link();

// Process-wide counters (FR-DATA-023), for tests and the benchmark.
struct SharedPayloadCounters {
  // Owner: payloads sent as locations and their bytes; payloads that came back by reference.
  std::uint64_t shared_sent = 0;
  std::uint64_t shared_sent_bytes = 0;
  std::uint64_t returned = 0;
  // Owner: references given back, pins dropped because their connection ended, and segments
  // withdrawn (ShmDetach) because their pool ended.
  std::uint64_t released = 0;
  std::uint64_t reclaimed = 0;
  std::uint64_t withdrawn = 0;
  // Borrower: segments attached and refused, buffers wrapped, segments unmapped because the
  // engine's pool ended.
  std::uint64_t attached = 0;
  std::uint64_t refused = 0;
  std::uint64_t borrowed = 0;
  std::uint64_t detached = 0;
};

SharedPayloadCounters shared_payload_counters() noexcept;

}  // namespace fe::process_plugin
