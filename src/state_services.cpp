// Checkpoint records (manifest, Input Group snapshots), the snapshot writer, restore views
// and the node-facing state contexts.
#include "internal/state_services.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/identifiers.h"
#include "internal/input_group.h"
#include "internal/packet_codec.h"

namespace fe {
namespace detail {
namespace {

constexpr std::uint32_t kManifestMagic = 0x4b434546;  // "FECK"
constexpr std::uint32_t kGroupsMagic = 0x47524546;    // "FERG"
// Manifest 2 adds the Membership Epoch after the Config Epoch; manifests 1 still read (with
// Membership Epoch 0). Input Group records are still at 1.
constexpr std::uint32_t kManifestVersion = 2;
constexpr std::uint32_t kGroupsVersion = 1;

Status corrupt(const std::string& what) {
  return {StatusCode::DataLoss, "corrupt checkpoint record: " + what};
}

bool is_record_name(std::string_view name) noexcept {
  return !name.empty() && name != "." && name != ".." &&
         std::all_of(name.begin(), name.end(),
                     [](char c) { return is_identifier_char(c) || c == '.'; });
}

// ParamValue tags.
enum class ParamTag : std::uint8_t {
  Bool = 0,
  Int = 1,
  Double = 2,
  String = 3,
  IntArray = 4,
  DoubleArray = 5,
  StringArray = 6,
  Secret = 7,
};

void put_param(ByteWriter& out, const ParamValue& value) {
  out.put(static_cast<ParamTag>(value.index()));
  std::visit(
      [&out](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          out.put(static_cast<std::uint8_t>(v ? 1 : 0));
        } else if constexpr (std::is_same_v<T, std::int64_t> || std::is_same_v<T, double>) {
          out.put(v);
        } else if constexpr (std::is_same_v<T, std::string>) {
          out.put_text(v);
        } else if constexpr (std::is_same_v<T, SecretRef>) {
          out.put_text(v.name);
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
          out.put(static_cast<std::uint64_t>(v.size()));
          for (const std::string& item : v) {
            out.put_text(item);
          }
        } else {
          out.put(static_cast<std::uint64_t>(v.size()));
          for (const auto item : v) {
            out.put(item);
          }
        }
      },
      value);
}

template <typename T>
bool get_vector(ByteReader& in, std::vector<T>& out) {
  std::uint64_t count = 0;
  if (!in.get(count) || count > (std::uint64_t{1} << 32U)) {
    return false;
  }
  for (std::uint64_t i = 0; i < count; ++i) {
    T item{};
    if constexpr (std::is_same_v<T, std::string>) {
      if (!in.get_text(item)) {
        return false;
      }
    } else if (!in.get(item)) {
      return false;
    }
    out.push_back(std::move(item));
  }
  return true;
}

bool get_param(ByteReader& in, ParamValue& value) {
  ParamTag tag = ParamTag::Bool;
  if (!in.get(tag)) {
    return false;
  }
  switch (tag) {
    case ParamTag::Bool: {
      std::uint8_t flag = 0;
      if (!in.get(flag)) {
        return false;
      }
      value = flag != 0;
      return true;
    }
    case ParamTag::Int: {
      value = std::int64_t{0};
      return in.get(std::get<std::int64_t>(value));
    }
    case ParamTag::Double: {
      value = 0.0;
      return in.get(std::get<double>(value));
    }
    case ParamTag::String: {
      value = std::string();
      return in.get_text(std::get<std::string>(value));
    }
    case ParamTag::IntArray: {
      value = std::vector<std::int64_t>();
      return get_vector(in, std::get<std::vector<std::int64_t>>(value));
    }
    case ParamTag::DoubleArray: {
      value = std::vector<double>();
      return get_vector(in, std::get<std::vector<double>>(value));
    }
    case ParamTag::StringArray: {
      value = std::vector<std::string>();
      return get_vector(in, std::get<std::vector<std::string>>(value));
    }
    case ParamTag::Secret: {
      value = SecretRef{};
      return in.get_text(std::get<SecretRef>(value).name);
    }
  }
  return false;
}

void put_source(ByteWriter& out, const SourceCheckpoint& source) {
  out.put_text(source.node);
  out.put(source.recovery);
  out.put(static_cast<std::uint8_t>(source.has_position ? 1 : 0));
  out.put(source.position.offset);
  out.put(source.position.range_begin);
  out.put(source.position.range_end);
  out.put(source.position.total);
}

bool get_source(ByteReader& in, SourceCheckpoint& source) {
  std::uint8_t has = 0;
  const bool ok = in.get_text(source.node) && in.get(source.recovery) && in.get(has) &&
                  in.get(source.position.offset) && in.get(source.position.range_begin) &&
                  in.get(source.position.range_end) && in.get(source.position.total);
  source.has_position = has != 0;
  return ok;
}

bool get_count(ByteReader& in, std::uint64_t& count) {
  return in.get(count) && count <= (std::uint64_t{1} << 32U);
}

Status get_manifest_node(ByteReader& in, ManifestNode& node) {
  NodeCheckpoint& n = node.info;
  std::uint64_t buffered = 0;
  std::uint64_t records = 0;
  if (!in.get_text(n.node) || !in.get_text(n.type_id) || !in.get(n.version.major) ||
      !in.get(n.version.minor) || !in.get(n.version.patch) ||
      !in.get_text(n.implementation_version) || !in.get(n.state) ||
      !in.get(n.state_schema_version) || !in.get(n.recovery) || !in.get(n.config_epoch) ||
      !in.get(buffered) || !get_count(in, records)) {
    return corrupt("node entry");
  }
  n.buffered_packets = static_cast<std::size_t>(buffered);
  n.records = static_cast<std::size_t>(records);
  for (std::uint64_t r = 0; r < records; ++r) {
    RecordKey record;
    if (!in.get(record.stream_key) || !in.get_text(record.name) || !in.get_text(record.key) ||
        !validate_state_key(record.key).ok()) {
      return corrupt("record entry");
    }
    node.records.push_back(std::move(record));
  }
  std::uint64_t values = 0;
  if (!in.get_text(node.groups_key) || !get_count(in, values) ||
      (!node.groups_key.empty() && !validate_state_key(node.groups_key).ok())) {
    return corrupt("node entry");
  }
  for (std::uint64_t v = 0; v < values; ++v) {
    std::string id;
    ParamValue value;
    if (!in.get_text(id) || !get_param(in, value)) {
      return corrupt("runtime value");
    }
    node.runtime.set(std::move(id), std::move(value));
  }
  if (!get_count(in, values)) {
    return corrupt("runtime epochs");
  }
  for (std::uint64_t v = 0; v < values; ++v) {
    std::pair<std::string, std::uint64_t> entry;
    if (!in.get_text(entry.first) || !in.get(entry.second)) {
      return corrupt("runtime epoch");
    }
    node.runtime_epochs.push_back(std::move(entry));
  }
  return {};
}

Result<GroupSnapshot::Port> get_port(ByteReader& in, const BufferPool& pool) {
  GroupSnapshot::Port port;
  std::uint64_t packets = 0;
  if (!get_count(in, packets)) {
    return corrupt("port");
  }
  for (std::uint64_t i = 0; i < packets; ++i) {
    FE_ASSIGN_OR_RETURN(PacketRef packet, read_packet(in, pool));
    std::uint8_t used = 0;
    std::uint64_t seq = 0;
    std::int64_t age = 0;
    if (!in.get(used) || !in.get(seq) || !in.get(age)) {
      return corrupt("buffered packet");
    }
    port.packets.push_back(std::move(packet));
    port.used.push_back(used != 0);
    port.seq.push_back(seq);
    port.age_ns.push_back(age);
  }
  std::uint8_t closed = 0;
  std::uint8_t blocked = 0;
  if (!in.get(port.observed_max) || !in.get(port.explicit_watermark) || !in.get(closed) ||
      !in.get(blocked)) {
    return corrupt("port state");
  }
  port.closed = closed != 0;
  port.blocked = blocked != 0;
  return port;
}

Result<GroupSnapshot> get_group(ByteReader& in, const BufferPool& pool) {
  GroupSnapshot group;
  std::uint64_t ports = 0;
  if (!in.get_text(group.group) || !in.get(group.matcher) || !get_count(in, ports)) {
    return corrupt("group header");
  }
  for (std::uint64_t p = 0; p < ports; ++p) {
    FE_ASSIGN_OR_RETURN(GroupSnapshot::Port port, get_port(in, pool));
    group.ports.push_back(std::move(port));
  }
  std::uint64_t fired = 0;
  if (!get_count(in, fired)) {
    return corrupt("windows");
  }
  for (std::uint64_t i = 0; i < fired; ++i) {
    std::pair<std::pair<std::uint64_t, std::uint64_t>, std::int64_t> entry;
    if (!in.get(entry.first.first) || !in.get(entry.first.second) || !in.get(entry.second)) {
      return corrupt("window");
    }
    group.fired_end.push_back(entry);
  }
  std::uint8_t aligning = 0;
  std::uint8_t completed = 0;
  if (!in.get(aligning) || !in.get(group.aligning_id) || !in.get(group.aligning_since_ns) ||
      !in.get(completed) || !in.get(group.last_completed_id) || !in.get_blob(group.matcher_state)) {
    return corrupt("alignment");
  }
  group.aligning = aligning != 0;
  group.has_completed = completed != 0;
  return group;
}

}  // namespace

bool snapshots_state(StateKind kind) noexcept {
  return kind == StateKind::Checkpointable || kind == StateKind::Persistent ||
         kind == StateKind::Keyed || kind == StateKind::FinalizeCache;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, data, then stream key.
Status SnapshotWriter::write(std::string_view name, const StateBlob& data,
                             std::uint64_t stream_key) {
  if (!is_record_name(name)) {
    return invalid_argument_error("invalid state record name '" + std::string(name) + "'");
  }
  StateNamespace ns = ns_;
  ns.stream_key = stream_key;
  FE_ASSIGN_OR_RETURN(std::string prefix, ns.path());
  std::string key = prefix + "/checkpoint-" + build_->token + "/" + std::string(name);
  const std::scoped_lock lock(build_->mutex);
  if (build_->abandoned) {
    return {StatusCode::Aborted, "the checkpoint was abandoned"};
  }
  FE_RETURN_IF_ERROR(store_->write(key, data));
  std::vector<RecordKey>& records = build_->records[node_];
  for (const RecordKey& record : records) {
    if (record.key == key) {
      return {};
    }
  }
  records.push_back(RecordKey{stream_key, std::string(name), std::move(key)});
  return {};
}

StateBlob encode_manifest(const Manifest& manifest) {
  ByteWriter out;
  out.put(kManifestMagic);
  out.put(kManifestVersion);
  const CheckpointInfo& info = manifest.info;
  out.put(info.id);
  out.put_text(info.name);
  out.put_text(info.location);
  out.put_text(info.graph);
  out.put(info.graph_revision);
  out.put(info.run_id);
  out.put(info.config_epoch);
  out.put(info.membership_epoch);
  out.put(info.barrier_id);
  out.put_text(info.barrier_name);
  out.put(info.completed_ns);
  out.put(info.guarantee);
  out.put(static_cast<std::uint8_t>(info.exactly_once ? 1 : 0));
  out.put(static_cast<std::uint64_t>(info.sources.size()));
  for (const SourceCheckpoint& source : info.sources) {
    put_source(out, source);
  }
  out.put(static_cast<std::uint64_t>(manifest.nodes.size()));
  for (const ManifestNode& node : manifest.nodes) {
    const NodeCheckpoint& n = node.info;
    out.put_text(n.node);
    out.put_text(n.type_id);
    out.put(n.version.major);
    out.put(n.version.minor);
    out.put(n.version.patch);
    out.put_text(n.implementation_version);
    out.put(n.state);
    out.put(n.state_schema_version);
    out.put(n.recovery);
    out.put(n.config_epoch);
    out.put(static_cast<std::uint64_t>(n.buffered_packets));
    out.put(static_cast<std::uint64_t>(node.records.size()));
    for (const RecordKey& record : node.records) {
      out.put(record.stream_key);
      out.put_text(record.name);
      out.put_text(record.key);
    }
    out.put_text(node.groups_key);
    out.put(static_cast<std::uint64_t>(node.runtime.size()));
    for (const auto& entry : node.runtime.entries()) {
      out.put_text(entry.first);
      put_param(out, entry.second);
    }
    out.put(static_cast<std::uint64_t>(node.runtime_epochs.size()));
    for (const auto& entry : node.runtime_epochs) {
      out.put_text(entry.first);
      out.put(entry.second);
    }
  }
  return out.take();
}

Result<Manifest> decode_manifest(const StateBlob& data) {
  ByteReader in(data);
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  if (!in.get(magic) || magic != kManifestMagic || !in.get(version)) {
    return corrupt("not a checkpoint manifest");
  }
  if (version == 0 || version > kManifestVersion) {
    return failed_precondition_error("checkpoint manifest format " + std::to_string(version) +
                                     " is not supported (expected 1 to " +
                                     std::to_string(kManifestVersion) + ")");
  }
  Manifest manifest;
  CheckpointInfo& info = manifest.info;
  std::uint8_t exactly_once = 0;
  std::uint64_t count = 0;
  if (!in.get(info.id) || !in.get_text(info.name) || !in.get_text(info.location) ||
      !in.get_text(info.graph) || !in.get(info.graph_revision) || !in.get(info.run_id) ||
      !in.get(info.config_epoch) || (version >= 2 && !in.get(info.membership_epoch)) ||
      !in.get(info.barrier_id) || !in.get_text(info.barrier_name) || !in.get(info.completed_ns) ||
      !in.get(info.guarantee) || !in.get(exactly_once) || !get_count(in, count)) {
    return corrupt("manifest header");
  }
  info.exactly_once = exactly_once != 0;
  for (std::uint64_t i = 0; i < count; ++i) {
    SourceCheckpoint source;
    if (!get_source(in, source)) {
      return corrupt("source position");
    }
    info.sources.push_back(std::move(source));
  }
  if (!get_count(in, count)) {
    return corrupt("node count");
  }
  for (std::uint64_t i = 0; i < count; ++i) {
    ManifestNode node;
    FE_RETURN_IF_ERROR(get_manifest_node(in, node));
    info.nodes.push_back(node.info);
    manifest.nodes.push_back(std::move(node));
  }
  if (!in.at_end()) {
    return corrupt("trailing bytes");
  }
  return manifest;
}

Result<Manifest> read_manifest(const StateStore& store, std::string_view location) {
  FE_RETURN_IF_ERROR(validate_state_key(location));
  Result<StateBlob> data = store.read(std::string(location) + "/manifest");
  if (!data.ok()) {
    if (data.status().code() == StatusCode::NotFound) {
      return not_found_error("no checkpoint at '" + std::string(location) + "'");
    }
    return data.status();
  }
  return decode_manifest(*data);
}

StateBlob encode_groups(const std::vector<GroupSnapshot>& groups) {
  ByteWriter out;
  out.put(kGroupsMagic);
  out.put(kGroupsVersion);
  out.put(static_cast<std::uint64_t>(groups.size()));
  for (const GroupSnapshot& group : groups) {
    out.put_text(group.group);
    out.put(group.matcher);
    out.put(static_cast<std::uint64_t>(group.ports.size()));
    for (const GroupSnapshot::Port& port : group.ports) {
      out.put(static_cast<std::uint64_t>(port.packets.size()));
      for (std::size_t i = 0; i < port.packets.size(); ++i) {
        write_packet(out, *port.packets[i]);
        out.put(static_cast<std::uint8_t>(port.used[i] ? 1 : 0));
        out.put(port.seq[i]);
        out.put(port.age_ns[i]);
      }
      out.put(port.observed_max);
      out.put(port.explicit_watermark);
      out.put(static_cast<std::uint8_t>(port.closed ? 1 : 0));
      out.put(static_cast<std::uint8_t>(port.blocked ? 1 : 0));
    }
    out.put(static_cast<std::uint64_t>(group.fired_end.size()));
    for (const auto& fired : group.fired_end) {
      out.put(fired.first.first);
      out.put(fired.first.second);
      out.put(fired.second);
    }
    out.put(static_cast<std::uint8_t>(group.aligning ? 1 : 0));
    out.put(group.aligning_id);
    out.put(group.aligning_since_ns);
    out.put(static_cast<std::uint8_t>(group.has_completed ? 1 : 0));
    out.put(group.last_completed_id);
    // Opaque per-matcher section (reserved for custom matchers; empty for built-ins).
    out.put_blob(group.matcher_state);
  }
  return out.take();
}

Status write_groups(StateStore& store, std::string_view key,
                    const std::vector<GroupSnapshot>& groups) {
  for (const GroupSnapshot& group : groups) {
    for (const GroupSnapshot::Port& port : group.ports) {
      for (const PacketRef& packet : port.packets) {
        for (std::size_t i = 0; i < packet->payload_count(); ++i) {
          const MemoryDomain domain = packet->payload(i).memory_domain();
          if (!host_accessible(domain)) {
            return failed_precondition_error(
                "input group '" + group.group + "' holds a packet with a " +
                std::string(memory_domain_name(domain)) +
                " payload, which a checkpoint cannot save (transfer it to HostHeap first)");
          }
        }
      }
    }
  }
  return store.write(key, encode_groups(groups));
}

Result<std::vector<GroupSnapshot>> decode_groups(const StateBlob& data, const BufferPool& pool) {
  ByteReader in(data);
  std::uint32_t magic = 0;
  std::uint32_t version = 0;
  std::uint64_t count = 0;
  if (!in.get(magic) || magic != kGroupsMagic || !in.get(version) || version != kGroupsVersion ||
      !get_count(in, count)) {
    return corrupt("not an Input Group record");
  }
  std::vector<GroupSnapshot> groups;
  for (std::uint64_t g = 0; g < count; ++g) {
    FE_ASSIGN_OR_RETURN(GroupSnapshot group, get_group(in, pool));
    groups.push_back(std::move(group));
  }
  if (!in.at_end()) {
    return corrupt("trailing bytes");
  }
  return groups;
}

namespace {

// Depth-first search (with backtracking) for a chain of migrators from `from` to `to`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
bool find_path(const NodeDescriptor& descriptor, std::uint32_t from, std::uint32_t to,
               std::vector<const StateMigrator*>& path) {
  const std::vector<StateMigrator>& migrators = descriptor.state_migrators;
  // Per depth: the next migrator index to try.
  std::vector<std::size_t> next{0};
  std::uint32_t current = from;
  while (current != to) {
    std::size_t& i = next.back();
    while (i < migrators.size() && (migrators[i].from_version != current ||
                                    migrators[i].to_version > to || !migrators[i].migrate)) {
      ++i;
    }
    if (i < migrators.size()) {
      path.push_back(&migrators[i++]);
      current = path.back()->to_version;
      next.push_back(0);
      continue;
    }
    if (path.empty()) {
      return false;
    }
    next.pop_back();
    current = path.back()->from_version;
    path.pop_back();
  }
  return true;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
Result<std::vector<const StateMigrator*>> migration_path(const NodeDescriptor& descriptor,
                                                         std::uint32_t from, std::uint32_t to) {
  std::vector<const StateMigrator*> path;
  if (from > to || !find_path(descriptor, from, to, path)) {
    return failed_precondition_error(
        "node type '" + descriptor.type_id + "': no state migration path from schema version " +
        std::to_string(from) + " to " + std::to_string(to) + "; the checkpoint cannot be restored");
  }
  return path;
}

}  // namespace detail

Result<CheckpointInfo> read_checkpoint(const StateStore& store, std::string_view location) {
  FE_ASSIGN_OR_RETURN(detail::Manifest manifest, detail::read_manifest(store, location));
  return std::move(manifest.info);
}

// ---- Contexts ----

const ConfigSnapshot& LifecycleContext::config() const noexcept {
  static const ConfigSnapshot kEmpty;
  return config_ != nullptr ? *config_ : kEmpty;
}

bool InitializeStateContext::restoring() const noexcept {
  return restore_ != nullptr && restore_->restoring;
}

const StateRecords& InitializeStateContext::records() const noexcept {
  static const StateRecords kNone;
  return restore_ != nullptr ? restore_->records : kNone;
}

const StateBlob* InitializeStateContext::record(std::string_view name,
                                                std::uint64_t stream_key) const noexcept {
  for (const StateRecord& record : records()) {
    if (record.name == name && record.stream_key == stream_key) {
      return &record.data;
    }
  }
  return nullptr;
}

const SourceCheckpoint* InitializeStateContext::source_position() const noexcept {
  return restore_ != nullptr && restore_->has_source ? &restore_->source : nullptr;
}

std::uint64_t InitializeStateContext::checkpoint_id() const noexcept {
  return restore_ != nullptr ? restore_->checkpoint : 0;
}

Status SnapshotContext::write_state(std::string_view name, const StateBlob& data,
                                    std::uint64_t stream_key) {
  if (writer_ == nullptr) {
    return failed_precondition_error("write_state: no checkpoint is being taken");
  }
  return writer_->write(name, data, stream_key);
}

std::uint64_t SnapshotContext::checkpoint_id() const noexcept {
  return writer_ != nullptr ? writer_->checkpoint_id() : 0;
}

std::uint64_t SnapshotContext::barrier_id() const noexcept {
  return writer_ != nullptr ? writer_->barrier_id() : 0;
}

}  // namespace fe
