// The engine-side adapter of a plugin node type: an ordinary fe::Node whose calls are
// forwarded through the plugin's C function table, so scheduling, Input Groups,
// checkpoints, freeze, operations, metrics and events treat it like a local node
// (FR-PLUGIN-001). Every call converts the plugin's status code and message into a Status.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/status.h"

#include "plugin/host.h"
#include "plugin/module.h"

namespace fe::plugin_host {
namespace {

class PluginNode final : public Node {
 public:
  PluginNode(std::shared_ptr<Module> module, const NodeTypeEntry* entry) noexcept
      : module_(std::move(module)), entry_(entry), type_(entry->type) {
    module_->host()->instances.fetch_add(1);
  }
  PluginNode(const PluginNode&) = delete;
  PluginNode& operator=(const PluginNode&) = delete;
  PluginNode(PluginNode&&) = delete;
  PluginNode& operator=(PluginNode&&) = delete;
  ~PluginNode() override {
    void* instance = instance_.exchange(nullptr);
    if (instance != nullptr) {
      type_->destroy(instance);
    }
    module_->host()->instances.fetch_sub(1);
    // module_ is released last: the library may be closed once no plugin code can run.
  }

  Status configure(const NodeConfig& config) override {
    instance_id_ = config.instance_id;
    fe_error error{};
    if (instance_.load() == nullptr) {
      // Lifecycle step Create runs here so that its failure carries the plugin's message.
      void* created = nullptr;
      FE_RETURN_IF_ERROR(check(type_->create(module_->host(), &created, &error), error));
      if (created == nullptr) {
        return internal_error("plugin '" + module_->info().name + "': create returned no instance");
      }
      instance_.store(created);
    }
    if (type_->configure == nullptr) {
      return {};
    }
    fe_params values;
    values.set = &config.values;
    return check(
        type_->configure(instance(), instance_id_.c_str(), &values, config.config_epoch, &error),
        error);
  }

  Status prepare(LifecycleContext& ctx) override { return lifecycle(type_->prepare, ctx); }
  Status warmup(LifecycleContext& ctx) override { return lifecycle(type_->warmup, ctx); }
  Status start(LifecycleContext& ctx) override { return lifecycle(type_->start, ctx); }

