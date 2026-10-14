// White-box access to a ControlPlane's internals for tests (declared a friend of
// ControlPlane). Includes only the public API, so a test needs no internal layout.
#pragma once

#include <cstdint>

#include "flowengine/control/control.h"
#include "flowengine/status.h"

namespace fe::control::detail {

struct ControlPlaneTestAccess {
  // Marks deployment `id` deleted as deployments.delete does, but leaves it in the table:
  // what a call that found the deployment just before a concurrent delete then sees.
  // NotFound for an unknown deployment.
  static Status mark_removed(ControlPlane& plane, std::uint64_t id);
};

}  // namespace fe::control::detail
