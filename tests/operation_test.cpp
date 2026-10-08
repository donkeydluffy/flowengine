// Operations: typed one-shot commands, permissions, idempotency, async invocation and the
// audit trail (PRD §9.4, FR-OP-001..003).
#include "flowengine/operation.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "config_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

namespace {

struct Calls {
  std::atomic<int> clears{0};
  std::atomic<int> exports{0};
  fe_test::Gate release;
  // The source stays active until opened (run tagging of audit records).
  fe_test::Gate finish_run;
  std::string token;
  std::mutex mutex;
};

class CacheNode final : public fe::Node {
 public:
  explicit CacheNode(Calls* calls) : calls_(calls) {}

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("o.cache", {}, {});
    fe::OperationDescriptor clear;
    clear.id = "clear_cache";
    clear.help = "Drops every cached frame";
    clear.permission = "maintain";
    clear.idempotent = true;
    fe::ParamSpec reason;
    reason.id = "reason";
    reason.type = fe::ParamType::String;
    reason.default_value = std::string("manual");
    fe::ParamSpec token;
    token.id = "token";
    token.type = fe::ParamType::String;
    token.sensitive = true;
    token.default_value = fe::SecretRef{"ops/token"};
    clear.params = {reason, token};
    clear.result_type = "dropped-count";
    fe::OperationDescriptor exporter;
    exporter.id = "export";
    exporter.mode = fe::OperationMode::Async;
    fe::ParamSpec frames;
    frames.id = "frames";
    frames.type = fe::ParamType::Int;
    frames.min = 1;
    exporter.params = {frames};
    exporter.result_type = "frames-written";
    fe::OperationDescriptor broken;
    broken.id = "broken";
    d.operations = {clear, exporter, broken};
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    if (calls_->finish_run.is_open()) {
      ctx.source_done();
    } else {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return {};
  }
  fe::Status invoke(fe::OperationContext& ctx) override {
    if (ctx.operation() == "clear_cache") {
      calls_->clears.fetch_add(1);
      {
        const std::scoped_lock lock(calls_->mutex);
        calls_->token = *ctx.args().get<std::string>("token");
      }
      ctx.set_result("dropped", std::int64_t{42});
      return {};
    }
    if (ctx.operation() == "export") {
      calls_->release.wait();
      calls_->exports.fetch_add(1);
      ctx.set_result("written", *ctx.args().get<std::int64_t>("frames"));
      return {};
    }
    return fe::Node::invoke(ctx);
  }

 private:
  Calls* calls_;
};

}  // namespace

