// Context the engine attaches to log records (FR-OBS-010).
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "flowengine/artifact.h"
#include "flowengine/log.h"
#include "flowengine/packet.h"

namespace fe::detail {

// Where a record comes from; zero / empty / null when unknown. The views and the packet
// must outlive the record built from it.
struct LogContext {
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  std::string_view graph;
  std::string_view node;
  std::uint64_t config_epoch = 0;
  const Packet* packet = nullptr;

  void apply(LogRecord& record) const noexcept {
    record.run_id = run_id;
    record.plan_run_id = plan_run_id;
    record.phase = phase.has_value() ? phase_kind_name(*phase) : std::string_view();
    record.graph = graph;
    record.node = node;
    record.config_epoch = config_epoch;
    if (packet != nullptr) {
      const PacketHeader& header = packet->header();
      record.has_packet = true;
      record.packet_id = header.packet_id;
      record.packet_sequence = header.sequence;
      record.trace_id_high = header.trace.trace_id_high;
      record.trace_id_low = header.trace.trace_id_low;
    }
  }
};

}  // namespace fe::detail
