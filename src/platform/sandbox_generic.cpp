// Builds without FE_WITH_SANDBOX, and platforms without sandbox code: nothing is applied and
// a requested level is reported unsupported.
#include <string>

#include "platform/sandbox.h"

namespace fe::platform {

SandboxReport apply_sandbox_to_self(const SandboxPolicy& policy) {
  SandboxReport report;
  if (policy.level == SandboxLevel::None) {
    report.enforced = true;
    return report;
  }
#ifdef FE_WITH_SANDBOX
  report.unsupported.emplace_back("OS sandbox: this platform has no sandbox support");
#else
  report.unsupported.emplace_back("OS sandbox: built without FE_WITH_SANDBOX");
#endif
  return report;
}

}  // namespace fe::platform
