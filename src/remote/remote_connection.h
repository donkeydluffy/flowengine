// The engine side of a remote node session (C2, FR-REMOTE-001/002): two TCP connections to
// a remote host at an explicit endpoint, a control and a data connection bound by the session
// token of the handshake, both with the frame format of the process plugin protocol.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "flowengine/status.h"

#include "process_plugin/protocol.h"
#include "process_plugin/session.h"

namespace fe::remote {

// Where and how to connect.
struct Endpoint {
  // As the caller wrote it ("10.0.0.5:7000").
  std::string text;
  std::string host;
  std::uint16_t port = 0;
  std::int64_t connect_timeout_ns = 0;
  std::int64_t handshake_timeout_ns = 0;
};

class RemoteConnection final : public process_plugin::Connection {
 public:
  // `resume`: the token of the session to resume (0 = a new session).
  RemoteConnection(process_plugin::Plugin& plugin, std::uint32_t generation, Endpoint endpoint,
                   std::uint64_t resume)
      : Connection(plugin, generation), endpoint_(std::move(endpoint)), resume_(resume) {}
  RemoteConnection(const RemoteConnection&) = delete;
  RemoteConnection& operator=(const RemoteConnection&) = delete;
  RemoteConnection(RemoteConnection&&) = delete;
  RemoteConnection& operator=(RemoteConnection&&) = delete;
  // Asks a live host to end the session and joins the threads.
  ~RemoteConnection() override;

  // Connects the control connection, runs the handshake (presenting the token of the session
  // to resume, if any: the host answers with the same token when it resumes it, with a new
  // one for a new session), then connects the data connection with the session token.
  Status start(process_plugin::HelloReply& reply) override;
  std::string describe() const override;
  const char* dropped() const noexcept override { return "disconnected"; }

  // Plugin::Launcher of a remote peer.
  static process_plugin::Plugin::Launcher launcher(Endpoint endpoint);

 protected:
  Status loss(const std::string& cause) override;

 private:
  // A connected channel to the endpoint, counting into the control or the data counters of
  // the plugin.
  Result<std::unique_ptr<process_plugin::Channel>> open(bool data);
  process_plugin::Hello hello(process_plugin::ChannelRole role, std::uint64_t session) const;
  // The status of a failed handshake on the `role` connection.
  Status handshake_failure(const Status& read, bool answered, const char* role) const;

  const Endpoint endpoint_;
  const std::uint64_t resume_;
};

}  // namespace fe::remote
