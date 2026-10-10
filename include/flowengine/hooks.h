// Engine-level injection points shared by core subsystems.
#pragma once

#include "flowengine/allocator.h"
#include "flowengine/copy_stats.h"
#include "flowengine/log.h"

namespace fe {

class PacketTap;  // flowengine/packet_tap.h

// Services a subsystem uses instead of process globals. A null member selects the
// process-wide default (default_allocator(), default_log_sink(), global_copy_stats()).
// The pointed-to objects are not owned and must outlive every object configured with them,
// including all buffers handed out by a pool.
struct RuntimeHooks {
  Allocator* allocator = nullptr;
  LogSink* log_sink = nullptr;
  CopyStats* copy_stats = nullptr;
  // Observes the packets graph instances push into their edges (flowengine/packet_tap.h,
  // e.g. a recording); null = none. Unlike the members above it has no default.
  PacketTap* packet_tap = nullptr;

  Allocator& allocator_or_default() const noexcept {
    return allocator != nullptr ? *allocator : default_allocator();
  }
  LogSink& log_sink_or_default() const noexcept {
    return log_sink != nullptr ? *log_sink : default_log_sink();
  }
  CopyStats& copy_stats_or_default() const noexcept {
    return copy_stats != nullptr ? *copy_stats : global_copy_stats();
  }
};

}  // namespace fe
