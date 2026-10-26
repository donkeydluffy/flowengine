// A fake plugin host that misbehaves on purpose, for the process plugin tests. It speaks the
// real protocol (src/process_plugin/protocol.h) and serves one node type, fe.bad.forward,
// until it breaks the rule the FE_BAD_HOST_MODE environment variable names:
//   version    answers the handshake with protocol version 99
//   old        answers as a protocol version 1 host (no transport fields), then serves
//   v5         answers as a protocol version 5 host (payloads without chunk checksums), then
//              serves; answers each activation with an output packet that has a payload
//   v6         answers as a protocol version 6 host (no determinism declaration), then serves
//   badsum     answers each activation with a frame whose payload chunk fails its checksum
//   refuse     refuses the handshake with an error status
//   oversized  answers the first activation with a frame larger than the negotiated limit
//   malformed  answers the first activation with a truncated Reply
//   badport    emits on an output port the node type does not have
//   silent     stops answering (and heartbeats) after the handshake
//   deaf       answers until a run starts, then keeps sending Pongs but stops reading
//   exit       exits with code 7 on the first request
//   stray      sends an Emit for its first (non-activation) request before replying
//   hang       never replies to an activation (but keeps answering heartbeats)
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/hooks.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flip_transport.h"
#include "internal/engine_access.h"
#include "internal/packet_codec.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"

namespace pp = fe::process_plugin;

