// Static registration of node types by type ID (Embedded Core profile: local classes).
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/codec.h"
#include "flowengine/node.h"
#include "flowengine/schema_registry.h"
#include "flowengine/status.h"

namespace fe {

// Creates a node instance (lifecycle step Create). Must not consume data.
using NodeFactory = std::function<std::unique_ptr<Node>()>;

// Where the code of a node type runs: the process, network, serialization and trust
// boundaries that validation, the compile report and the graph editor show (FR-GRAPH-004,
// FR-GRAPH-012, FR-PLUGIN-003).
enum class NodeHosting : std::uint8_t {
  // Code of the engine's program (FE_REGISTER_NODE, register_node() without an origin).
  InProcess = 0,
  // A dynamic library plugin in the engine's process: a trust boundary, no copy.
  Plugin = 1,
  // A process plugin: a plugin host process on this machine. Process, serialization (packets
  // are copied through the channel) and trust boundary.
  ProcessHost = 2,
  // A remote host reached over TCP: process, network, serialization and trust boundary.
  RemoteHost = 3,
};

// "in-process", "plugin", "process", "remote".
std::string_view node_hosting_name(NodeHosting hosting) noexcept;

// Who serves a node type, as its loader registered it.
struct NodeOrigin {
  NodeHosting hosting = NodeHosting::InProcess;
  // Plugin and ProcessHost: the plugin library; RemoteHost: the endpoint ("10.0.0.5:7000").
  std::string location;
  // RemoteHost: the endpoint is outside the loopback interface and was declared trusted
  // (RemoteNodeOptions::trusted_network).
  bool trusted_network = false;
  // ProcessHost: limits of the plugin host process (ProcessPluginOptions of the same names;
  // 0 = none), which a deployment's resource budget adds up (text::ResourceBudget).
  std::uint64_t max_memory_bytes = 0;
  std::uint64_t max_cpu_millicores = 0;
  std::uint64_t max_processes = 0;
  // ProcessHost: the OS sandbox the plugin host runs at (D13; ProcessPluginInfo::sandbox),
  // as the compile report shows it: "none", "strict, network none", ...
  std::string sandbox = "none";
  // Plugin and ProcessHost: the library's code signature (D14; PluginSignature::to_string()):
  // "unchecked" unless the loader required one, "signed (<signer>)", ...
  std::string signature = "unchecked";
};

// Registry of node types. Thread-safe. GraphBuilder resolves type IDs against a registry
// and copies the descriptor and factory into the GraphRevision it builds, so later
// registry changes never affect a built revision.
class NodeRegistry {
 public:
  NodeRegistry() = default;
  ~NodeRegistry() = default;
  NodeRegistry(const NodeRegistry&) = delete;
  NodeRegistry& operator=(const NodeRegistry&) = delete;
  NodeRegistry(NodeRegistry&&) = delete;
  NodeRegistry& operator=(NodeRegistry&&) = delete;

  // Process-wide registry used by FE_REGISTER_NODE and by default in GraphBuilder.
  static NodeRegistry& global() noexcept;

  // Fails with InvalidArgument for an invalid descriptor or empty factory and
  // AlreadyExists for a duplicate type ID.
  Status register_node(NodeDescriptor descriptor, NodeFactory factory);
  // As above, for a type served by a plugin or a host (loaders).
  Status register_node(NodeDescriptor descriptor, NodeFactory factory, NodeOrigin origin);

  // Registers a default-constructible Node subclass T that provides
  // `static NodeDescriptor descriptor()`.
  template <typename T>
  Status register_node() {
    return register_node(T::descriptor(), [] { return std::unique_ptr<Node>(new T()); });
  }

  // Removes a node type (e.g. when its plugin is unloaded). Graph revisions built before
  // keep their own copy of the descriptor and factory. NotFound when not registered.
  Status unregister_node(std::string_view type_id);

  bool contains(std::string_view type_id) const;
  // NotFound when the type is not registered.
  Result<NodeDescriptor> descriptor(std::string_view type_id) const;
  Result<NodeFactory> factory(std::string_view type_id) const;
  // Who serves the type (InProcess unless a loader said otherwise).
  Result<NodeOrigin> origin(std::string_view type_id) const;
  // Registered type IDs in lexicographic order.
  std::vector<std::string> type_ids() const;

  // The schemas ports of this registry's types refer to (PortDescriptor::schema_id). Graph
  // builds, document validation and compile reports that use this registry match edges
  // against it (FR-DATA-030); a registry without schemas keeps the exact-version rule.
  SchemaRegistry& schemas() noexcept { return schemas_; }
  const SchemaRegistry& schemas() const noexcept { return schemas_; }
  // The codecs and the data types bound to them (FR-DATA-032): process plugin and remote
  // node loaders that register into this registry offer them to their hosts
  // (flowengine/codec.h).
  CodecRegistry& codecs() noexcept { return codecs_; }
  const CodecRegistry& codecs() const noexcept { return codecs_; }

  // First failure reported by FE_REGISTER_NODE (static initializers cannot return a
  // Status; the failure is also logged to the default log sink). OK if none.
  Status static_registration_status() const;
  // Used by FE_REGISTER_NODE.
  void register_static(NodeDescriptor descriptor, NodeFactory factory);

 private:
  struct Entry {
    NodeDescriptor descriptor;
    NodeFactory factory;
    NodeOrigin origin;
  };

  mutable std::mutex mutex_;
  std::map<std::string, Entry, std::less<>> entries_;
  Status static_status_;
  SchemaRegistry schemas_;
  CodecRegistry codecs_;
};

namespace detail {
template <typename T>
struct NodeRegistrar {
  NodeRegistrar() {
    NodeRegistry::global().register_static(T::descriptor(),
                                           [] { return std::unique_ptr<Node>(new T()); });
  }
};
}  // namespace detail

}  // namespace fe

// Registers node class `NodeType` in NodeRegistry::global() during static initialization.
// Use at namespace scope in a .cpp file: `FE_REGISTER_NODE(MyNode);`. Note: when the file is part
// of a static library, the linker keeps it only if something else references that object file.
#define FE_REGISTER_NODE(NodeType)                                                        \
  static const ::fe::detail::NodeRegistrar<NodeType> FE_DETAIL_CONCAT(fe_node_registrar_, \
                                                                      __LINE__) {}
