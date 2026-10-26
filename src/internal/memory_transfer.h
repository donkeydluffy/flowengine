// The built-in fe.transfer node (flowengine/memory_transfer.h), for GraphBuilder and the
// instance metrics.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::detail {

// The domain named `name` (memory_domain_name()); InvalidArgument otherwise.
Result<MemoryDomain> memory_domain_from_name(std::string_view name);

// The descriptor of a transfer node whose input is like `in` and output like `out`: their
// data types, schemas, traffic classes and memory domains (the parameter `from` is
// in.memory_domain, `to` is out.memory_domain).
NodeDescriptor transfer_descriptor(const PortDescriptor& in, const PortDescriptor& out);

// The descriptor of an explicit transfer node, from the graph's values of its `from` and
// `to` parameters (any data type, Data traffic). InvalidArgument when they are missing,
// equal or not domain names.
Result<NodeDescriptor> transfer_descriptor(const ParamSet& graph_values);

// Instances of the transfer node applying `converter`.
NodeFactory transfer_factory(std::shared_ptr<const MemoryDomainConverter> converter);

// The registered converter for the pair; NotFound naming the domains otherwise.
Result<std::shared_ptr<const MemoryDomainConverter>> find_converter(MemoryDomain from,
                                                                    MemoryDomain to);

struct TransferCounts {
  std::uint64_t conversions = 0;
  std::uint64_t bytes = 0;
};

// The conversions of `node` when it is a transfer node instance, else zeros.
TransferCounts transfer_counts(const Node* node) noexcept;

// Whether a transfer node instance has a free converted buffer for every payload buffer of
// `packet` (true for other nodes); ResourceExhausted when one packet needs more than its
// max_blocks. The scheduler asks before dispatching the node and holds the packet back
// otherwise (no activation of the node may be running).
Result<bool> transfer_has_room(Node* node, const Packet& packet);

// "pool '<name>' (max_blocks N)" of a transfer node instance, for errors; empty otherwise.
std::string transfer_pool_text(const Node* node);

}  // namespace fe::detail