namespace {

fe::NodeDescriptor forward_type() {
  fe::NodeDescriptor d;
  d.type_id = "fe.bad.forward";
  d.version = {1, 0, 0};
  d.inputs.push_back(fe::PortDescriptor::of("in"));
  d.outputs.push_back(fe::PortDescriptor::of("out"));
  // Declared numeric (E6): it reaches the engine only over protocol version 7.
  d.determinism = fe::Determinism::Numeric;
  d.tolerance = {0.25, 0.5};
  return d;
}

// A payload of `size` bytes.
fe::BufferView payload_of(const fe::BufferPool& pool, std::size_t size) {
  auto lease = pool.acquire(size);
  for (std::size_t i = 0; i < size; ++i) {
    lease->data()[i] = static_cast<std::byte>(i & 0xFFU);
  }
  return fe::BufferView(std::move(lease).value().publish());
}

int fail(const char* what) {
  std::fprintf(stderr, "bad_host: %s\n", what);
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  const char* raw_mode = std::getenv("FE_BAD_HOST_MODE");  // NOLINT(concurrency-mt-unsafe)
  const std::string mode = raw_mode != nullptr ? raw_mode : "";
  std::string endpoint;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--connect") {  // NOLINT(*-pointer-arithmetic)
      endpoint = argv[i + 1];                        // NOLINT(*-pointer-arithmetic)
    }
  }
  auto stream = fe::platform::ipc_connect(endpoint);
  if (!stream.ok()) {
    return fail("cannot connect");
  }
  auto pool = fe::detail::restore_pool("bad_host", fe::RuntimeHooks{});
  if (!pool.ok()) {
    return fail("no pool");
  }
  auto transport = std::make_unique<fe::platform::IpcStream>(std::move(stream).value());
  fe_test::FlippingTransport* flipper = nullptr;
  std::unique_ptr<fe::platform::Transport> wire = std::move(transport);
  if (mode == "badsum") {
    auto flipping = std::make_unique<fe_test::FlippingTransport>(std::move(wire));
    flipper = flipping.get();
    wire = std::move(flipping);
  }
  pp::Channel channel(std::move(wire), 1U << 16U, nullptr);
  auto hello = channel.receive(pp::FrameLimits{}, *pool);
  if (!hello.ok()) {
    return fail("no hello");
  }
  if (mode == "old") {
    // A version 1 host refuses an engine that does not speak version 1.
    pp::Hello asked;
    fe::detail::ByteReader in = hello->reader();
    if (!pp::get_hello(in, asked) || asked.min_version > 1) {
      return fail("the engine does not speak protocol version 1");
    }
  }
  pp::HelloReply reply;
  if (mode == "refuse") {
    reply.status = fe::Status(fe::StatusCode::PermissionDenied, "bad_host refuses to serve");
  } else {
    reply.version = mode == "version" ? 99
                    : mode == "old"   ? 1
                    : mode == "v5"    ? 5
                    : mode == "v6"    ? 6
                                      : pp::kProtocolVersion;
    reply.pid = fe::platform::current_process_id();
    reply.capabilities = {"cancel"};
    reply.name = "fe.bad";
    reply.version_text = "0.0.1";
    reply.types.push_back(pp::RemoteType{forward_type(), false});
  }
  pp::Outgoing answer;
  answer.type = pp::MessageType::HelloReply;
  pp::put_hello_reply(answer.head, reply);
  if (!channel.send(answer).ok()) {
    return fail("cannot answer");
  }
  // Like the real host: payloads travel as checksummed chunks from version 6.
  channel.set_chunk_checksums(reply.version >= pp::kChunkChecksumVersion);
  if (mode == "silent") {
    // Never answers; ends when the engine kills it.
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(1));
    }
  }
  pp::FrameLimits limits;
  limits.max_head = std::size_t{64} << 20U;
  limits.max_payload = std::uint64_t{64} << 20U;
  for (;;) {
    auto message = channel.receive(limits, *pool);
    if (!message.ok()) {
      return 0;
    }
    if (message->type == pp::MessageType::Ping) {
      pp::Outgoing pong;
      pong.type = pp::MessageType::Pong;
      static_cast<void>(channel.send(pong));
      continue;
    }
    if (message->type != pp::MessageType::Request) {
      continue;
    }
    fe::detail::ByteReader in = message->reader();
    std::uint16_t kind = 0;
    in.get(kind);
    const bool activation = kind == static_cast<std::uint16_t>(pp::CallKind::Process);
    if (mode == "deaf" && kind == static_cast<std::uint16_t>(pp::CallKind::Start)) {
      pp::Outgoing started;
      started.type = pp::MessageType::Reply;
      started.call = message->call;
      pp::put_status(started.head, fe::Status());
      static_cast<void>(channel.send(started));
      // Heartbeats keep coming; nothing is read any more. Ends with the engine.
      for (;;) {
        pp::Outgoing pong;
        pong.type = pp::MessageType::Pong;
        if (!channel.send(pong).ok()) {
          return 0;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    }
    if (mode == "stray") {
      pp::Outgoing emit;
      emit.type = pp::MessageType::Emit;
      emit.call = message->call;
      emit.head.put(std::uint64_t{0});
      pp::put_packet(emit, fe::Packet());
      static_cast<void>(channel.send(emit));
    }
    if (activation && mode == "hang") {
      continue;
    }
    if (mode == "exit") {
      std::_Exit(7);
    }
    if (activation && mode == "oversized") {
      // A Log of 1 MiB: beyond the limit the tests negotiate (64 KiB).
      pp::Outgoing big;
      big.type = pp::MessageType::Log;
      big.call = message->call;
      big.head.put(std::uint8_t{2});
      big.head.put_text(std::string("bad_host"));
      big.head.put_text(std::string(std::size_t{1} << 20U, 'x'));
      static_cast<void>(channel.send(big));
      std::this_thread::sleep_for(std::chrono::seconds(30));
      return 0;
    }
    if (activation && mode == "malformed") {
      // A Reply whose status field is cut short.
      pp::Outgoing bad;
      bad.type = pp::MessageType::Reply;
      bad.call = message->call;
      bad.head.put(std::uint8_t{1});
      static_cast<void>(channel.send(bad));
      std::this_thread::sleep_for(std::chrono::seconds(30));
      return 0;
    }
    if (activation && mode == "badport") {
      pp::Outgoing emit;
      emit.type = pp::MessageType::Emit;
      emit.call = message->call;
      emit.head.put(std::uint64_t{5});
      pp::put_packet(emit, fe::Packet());
      static_cast<void>(channel.send(emit));
    }
    if (activation && mode == "badsum") {
      // A Log frame (never routed: the frame fails before its type matters) with a payload.
      pp::Outgoing bad;
      bad.type = pp::MessageType::Log;
      bad.call = message->call;
      bad.payloads.push_back(payload_of(*pool, std::size_t{32} << 10U));
      flipper->arm();
      static_cast<void>(channel.send(bad));
      std::this_thread::sleep_for(std::chrono::seconds(30));
      return 0;
    }
    if (activation && mode == "v5") {
      fe::Packet packet;
      static_cast<void>(packet.add_payload(payload_of(*pool, std::size_t{20} << 10U)));
      pp::Outgoing emit;
      emit.type = pp::MessageType::Emit;
      emit.call = message->call;
      emit.head.put(std::uint64_t{0});
      pp::put_packet(emit, packet);
      static_cast<void>(channel.send(emit));
    }
    pp::Outgoing ok;
    ok.type = pp::MessageType::Reply;
    ok.call = message->call;
    pp::put_status(ok.head, fe::Status());
    static_cast<void>(channel.send(ok));
  }
}
