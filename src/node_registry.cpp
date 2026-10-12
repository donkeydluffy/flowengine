#include "flowengine/node_registry.h"

#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/immortal.h"

namespace fe {

NodeRegistry& NodeRegistry::global() noexcept {
  // Never destroyed: static registrations and late lookups stay valid during shutdown.
  static detail::Immortal<NodeRegistry> instance;
  return instance.get();
}

std::string_view node_hosting_name(NodeHosting hosting) noexcept {
  switch (hosting) {
    case NodeHosting::InProcess:
      return "in-process";
    case NodeHosting::Plugin:
      return "plugin";
    case NodeHosting::ProcessHost:
      return "process";
    case NodeHosting::RemoteHost:
      return "remote";
  }
  return "unknown";
}

Status NodeRegistry::register_node(NodeDescriptor descriptor, NodeFactory factory) {
  return register_node(std::move(descriptor), std::move(factory), NodeOrigin{});
}

Status NodeRegistry::register_node(NodeDescriptor descriptor, NodeFactory factory,
                                   NodeOrigin origin) {
  FE_RETURN_IF_ERROR(validate_descriptor(descriptor));
  if (!factory) {
    return invalid_argument_error("node type '" + descriptor.type_id + "' has an empty factory");
  }
  const std::scoped_lock lock(mutex_);
  if (entries_.find(descriptor.type_id) != entries_.end()) {
    return {StatusCode::AlreadyExists,
            "node type '" + descriptor.type_id + "' is already registered"};
  }
  std::string key = descriptor.type_id;
  entries_.emplace(std::move(key),
                   Entry{std::move(descriptor), std::move(factory), std::move(origin)});
  return {};
}

Status NodeRegistry::unregister_node(std::string_view type_id) {
  // The entry is destroyed outside the lock: its factory may release the last reference to
  // a plugin library.
  Entry removed;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = entries_.find(type_id);
    if (it == entries_.end()) {
      return not_found_error("node type '" + std::string(type_id) + "' is not registered");
    }
    removed = std::move(it->second);
    entries_.erase(it);
  }
  return {};
}

bool NodeRegistry::contains(std::string_view type_id) const {
  const std::scoped_lock lock(mutex_);
  return entries_.find(type_id) != entries_.end();
}

Result<NodeDescriptor> NodeRegistry::descriptor(std::string_view type_id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(type_id);
  if (it == entries_.end()) {
    return not_found_error("node type '" + std::string(type_id) + "' is not registered");
  }
  return it->second.descriptor;
}

Result<NodeFactory> NodeRegistry::factory(std::string_view type_id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(type_id);
  if (it == entries_.end()) {
    return not_found_error("node type '" + std::string(type_id) + "' is not registered");
  }
  return it->second.factory;
}

Result<NodeOrigin> NodeRegistry::origin(std::string_view type_id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(type_id);
  if (it == entries_.end()) {
    return not_found_error("node type '" + std::string(type_id) + "' is not registered");
  }
  return it->second.origin;
}

std::vector<std::string> NodeRegistry::type_ids() const {
  const std::scoped_lock lock(mutex_);
  std::vector<std::string> ids;
  ids.reserve(entries_.size());
  for (const auto& entry : entries_) {
    ids.push_back(entry.first);
  }
  return ids;
}

Status NodeRegistry::static_registration_status() const {
  const std::scoped_lock lock(mutex_);
  return static_status_;
}

void NodeRegistry::register_static(NodeDescriptor descriptor, NodeFactory factory) {
  const Status status = register_node(std::move(descriptor), std::move(factory));
  if (status.ok()) {
    return;
  }
  LogRecord record;
  record.level = LogLevel::Error;
  record.component = "node_registry";
  record.message = status.message();
  record.code = status.code();
  default_log_sink().write(record);
  const std::scoped_lock lock(mutex_);
  if (static_status_.ok()) {
    static_status_ = status;
  }
}

}  // namespace fe
