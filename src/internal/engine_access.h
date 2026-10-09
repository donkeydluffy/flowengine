// Engine internals for the optional modules (fe_recording): they link fe_core and include
// src/ privately, as fe_text does.
#pragma once

#include <memory>

#include "flowengine/engine.h"

namespace fe::detail {

class EventBus;

struct EngineAccess {
  // The engine's event stream, for modules that publish their own events (never null; it
  // outlives the engine while a holder keeps it, discarding events once the engine is gone).
  static std::shared_ptr<EventBus> events(const Engine& engine);
};

}  // namespace fe::detail
