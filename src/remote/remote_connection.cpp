#include "remote/remote_connection.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/hooks.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/engine_access.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"
#include "process_plugin/session.h"

namespace fe::remote {

namespace pp = process_plugin;

pp::Plugin::Launcher RemoteConnection::launcher(Endpoint endpoint) {
  return [endpoint = std::move(endpoint)](
             pp::Plugin& plugin, std::uint32_t generation, std::uint64_t resume,
             pp::HelloReply& reply) -> Result<std::shared_ptr<pp::Connection>> {
    auto connection = std::make_shared<RemoteConnection>(plugin, generation, endpoint, resume);
    const Status started = connection->start(reply);
    if (!started.ok()) {
      connection->die(started, false);
      return started;
    }
    return std::shared_ptr<pp::Connection>(std::move(connection));
  };
}

std::string RemoteConnection::describe() const {
  return "remote peer '" + endpoint_.text + "'";
}

Result<std::unique_ptr<pp::Channel>> RemoteConnection::open(bool data) {
  const std::int64_t began = detail::monotonic_ns();
  Result<platform::TcpStream> stream =
      platform::TcpStream::connect(endpoint_.host, endpoint_.port, endpoint_.connect_timeout_ns);
  if (!stream.ok()) {
    const bool late = detail::monotonic_ns() - began >= endpoint_.connect_timeout_ns;
    return Status(
        late ? StatusCode::DeadlineExceeded : StatusCode::Unavailable,
        "cannot connect to " + describe() +
            (late ? " within " + std::to_string(endpoint_.connect_timeout_ns / 1'000'000) + " ms"
                  : std::string()) +
            ": " + stream.status().message());
  }
  const ProcessPluginOptions& options = plugin().options();
  return std::make_unique<pp::Channel>(
      std::make_unique<platform::TcpTransport>(std::move(stream).value()), options.chunk_bytes,
      &pp::copy_stats_of(options), &plugin().counters(data));
}

pp::Hello RemoteConnection::hello(pp::ChannelRole role, std::uint64_t session) const {
  const ProcessPluginOptions& options = plugin().options();
  pp::Hello hello;
  // A remote host speaks the version with the session fields and newer.
  hello.min_version = pp::kSessionFieldsVersion;
  hello.max_message_bytes = options.max_message_bytes;
  hello.chunk_bytes = options.chunk_bytes;
  hello.emit_window = options.max_inflight_bytes;
  hello.heartbeat_interval_ns = options.heartbeat_interval_ns;
  hello.heartbeat_timeout_ns = options.heartbeat_timeout_ns;
  hello.domain = options.host_domain;
  hello.transport = platform::TransportKind::Tcp;
  hello.channel = role;
  hello.session = session;
  // Artifact reads (D8) when the loader has an engine whose catalog serves them.
  if (plugin().artifacts() != nullptr) {
    hello.transport_capabilities |= pp::kTransportArtifactRead;
  }
  // Codecs (E10) are settled on the control connection; the data connection uses them.
  if (role == pp::ChannelRole::Control) {
    plugin().offer_codecs(hello);
  }
  return hello;
}

Status RemoteConnection::handshake_failure(const Status& read, bool answered,
                                           const char* role) const {
  if (read.code() == StatusCode::DeadlineExceeded) {
    return {StatusCode::DeadlineExceeded,
            describe() + " did not complete the handshake of its " + role + " connection within " +
                std::to_string(endpoint_.handshake_timeout_ns / 1'000'000) + " ms"};
  }
  if (answered) {
    return {StatusCode::DataLoss, describe() + " sent a malformed handshake"};
  }
  return {read.code() == StatusCode::DataLoss ? StatusCode::DataLoss : StatusCode::Unavailable,
          describe() + " failed the handshake of its " + role + " connection: " + read.message()};
}

Status RemoteConnection::start(pp::HelloReply& reply) {
  FE_RETURN_IF_ERROR(make_pool("remote:" + endpoint_.text));
  FE_RETURN_IF_ERROR(platform::init_sockets());

  FE_ASSIGN_OR_RETURN(std::unique_ptr<pp::Channel> control, open(false));
  bool answered = false;
  const pp::Hello offer = hello(pp::ChannelRole::Control, resume_);
  Result<pp::HelloReply> answer = exchange_hello(
      *control, offer,
      detail::saturating_add(detail::monotonic_ns(), endpoint_.handshake_timeout_ns), answered);
  if (!answer.ok()) {
    return handshake_failure(answer.status(), answered, "control");
  }
  reply = std::move(answer).value();
  // A capability is in use only when both ends set it.
  reply.transport_capabilities &= offer.transport_capabilities;
  FE_RETURN_IF_ERROR(pp::check_reply(reply, describe()));
  FE_RETURN_IF_ERROR(plugin().check_codecs(reply, describe()));
  control->set_chunk_checksums(reply.version >= pp::kChunkChecksumVersion);
  if (reply.version < pp::kSessionFieldsVersion || reply.session == 0) {
    return {StatusCode::FailedPrecondition,
            describe() + " chose protocol version " + std::to_string(reply.version) +
                " without a session; remote nodes need version " +
                std::to_string(pp::kSessionFieldsVersion) + " or later"};
  }
  set_pid(reply.pid);

  // The data connection presents the session token; its HelloReply echoes it.
  FE_ASSIGN_OR_RETURN(std::unique_ptr<pp::Channel> data, open(true));
  Result<pp::HelloReply> attached = exchange_hello(
      *data, hello(pp::ChannelRole::Data, reply.session),
      detail::saturating_add(detail::monotonic_ns(), endpoint_.handshake_timeout_ns), answered);
  if (!attached.ok()) {
    return handshake_failure(attached.status(), answered, "data");
  }
  if (!attached->status.ok()) {
    return {attached->status.code(),
            describe() + " refused the data connection: " + attached->status.message()};
  }
  if (attached->session != reply.session) {
    return {StatusCode::DataLoss, describe() + " answered the data connection for another session"};
  }
  data->set_chunk_checksums(attached->version >= pp::kChunkChecksumVersion);
  serve(std::move(control), std::move(data), reply);
  return {};
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
RemoteConnection::~RemoteConnection() {
  // The heartbeat stops first: nothing may report the planned end as a failure.
  stop_heartbeat();
  // The host ends the session on Shutdown, or when the connections close.
  static_cast<void>(say_shutdown());
  close_channels();
  join_readers();
}

Status RemoteConnection::loss(const std::string& cause) {
  return {StatusCode::Unavailable, describe() + " disconnected: " + cause};
}

}  // namespace fe::remote
