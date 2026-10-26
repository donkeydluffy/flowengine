// Transport metrics of nodes that run out of process (E5, FR-OBS-006): the round-trip time,
// measured bandwidth and serialization cost of the connections to a plugin host process or a
// remote host. Reported in ProcessPluginInfo::transport, RemotePeerInfo::transport,
// NodeMetrics::transport and the Control API (`deployments.metrics`, docs/control-api.md).
//
// All figures are the engine's view of one plugin or peer, summed over every node instance it
// serves (two nodes of one plugin report the same figures) and over its whole lifetime, except
// where noted: byte, frame and time counters keep counting across host restarts and remote
// reconnections; the round-trip window and the bandwidth window start over with each new
// connection.
#pragma once

#include <cstdint>

namespace fe {

// Round-trip time of heartbeats on one connection: the time from the engine writing a Ping to
// reading the host's Pong (protocol.h: the Pong echoes the Ping's call field, which carries the
// sequence number). Both ends answer on their reader threads, so the figure includes the
// host's reader and, under load, the frames queued ahead of the Pong on that connection (it
// is the latency a small control message sees, not the propagation delay). A heartbeat is
// skipped while a large frame is being written, so samples are sparse during heavy transfers.
// A peer that does not echo the call field of a Ping (none of the hosts of this repository
// version or older) leaves the round-trip time unknown.
struct RttMetrics {
  // False until the first Pong answered a Ping of the current connection; the other figures
  // are 0 then.
  bool known = false;
  // Round trips measured on the current connection.
  std::uint64_t samples = 0;
  // The latest round trip, and the minimum, mean and maximum of the latest 16, nanoseconds.
  std::int64_t last_ns = 0;
  std::int64_t min_ns = 0;
  std::int64_t avg_ns = 0;
  std::int64_t max_ns = 0;
};

// One connection of a session: a process plugin has one (control), a remote node two (control
// and data, docs/remote-nodes.md).
struct TransportChannelMetrics {
  RttMetrics rtt;
  // Bytes and frames the engine wrote to and read from the connection since the plugin or
  // peer was loaded: frame headers, heads, payload bytes and (protocol version 6) chunk
  // headers; the handshake included. Payloads that travel through shared memory (C13) are
  // not on the connection and not counted.
  std::uint64_t bytes_sent = 0;
  std::uint64_t bytes_received = 0;
  std::uint64_t frames_sent = 0;
  std::uint64_t frames_received = 0;
  // Measured bandwidth, bytes per second, over the latest `bandwidth_window_ns` of the
  // current connection (at most 5 s, sampled by the heartbeat thread about every 100 ms or
  // every heartbeat interval if longer). 0 while no window has been measured yet
  // (bandwidth_window_ns == 0).
  double send_bytes_per_s = 0;
  double receive_bytes_per_s = 0;
  std::int64_t bandwidth_window_ns = 0;
  // Time the engine spent turning messages into bytes and back, cumulative, nanoseconds:
  //   serialize_ns    frame headers, chunk headers with their CRC32C, and the packets
  //                   (header, metadata, payload descriptions) written into requests;
  //   deserialize_ns  frame header checks, chunk header checks with the CRC32C verification,
  //                   and the packets decoded from the host's Emits.
  // Not counted: copying payload bytes (CopyStats, CopyReason::Ipc), waiting for the socket,
  // and the fields of lifecycle messages (configuration, state records, handshake). Divide by
  // `frames_sent` / `frames_received` for a per-frame mean.
  std::uint64_t serialize_ns = 0;
  std::uint64_t deserialize_ns = 0;
};

struct TransportMetrics {
  // The connection that carries the control messages (and, for a process plugin, everything).
  TransportChannelMetrics control;
  // Remote nodes: the connection that carries the activations. Not set for a process plugin.
  bool has_data = false;
  TransportChannelMetrics data;
};

// Implemented by node adapters that run their node out of process (the proxy nodes of process
// plugins and remote nodes); the engine reports the figures in NodeMetrics::transport.
// transport_metrics() may be called from any thread at any time.
class TransportReporter {
 public:
  TransportReporter() = default;
  TransportReporter(const TransportReporter&) = delete;
  TransportReporter& operator=(const TransportReporter&) = delete;
  TransportReporter(TransportReporter&&) = delete;
  TransportReporter& operator=(TransportReporter&&) = delete;
  virtual ~TransportReporter() = default;

  virtual TransportMetrics transport_metrics() const = 0;
};

}  // namespace fe
