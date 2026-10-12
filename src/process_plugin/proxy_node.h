// The node adapter of a node type served by another process (a process plugin's host or a
// remote host): an ordinary fe::Node whose calls go to the host over the protocol of
// process_plugin/protocol.h. Shared by process plugins and remote nodes (one call, credit and
// cancellation semantics for both, plan-milestone-c key decision 1).
#pragma once

#include <memory>

#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "process_plugin/session.h"

namespace fe::process_plugin {

// Registers every node type of `plugin` (its first handshake) into `registry` with `origin`,
// all or none.
Status register_types(NodeRegistry& registry, const std::shared_ptr<Plugin>& plugin,
                      const NodeOrigin& origin);
void unregister_types(NodeRegistry& registry, const Plugin& plugin);

}  // namespace fe::process_plugin
