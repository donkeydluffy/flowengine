#include "flowengine/node.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/identifiers.h"
#include "internal/input_group_config.h"

namespace fe {
namespace {

Status validate_ports(const NodeDescriptor& descriptor, const std::vector<PortDescriptor>& ports,
                      std::string_view direction) {
  const std::string where = "node type '" + descriptor.type_id + "': " + std::string(direction);
  for (std::size_t i = 0; i < ports.size(); ++i) {
    const PortDescriptor& port = ports[i];
    if (!detail::is_identifier(port.id)) {
      return invalid_argument_error(where + " port #" + std::to_string(i) + " has invalid id '" +
                                    port.id + "'");
    }
    if (port.data_type.empty()) {
      return invalid_argument_error(where + " port '" + port.id + "' has an empty data type");
    }
    for (std::size_t j = 0; j < i; ++j) {
      if (ports[j].id == port.id) {
        return invalid_argument_error(where + " port id '" + port.id + "' is not unique");
      }
    }
  }
  return {};
}

}  // namespace

std::string SemVer::to_string() const {
  return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

PortDescriptor PortDescriptor::of(std::string id, std::string data_type) {
  PortDescriptor port;
  port.id = std::move(id);
  port.data_type = std::move(data_type);
  return port;
}

std::string_view concurrency_model_name(ConcurrencyModel model) noexcept {
  switch (model) {
    case ConcurrencyModel::Reentrant:
      return "Reentrant";
    case ConcurrencyModel::InstanceSerial:
      return "InstanceSerial";
    case ConcurrencyModel::KeySerial:
      return "KeySerial";
    case ConcurrencyModel::MaxConcurrency:
      return "MaxConcurrency";
    case ConcurrencyModel::DedicatedThread:
      return "DedicatedThread";
    case ConcurrencyModel::ExternalAsync:
      return "ExternalAsync";
    case ConcurrencyModel::GpuQueueBound:
      return "GpuQueueBound";
  }
  return "Unknown";
}

std::string_view source_recovery_name(SourceRecovery recovery) noexcept {
  switch (recovery) {
    case SourceRecovery::NotRecoverable:
      return "NotRecoverable";
    case SourceRecovery::Offset:
      return "Offset";
    case SourceRecovery::FrameRange:
      return "FrameRange";
  }
  return "Unknown";
}

std::string_view stop_mode_name(StopMode mode) noexcept {
  switch (mode) {
    case StopMode::Graceful:
      return "Graceful";
    case StopMode::Immediate:
      return "Immediate";
    case StopMode::Abort:
      return "Abort";
  }
  return "Unknown";
}

std::size_t NodeDescriptor::input_index(std::string_view id) const noexcept {
  for (std::size_t i = 0; i < inputs.size(); ++i) {
    if (inputs[i].id == id) {
      return i;
    }
  }
  return kNoPort;
}

std::size_t NodeDescriptor::output_index(std::string_view id) const noexcept {
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    if (outputs[i].id == id) {
      return i;
    }
  }
  return kNoPort;
}

Status validate_descriptor(const NodeDescriptor& descriptor) {
  if (!detail::is_type_identifier(descriptor.type_id)) {
    return invalid_argument_error("invalid node type id '" + descriptor.type_id + "'");
  }
  FE_RETURN_IF_ERROR(validate_ports(descriptor, descriptor.inputs, "input"));
  FE_RETURN_IF_ERROR(validate_ports(descriptor, descriptor.outputs, "output"));
  for (const PortDescriptor& port : descriptor.outputs) {
    if (port.fan_in != FanIn::Single) {
      return invalid_argument_error("node type '" + descriptor.type_id + "': output port '" +
                                    port.id + "' declares fan-in, which applies to inputs only");
    }
  }
  const ConcurrencyModel model = descriptor.concurrency.model;
  if ((model == ConcurrencyModel::MaxConcurrency || model == ConcurrencyModel::ExternalAsync) &&
      descriptor.concurrency.limit == 0) {
    return invalid_argument_error("node type '" + descriptor.type_id +
                                  "': " + std::string(concurrency_model_name(model)) +
                                  " needs a limit >= 1");
  }
  return detail::validate_input_group_declarations(descriptor);
}

void LifecycleContext::log(LogLevel level, std::string_view message) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = instance_id_;
  record.message = message;
  hooks_->log_sink_or_default().write(record);
}

}  // namespace fe