  Status initialize_state(InitializeStateContext& ctx) override {
    if (entry_->state == nullptr || entry_->state->initialize_state == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    c.restore = &ctx;
    fe_error error{};
    return check(entry_->state->initialize_state(instance(), &c, &error), error);
  }

  Status process(ProcessContext& ctx) override { return activation(type_->process, ctx); }
  Status flush(ProcessContext& ctx) override { return activation(type_->flush, ctx); }

  Status snapshot(SnapshotContext& ctx) override {
    if (entry_->state == nullptr || entry_->state->snapshot == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    c.snapshot = &ctx;
    fe_error error{};
    return check(entry_->state->snapshot(instance(), &c, &error), error);
  }

  Status prepare_freeze(FreezeContext& ctx) override {
    if (entry_->freeze == nullptr || entry_->freeze->prepare_freeze == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    fe_error error{};
    return check(entry_->freeze->prepare_freeze(instance(), &c, &error), error);
  }

  void abort_freeze(FreezeContext& ctx) noexcept override {
    if (entry_->freeze != nullptr && entry_->freeze->abort_freeze != nullptr) {
      fe_lifecycle_ctx c = context(ctx);
      entry_->freeze->abort_freeze(instance(), &c);
    }
  }

  Status prepare_update(const ConfigUpdate& update) override {
    if (entry_->update == nullptr || entry_->update->prepare_update == nullptr) {
      return {};
    }
    UpdateView view(update);
    fe_error error{};
    return check(entry_->update->prepare_update(instance(), &view.c, &error), error);
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void abort_update(const ConfigUpdate& update) noexcept override {
    if (entry_->update != nullptr && entry_->update->abort_update != nullptr) {
      const UpdateView view(update);
      entry_->update->abort_update(instance(), &view.c);
    }
  }

  Status apply_update(LifecycleContext& ctx, const ConfigUpdate& update) override {
    if (entry_->update == nullptr || entry_->update->apply_update == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    UpdateView view(update);
    fe_error error{};
    return check(entry_->update->apply_update(instance(), &c, &view.c, &error), error);
  }

  Status invoke(OperationContext& ctx) override {
    if (entry_->operations == nullptr || entry_->operations->invoke == nullptr) {
      return Node::invoke(ctx);
    }
    fe_operation_ctx c;
    c.ctx = &ctx;
    c.operation = std::string(ctx.operation());
    c.args.set = &ctx.args();
    fe_error error{};
    return check(entry_->operations->invoke(instance(), &c, &error), error);
  }

  // The engine never calls on_cancel() on a node being destroyed (fe::Node contract), so
  // the instance cannot be destroyed between the load and the call.
  void on_cancel() noexcept override {
    void* instance = instance_.load();
    if (instance != nullptr && type_->on_cancel != nullptr) {
      type_->on_cancel(instance);
    }
  }

  Status stop(LifecycleContext& ctx, StopMode mode) override {
    if (type_->stop == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    fe_error error{};
    return check(type_->stop(instance(), &c, static_cast<std::uint32_t>(mode), &error), error);
  }

 private:
  using LifecycleFn = std::uint32_t (*)(void*, fe_lifecycle_ctx*, fe_error*);
  using ActivationFn = std::uint32_t (*)(void*, fe_process_ctx*, fe_error*);

  // fe::ConfigUpdate in its C form.
  struct UpdateView {
    explicit UpdateView(const ConfigUpdate& update) {
      values.set = &update.values;
      changed.reserve(update.changed.size());
      for (const std::string& id : update.changed) {
        changed.push_back(id.c_str());
      }
      c.struct_size = sizeof(fe_config_update);
      c.mode = static_cast<std::uint32_t>(update.mode);
      c.epoch = update.epoch;
      c.boundary = static_cast<std::uint32_t>(update.boundary);
      c.values = &values;
      c.changed = changed.data();
      c.changed_count = changed.size();
    }
    UpdateView(const UpdateView&) = delete;
    UpdateView& operator=(const UpdateView&) = delete;
    UpdateView(UpdateView&&) = delete;
    UpdateView& operator=(UpdateView&&) = delete;
    ~UpdateView() = default;

    fe_params values;
    std::vector<const char*> changed;
    fe_config_update c{};
  };

  void* instance() const noexcept { return instance_.load(); }

  Status check(std::uint32_t code, const fe_error& error) const {
    return plugin_status(code, error, "plugin '" + module_->info().name + "'");
  }

  fe_lifecycle_ctx context(LifecycleContext& ctx) const {
    fe_lifecycle_ctx c;
    c.base = &ctx;
    c.instance_id = instance_id_.c_str();
    c.host = module_->host();
    c.config.set = &ctx.config().values;
    return c;
  }

  Status lifecycle(LifecycleFn fn, LifecycleContext& ctx) const {
    if (fn == nullptr) {
      return {};
    }
    fe_lifecycle_ctx c = context(ctx);
    fe_error error{};
    return check(fn(instance(), &c, &error), error);
  }

  Status activation(ActivationFn fn, ProcessContext& ctx) const {
    if (fn == nullptr) {
      return {};
    }
    fe_process_ctx c;
    c.ctx = &ctx;
    c.instance_id = instance_id_.c_str();
    c.config.set = &ctx.config().values;
    c.group_id = std::string(ctx.match().group_id);
    // Inputs become borrowed packet handles sharing the activation's packets (no copy).
    const std::size_t ports = entry_->descriptor.inputs.size();
    c.first_input.reserve(ports + 1);
    for (std::size_t port = 0; port < ports; ++port) {
      c.first_input.push_back(c.inputs.size());
      const std::size_t count = ctx.input_count(port);
      for (std::size_t i = 0; i < count; ++i) {
        c.inputs.push_back(fe_packet{ctx.input_ref(port, i), module_->host()});
      }
    }
    c.first_input.push_back(c.inputs.size());
    fe_error error{};
    return check(fn(instance(), &c, &error), error);
  }

  std::shared_ptr<Module> module_;
  const NodeTypeEntry* entry_;
  const fe_plugin_node_type* type_;
  std::string instance_id_;
  // Atomic: on_cancel() may run concurrently with any other call.
  std::atomic<void*> instance_{nullptr};
};

}  // namespace

NodeFactory make_factory(const std::shared_ptr<Module>& module, const NodeTypeEntry* entry) {
  return [module, entry] { return std::unique_ptr<Node>(new PluginNode(module, entry)); };
}

}  // namespace fe::plugin_host