TEST_CASE("Operations are typed, permission-checked, audited and may run asynchronously") {
  Calls calls;
  fe_test::CaptureSink sink;
  fe::NodeRegistry registry;
  Calls* p = &calls;
  REQUIRE(registry
              .register_node(CacheNode::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new CacheNode(p)); })
              .ok());
  fe::GraphBuilder builder("ops", registry);
  builder.add_node("cache", "o.cache");
  fe::EngineOptions options;
  options.hooks.log_sink = &sink;
  options.secret_resolver = [](std::string_view name) -> fe::Result<std::string> {
    if (name == "ops/token") {
      return std::string("tok-123");
    }
    return fe::not_found_error("unknown");
  };
  auto engine = fe_test::make_engine(std::move(options));
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));

  fe::OperationRequest request;
  request.node = "cache";
  request.operation = "clear_cache";
  request.caller = "alice";
  request.args.set("reason", std::string("calibration changed"));

  // Permission.
  CHECK(instance->invoke_operation(request).status().code() == fe::StatusCode::PermissionDenied);
  request.permissions = {"maintain"};
  fe::Result<fe::OperationRecord> record = instance->invoke_operation(request);
  REQUIRE(record.ok());
  CHECK(record->state == fe::OperationState::Succeeded);
  CHECK(record->caller == "alice");
  CHECK(record->node == "cache");
  CHECK(record->operation == "clear_cache");
  CHECK(record->run_id == 0);
  CHECK(record->param_digest.size() == 16);
  CHECK(record->param_summary == "reason=\"calibration changed\"");
  CHECK(record->started_ns > 0);
  CHECK(record->ended_ns >= record->started_ns);
  CHECK(*record->result.get<std::int64_t>("dropped") == 42);
  CHECK(calls.clears.load() == 1);
  {
    const std::scoped_lock lock(calls.mutex);
    CHECK(calls.token == "tok-123");  // the default secret reference was resolved
  }

  // Argument checks.
  fe::OperationRequest bad = request;
  bad.args.set("reason", std::int64_t{1});
  CHECK(instance->invoke_operation(bad).status().code() == fe::StatusCode::InvalidArgument);
  bad = request;
  bad.args.set("token", std::string("plain"));
  CHECK(instance->invoke_operation(bad).status().code() == fe::StatusCode::InvalidArgument);
  bad = request;
  bad.args.set("extra", true);
  CHECK(instance->invoke_operation(bad).status().code() == fe::StatusCode::NotFound);
  bad = request;
  bad.operation = "reboot";
  CHECK(instance->invoke_operation(bad).status().code() == fe::StatusCode::NotFound);
  bad = request;
  bad.node = "ghost";
  CHECK(instance->invoke_operation(bad).status().code() == fe::StatusCode::NotFound);

  // Idempotency keys return the first invocation.
  fe::OperationRequest keyed = request;
  keyed.idempotency_key = "req-1";
  keyed.args.set("token", fe::SecretRef{"ops/token"});
  const auto first = instance->invoke_operation(keyed);
  const auto second = instance->invoke_operation(keyed);
  REQUIRE(first.ok());
  REQUIRE(second.ok());
  CHECK(first->id == second->id);
  fe::OperationRequest reused = keyed;
  reused.args.set("reason", std::string("something else"));
  CHECK(instance->invoke_operation(reused).status().code() == fe::StatusCode::AlreadyExists);
  CHECK(calls.clears.load() == 2);
  CHECK(first->param_summary.find("token=secret:ops/token") != std::string::npos);

  // A failing operation is recorded as Failed.
  fe::OperationRequest broken;
  broken.node = "cache";
  broken.operation = "broken";
  const auto failed = instance->invoke_operation(broken);
  REQUIRE(failed.ok());
  CHECK(failed->state == fe::OperationState::Failed);
  CHECK(failed->status.code() == fe::StatusCode::Unimplemented);

  // Async: Running at once, watched to completion.
  fe::OperationRequest async;
  async.node = "cache";
  async.operation = "export";
  async.caller = "bob";
  CHECK(instance->invoke_operation(async).status().code() == fe::StatusCode::InvalidArgument);
  async.args.set("frames", std::int64_t{12});
  const auto running = instance->invoke_operation(async);
  REQUIRE(running.ok());
  CHECK(running->state == fe::OperationState::Running);
  CHECK(instance->watch_operation(running->id, 10'000'000).status().code() ==
        fe::StatusCode::DeadlineExceeded);
  calls.release.open();
  const auto done = instance->watch_operation(running->id);
  REQUIRE(done.ok());
  CHECK(done->state == fe::OperationState::Succeeded);
  CHECK(*done->result.get<std::int64_t>("written") == 12);
  CHECK(instance->watch_operation(999).status().code() == fe::StatusCode::NotFound);

  // During a run the record names the run.
  fe::RunOptions run = fe_test::stream_options(fe::RunMode::FiniteBatch);
  REQUIRE(instance->start(run).ok());
  fe_test::require_state(*instance, fe::RunState::Running);
  const auto during = instance->invoke_operation(request);
  calls.finish_run.open();
  const fe::RunResult finished = fe_test::wait_result(*instance);
  REQUIRE(during.ok());
  CHECK(during->run_id == finished.stats.run_id);
  CHECK(during->run_id != 0);

  // Many async invocations: finished threads are joined as new ones start.
  for (int i = 0; i < 20; ++i) {
    const auto quick = instance->invoke_operation(async);
    REQUIRE(quick.ok());
    REQUIRE(instance->watch_operation(quick->id).ok());
  }

  const std::vector<fe::OperationRecord> audit = instance->operation_audit();
  REQUIRE(audit.size() == 25);
  CHECK(audit[0].id < audit[1].id);
  CHECK(audit[3].caller == "bob");
  CHECK(audit[3].state == fe::OperationState::Succeeded);
  CHECK(sink.contains("cache.clear_cache invoked by 'alice'"));
  for (const std::string& message : sink.messages()) {
    CHECK(message.find("tok-123") == std::string::npos);
  }
}
