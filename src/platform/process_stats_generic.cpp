// Other platforms: no process accounting API is used; every metric is reported unsupported.
#include "platform/process_stats.h"

namespace fe::platform {

ProcessStats sample_process_stats() {
  return {};
}

const char* handle_kind() noexcept {
  return "unsupported";
}

}  // namespace fe::platform
