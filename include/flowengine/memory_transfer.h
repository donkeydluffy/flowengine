// Memory domain conversion (FR-DATA-011, FR-DATA-023).
//
// Payloads move between memory domains only through an fe.transfer node, which applies the
// MemoryDomainConverter registered for the pair. A graph document or GraphBuilder may use
// the node explicitly; when an edge connects ports of different memory domains and a
// converter is registered for that pair, GraphBuilder inserts one on the edge and lists it
// in GraphRevision::transfers() and in the compile report. Without a converter such an edge
// stays an error.
//
// Built-in converters: HostHeap <-> SharedMemory in builds with FE_WITH_SHM_IPC (the only
// builds whose pools allocate SharedMemory), and HostHeap <-> GpuDevice while a DeviceBackend
// is registered (flowengine/device_backend.h). Every conversion is counted as a copy with
// CopyReason::Transfer and in the node's NodeMetrics::conversions.
#pragma once

#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/status.h"

namespace fe {

// Type ID of the built-in transfer node. It has one input port "in" and one output port
// "out", in the domains its parameters name:
//   from        Enum, required: the input's memory domain (memory_domain_name()).
//   to          Enum, required: the output's memory domain.
//   block_size  Int, default 1 MiB: the largest payload buffer it converts, in bytes.
//   max_blocks  Int, default 16: converted buffers alive at once (a SharedMemory target
//               maps block_size x max_blocks bytes). While they are all alive the node
//               is not dispatched: its next packet waits, like Block backpressure, until
//               consumers release enough of them.
// `from` and `to` are read from the graph's own values (NodeOptions::config): they set the
// port domains, so a deployment or run config cannot change them. The type is resolved by
// GraphBuilder itself, whatever registry it uses, and fails to build when no converter is
// registered for the pair. Packets keep their header and metadata; every payload buffer is
// converted (views of one buffer share the converted buffer), packets without payloads are
// forwarded as they are. An edge or graph output out of the node connected without options
// is Block with one packet, as out of an inserted node; one given options keeps them.
// Converted buffers stay alive while anything downstream holds them (queues after a node
// that forwards them, bundles, collected single-shot outputs), so the pool, not the edge,
// bounds them: the node waits for one to be released. When nothing else in the graph can
// run and the node still waits for a second (a holder outside the graph, such as a recorder
// or an output callback, may release one meanwhile), the run fails as a stall (Aborted,
// naming the node and its pool; under drain() the run stays Drained); a packet needing more
// buffers than max_blocks fails the run (ResourceExhausted). A consumer that takes write
// access to a shared converted buffer (WritableLease::acquire with CopyOnWrite) copies it
// into a block of the same pool, which the node's wait does not count: the node's next
// conversion can then still fail the run (ResourceExhausted). Such a consumer should copy
// into a pool of its own.
inline constexpr std::string_view kTransferNodeType = "fe.transfer";

// Converts payload buffers of one memory domain into another. Implementations must be
// thread-safe: several transfer nodes may use one converter at once.
class MemoryDomainConverter {
 public:
  MemoryDomainConverter() = default;
  MemoryDomainConverter(const MemoryDomainConverter&) = delete;
  MemoryDomainConverter& operator=(const MemoryDomainConverter&) = delete;
  MemoryDomainConverter(MemoryDomainConverter&&) = delete;
  MemoryDomainConverter& operator=(MemoryDomainConverter&&) = delete;
  virtual ~MemoryDomainConverter() = default;

  virtual MemoryDomain from() const noexcept = 0;
  virtual MemoryDomain to() const noexcept = 0;

  // Returns a buffer acquired from `target` (a pool of to()) holding the source.size()
  // bytes of `source` (the whole buffer, also when a payload views part of it, so the
  // node's block_size must cover the source buffers). The transfer node counts the conversion
  // (CopyReason::Transfer); the converter must not.
  virtual Result<BufferHandle> convert(const BufferHandle& source,
                                       const BufferPool& target) const = 0;
};

// Converters by (from, to) pair. Thread-safe. GraphBuilder looks converters up in global()
// and copies the one it uses into the GraphRevision it builds, so later registry changes
// never affect a built revision.
class MemoryDomainConverterRegistry {
 public:
  MemoryDomainConverterRegistry() = default;
  ~MemoryDomainConverterRegistry() = default;
  MemoryDomainConverterRegistry(const MemoryDomainConverterRegistry&) = delete;
  MemoryDomainConverterRegistry& operator=(const MemoryDomainConverterRegistry&) = delete;
  MemoryDomainConverterRegistry(MemoryDomainConverterRegistry&&) = delete;
  MemoryDomainConverterRegistry& operator=(MemoryDomainConverterRegistry&&) = delete;

  // Process-wide registry, holding the built-in converters of this build.
  static MemoryDomainConverterRegistry& global();

  // InvalidArgument for a null converter, one whose from() equals to(), or one whose to()
  // no BufferPool of this build allocates (HostHeap, SharedMemory with FE_WITH_SHM_IPC, and
  // GpuDevice while a DeviceBackend is registered); AlreadyExists when the pair has a
  // converter.
  Status register_converter(std::shared_ptr<const MemoryDomainConverter> converter);
  // NotFound when the pair has no converter.
  Status unregister_converter(MemoryDomain from, MemoryDomain to);
  // nullptr when the pair has none.
  std::shared_ptr<const MemoryDomainConverter> find(MemoryDomain from, MemoryDomain to) const;
  // The registered (from, to) pairs in registration order.
  std::vector<std::pair<MemoryDomain, MemoryDomain>> pairs() const;

 private:
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<const MemoryDomainConverter>> converters_;
};

}  // namespace fe
