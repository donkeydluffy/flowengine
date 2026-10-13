// Engine internals for the optional modules (fe_recording): they link fe_core and include
// src/ privately, as fe_text does.
#pragma once

#include <memory>
#include <string>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/hooks.h"
#include "flowengine/status.h"

namespace fe::detail {

class EventBus;
class InstanceCore;

struct EngineAccess {
  // The engine's event stream, for modules that publish their own events (never null; it
  // outlives the engine while a holder keeps it, discarding events once the engine is gone).
  static std::shared_ptr<EventBus> events(const Engine& engine);
  // The core of a graph instance (internal/instance.h), e.g. to attach a tap at run time.
  static std::shared_ptr<InstanceCore> instance(const GraphInstance& instance);
};

// A pool for payloads restored from files (spilled packets, recordings): size classes up
// to 256 MiB per payload, blocks allocated lazily.
Result<BufferPool> restore_pool(std::string name, const RuntimeHooks& hooks);

}  // namespace fe::detail
