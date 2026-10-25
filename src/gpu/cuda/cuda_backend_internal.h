// Internal entry point of the CUDA device backend, for tests: the loader's failure paths run
// on every machine the option builds on, with or without the CUDA driver.
#pragma once

#include <memory>
#include <string>

#include "flowengine/device_backend.h"
#include "flowengine/status.h"

namespace fe::detail {

// cuda_device_backend(), with the driver API loaded from system library `library` instead of
// the platform's CUDA driver. The library is loaded on every call (cuda_device_backend() loads
// the driver once), and closed again when it is not a usable CUDA driver.
Result<std::shared_ptr<DeviceBackend>> cuda_device_backend_from(const std::string& library,
                                                                int device);

}  // namespace fe::detail
