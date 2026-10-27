// The remote host's listener: loads the plugin once, accepts connections, reads each one's
// Hello and starts a session (control connection), hands a data connection to the session
// whose token it presents, hands a control connection that presents a live session's token to
// that session (the engine resumes it), and refuses everything else with a HelloReply that
// says why. Sessions run on their own threads with the plugin host's code
// (process_plugin::RemoteSession), at most --max-concurrent-sessions at once.
#include "remote/remote_host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/hooks.h"
#include "flowengine/node_registry.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/endpoint.h"
#include "internal/engine_access.h"
#include "platform/process.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "process_plugin/host.h"
#include "process_plugin/protocol.h"

namespace fe::remote {
namespace {

namespace pp = process_plugin;

constexpr std::int64_t kAcceptSliceNs = 100'000'000;
// A connection must send its Hello this long after it was accepted.
constexpr std::int64_t kHelloTimeoutNs = 10'000'000'000;
// A session's data connection must follow its HelloReply within this.
constexpr std::int64_t kAttachTimeoutNs = 10'000'000'000;
// Plugin code must return this long after its session ended.
constexpr std::int64_t kStuckTimeoutNs = 10'000'000'000;
constexpr std::size_t kHandshakeChunk = std::size_t{1} << 16U;
// Connections whose Hello is awaited at once; more are closed at once.
constexpr std::size_t kMaxPendingHellos = 16;

struct Arguments {
  std::string listen;
  std::string plugin;
  // Checks of the plugin library (PluginLoaderOptions; FR-SEC-005).
  std::vector<std::string> plugin_sha256;
  bool require_signature = false;
  std::string plugin_requirement;
  bool trusted_network = false;
  // 0 = serve until killed.
  std::uint64_t max_sessions = 0;
  // Limits (docs/remote-nodes.md, FR-SEC-009). Per host:
  std::uint64_t max_concurrent = 1;
  std::uint64_t max_memory_bytes = 0;
  std::uint64_t max_cpu_seconds = 0;
  std::uint64_t max_open_files = 0;
  std::uint64_t max_file_bytes = 0;
  // Per session:
  std::uint64_t resume_window_ms = 30'000;
  std::uint64_t bandwidth = 0;
  std::uint64_t max_call_ms = 0;
  std::uint64_t idle_timeout_ms = 0;
  // The newest protocol version to speak; older engines are served as before.
  std::uint64_t max_protocol_version = pp::kProtocolVersion;
};

int usage(const std::string& problem) {
  pp::say(problem);
  std::fputs(
      "usage: flowengine-remote-host --listen <host>:<port> --plugin <library>\n"
      "         [--trusted-network] [--max-sessions <n>] [--max-concurrent-sessions <n>]\n"
      "         [--max-memory <bytes>] [--max-cpu-seconds <s>] [--max-open-files <n>]\n"
      "         [--max-file-bytes <bytes>] [--resume-window-ms <ms>]\n"
      "         [--max-bandwidth <bytes/s>] [--max-call-ms <ms>] [--idle-timeout-ms <ms>]\n"
      "         [--plugin-sha256 <digest>]... [--require-signed-plugin]\n"
      "         [--plugin-requirement <text>] [--max-protocol-version <n>]\n"
      "Serves the node types of a plugin library to FlowEngine engines that connect to it\n"
      "(remote nodes). Port 0 picks a free port. A non-loopback address needs\n"
      "--trusted-network: connections are not encrypted (use a gateway such as WireGuard or\n"
      "stunnel across untrusted networks).\n"
      "--plugin-sha256 pins the library by its SHA-256 (64 hex digits). --require-signed-plugin\n"
      "needs a valid code signature (macOS, Windows; Linux has none); --plugin-requirement\n"
      "(implies it) is what the signature must meet: macOS a code requirement, Windows the\n"
      "signer certificate's SHA-256. --max-protocol-version pins the newest protocol version\n"
      "the host speaks (3 or later; default the newest): 5 serves engines without the chunk\n"
      "checksums of version 6, 6 without the determinism declarations of version 7.\n",
      stderr);
  return pp::kExitProtocol;
}

// The numeric options and where they go.
struct NumberOption {
  std::string_view name;
  std::uint64_t Arguments::* field;
  // Smallest value allowed.
  std::uint64_t min;
};

constexpr std::array<NumberOption, 11> kNumbers = {{
    {"--max-sessions", &Arguments::max_sessions, 0},
    {"--max-concurrent-sessions", &Arguments::max_concurrent, 1},
    {"--max-memory", &Arguments::max_memory_bytes, 0},
    {"--max-cpu-seconds", &Arguments::max_cpu_seconds, 0},
    {"--max-open-files", &Arguments::max_open_files, 0},
    {"--max-file-bytes", &Arguments::max_file_bytes, 0},
    {"--resume-window-ms", &Arguments::resume_window_ms, 0},
    {"--max-bandwidth", &Arguments::bandwidth, 0},
    {"--max-call-ms", &Arguments::max_call_ms, 0},
    {"--idle-timeout-ms", &Arguments::idle_timeout_ms, 0},
    {"--max-protocol-version", &Arguments::max_protocol_version, pp::kSessionFieldsVersion},
}};

// The options that take a text and where it goes.
struct TextOption {
  std::string_view name;
  std::string Arguments::* field;
};

constexpr std::array<TextOption, 3> kTexts = {{
    {"--listen", &Arguments::listen},
    {"--plugin", &Arguments::plugin},
    {"--plugin-requirement", &Arguments::plugin_requirement},
}};

template <typename Option, std::size_t N>
const Option* find_option(const std::array<Option, N>& options, std::string_view word) {
  for (const Option& option : options) {
    if (word == option.name) {
      return &option;
    }
  }
  return nullptr;
}

// --plugin-sha256 values: 64 hex digits each.
bool valid_digests(const std::vector<std::string>& digests, std::string& problem) {
  for (const std::string& digest : digests) {
    if (digest.size() != 64 ||
        digest.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
      problem = "--plugin-sha256 '" + digest + "' is not 64 hex digits";
      return false;
    }
  }
  return true;
}

bool parse(int argc, char** argv, Arguments& out, std::string& problem) {
  for (int i = 1; i < argc; ++i) {
    const std::string_view word = argv[i];  // NOLINT(*-pointer-arithmetic)
    const bool has_value = i + 1 < argc;
    const NumberOption* number = find_option(kNumbers, word);
    const TextOption* text = find_option(kTexts, word);
    if (word == "--trusted-network") {
      out.trusted_network = true;
    } else if (word == "--require-signed-plugin") {
      out.require_signature = true;
    } else if (text != nullptr && has_value) {
      out.*(text->field) = argv[++i];  // NOLINT(*-pointer-arithmetic)
    } else if (word == "--plugin-sha256" && has_value) {
      out.plugin_sha256.emplace_back(argv[++i]);  // NOLINT(*-pointer-arithmetic)
    } else if (number != nullptr && has_value) {
      const std::string value = argv[++i];  // NOLINT(*-pointer-arithmetic)
      if (value.empty() || value.size() > 15 ||
          value.find_first_not_of("0123456789") != std::string::npos ||
          std::stoull(value) < number->min) {
        problem = std::string(number->name) + " must be a number of at least " +
                  std::to_string(number->min);
        return false;
      }
      out.*(number->field) = std::stoull(value);
    } else {
      problem = "unknown or incomplete option '" + std::string(word) + "'";
      return false;
    }
  }
  if (out.listen.empty() || out.plugin.empty()) {
    problem = "--listen and --plugin are required";
    return false;
  }
  return valid_digests(out.plugin_sha256, problem);
}

// Why a session ended, for the log.
const char* ending(int code) noexcept {
  switch (code) {
    case pp::kExitShutdown:
      return "the engine shut it down";
    case pp::kExitHeartbeat:
      return "the engine missed its heartbeats";
    case pp::kSessionIdle:
      return "it was idle longer than --idle-timeout-ms";
    case pp::kExitHandshake:
      return "the handshake failed";
    case pp::kExitProtocol:
      return "the engine broke the protocol";
    default:
      return "the connection was lost";
  }
}

// A non-zero random session token. It binds a data connection to its control connection; it
// is not a credential (the network is trusted, docs/remote-nodes.md).
std::uint64_t new_token() {
  std::random_device device;
  std::uint64_t token = 0;
  while (token == 0) {
    token = (static_cast<std::uint64_t>(device()) << 32U) ^ device();
  }
  return token;
}

class Server {
 public:
  explicit Server(Arguments arguments) : arguments_(std::move(arguments)) {}
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  Server(Server&&) = delete;
  Server& operator=(Server&&) = delete;
  ~Server() {
    {
      const std::scoped_lock lock(stop_mutex_);
      stopping_ = true;
    }
    stop_cv_.notify_all();
    join_hellos(true);
    const std::scoped_lock lock(mutex_);
    reap(true);
  }

  int run();

 private:
  // A connection whose Hello is read on its own thread, so a silent one never delays others
  // (a session's data connection above all).
  struct PendingHello {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  // A session and its thread.
  struct Slot {
    std::uint64_t token = 0;
    std::string peer;
    std::shared_ptr<pp::RemoteSession> session;
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  // Applies the per-host limits and loads the plugin; exit code 2 when either fails.
  bool prepare();
  // Reads the Hello of an accepted connection (on its thread) and acts on it.
  void handle(platform::TcpStream stream);
  // With mutex_ held: starts a session (taking `channel`), sets `target` to the session a
  // data connection belongs to or a control connection resumes (`resume`), or says why the
  // connection is refused.
  Status dispatch(std::unique_ptr<pp::Channel>& channel, const pp::Hello& hello,
                  const std::string& peer, std::shared_ptr<pp::RemoteSession>& target,
                  bool& resume);
  // With mutex_ held: the live session with `token`, or null.
  Slot* find(std::uint64_t token);
  // Joins the Hello threads that finished (or, with `all`, every one).
  void join_hellos(bool all) noexcept;
  // With mutex_ held: joins the sessions that ended (or, with `all`, ends and joins every
  // one).
  void reap(bool all) noexcept;
  static void refuse(pp::Channel& channel, const Status& why);

  const Arguments arguments_;
  BufferPool pool_;
  // The plugin, loaded once for every session (a library serves one loader at a time).
  NodeRegistry registry_;
  std::unique_ptr<PluginLoader> loader_;
  PluginInfo plugin_;
  std::vector<std::string> host_limits_;
  std::vector<std::string> host_limits_unsupported_;
  // Only the accept thread touches it.
  std::vector<PendingHello> hellos_;
  // Wakes the Hello timers when the host stops.
  std::mutex stop_mutex_;
  std::condition_variable stop_cv_;
  bool stopping_ = false;
  // Guards the session fields below.
  std::mutex mutex_;
  std::vector<Slot> slots_;
  std::uint64_t sessions_started_ = 0;
  std::uint64_t sessions_ended_ = 0;
};

bool Server::prepare() {
  // Per host (every session shares the process): memory, CPU time, open files and file size.
  // Processes and CPU bandwidth are the operator's (a cgroup the host runs in).
  if (arguments_.max_memory_bytes != 0 || arguments_.max_cpu_seconds != 0 ||
      arguments_.max_open_files != 0 || arguments_.max_file_bytes != 0) {
    platform::ProcessLimits limits;
    limits.memory_bytes = arguments_.max_memory_bytes;
    limits.cpu_time_ns = arguments_.max_cpu_seconds * 1'000'000'000ULL;
    limits.open_files = arguments_.max_open_files;
    limits.file_bytes = arguments_.max_file_bytes;
    const platform::LimitReport report = platform::apply_limits_to_self(limits);
    for (const std::string& line : report.applied) {
      host_limits_.push_back(line + " (per host, all sessions)");
    }
    for (const std::string& line : report.unsupported) {
      pp::say("limit not applied: " + line);
      host_limits_unsupported_.push_back(line + " (per host)");
    }
  }
  host_limits_.push_back("sessions: at most " + std::to_string(arguments_.max_concurrent) +
                         " at once (per host)");
  PluginLoaderOptions options;
  if (!arguments_.plugin_sha256.empty()) {
    options.sha256_allowlist = arguments_.plugin_sha256;
  }
  options.require_signature = arguments_.require_signature;
  options.signature_requirement = arguments_.plugin_requirement;
  loader_ = std::make_unique<PluginLoader>(registry_, std::move(options));
  Result<PluginInfo> loaded = loader_->load(arguments_.plugin);
  if (!loaded.ok()) {
    pp::say("cannot load plugin '" + arguments_.plugin + "': " + loaded.status().to_string());
    return false;
  }
  plugin_ = std::move(loaded).value();
  return true;
}

int Server::run() {
  std::string host;
  std::uint16_t port = 0;
  Status valid = detail::split_endpoint(arguments_.listen, true, host, port);
  if (valid.ok() && !arguments_.trusted_network && !detail::is_loopback_host(host)) {
    valid = Status(StatusCode::PermissionDenied,
                   "'" + arguments_.listen +
                       "' is not a loopback address: connections are not encrypted, so "
                       "listening on it needs --trusted-network (a trusted network or a gateway)");
  }
  if (!valid.ok()) {
    pp::say(valid.to_string());
    return pp::kExitProtocol;
  }
  if (!prepare()) {
    return pp::kExitProtocol;
  }
  Status started = platform::init_sockets();
  Result<BufferPool> pool = detail::restore_pool("remote_host_hello", RuntimeHooks{});
  if (started.ok() && !pool.ok()) {
    started = pool.status();
  }
  Result<platform::TcpListener> listener = started.ok()
                                               ? platform::TcpListener::listen(host, port, 8)
                                               : Result<platform::TcpListener>(started);
  if (!listener.ok()) {
    pp::say("cannot listen on '" + arguments_.listen + "': " + listener.status().to_string());
    return pp::kExitProtocol;
  }
  pool_ = std::move(pool).value();
  const std::string bound = (host.find(':') != std::string::npos ? "[" + host + "]" : host) + ":" +
                            std::to_string(listener->port());
  std::fputs((std::string(pp::g_host_program) + ": listening on " + bound + "\n").c_str(), stdout);
  std::fflush(stdout);
  for (;;) {
    join_hellos(false);
    {
      const std::scoped_lock lock(mutex_);
      reap(false);
      if (arguments_.max_sessions != 0 && sessions_ended_ >= arguments_.max_sessions) {
        return pp::kExitShutdown;
      }
    }
    Result<platform::TcpStream> accepted = listener->accept(kAcceptSliceNs);
    if (accepted.ok()) {
      if (hellos_.size() >= kMaxPendingHellos) {
        pp::say("closed a connection from " + accepted->peer() + ": too many pending handshakes");
        continue;
      }
      auto done = std::make_shared<std::atomic<bool>>(false);
      // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates.
      std::thread thread([this, done, stream = std::move(accepted).value()]() mutable {
        handle(std::move(stream));
        done->store(true);
      });
      hellos_.push_back(PendingHello{std::move(thread), std::move(done)});
    } else if (accepted.status().code() != StatusCode::DeadlineExceeded) {
      pp::say("accept failed: " + accepted.status().to_string());
    }
  }
}

void Server::refuse(pp::Channel& channel, const Status& why) {
  pp::HelloReply reply;
  reply.status = why;
  pp::Outgoing message;
  message.type = pp::MessageType::HelloReply;
  pp::put_hello_reply(message.head, reply);
  static_cast<void>(channel.send(message));
}

void Server::handle(platform::TcpStream stream) {
  const std::string peer = stream.peer();
  auto channel = std::make_unique<pp::Channel>(
      std::make_unique<platform::TcpTransport>(std::move(stream)), kHandshakeChunk, nullptr);
  // The Hello must arrive in time, and the host may be stopping: a connection that sends
  // nothing holds only this thread, and not for long.
  bool done = false;
  std::thread timer([&] {
    std::unique_lock lock(stop_mutex_);
    static_cast<void>(stop_cv_.wait_for(lock, std::chrono::nanoseconds(kHelloTimeoutNs),
                                        [&] { return done || stopping_; }));
    if (!done) {
      channel->shutdown();
    }
  });
  pp::FrameLimits limits;
  limits.max_head = pp::kHandshakeMaxHead;
  Result<pp::Incoming> message = channel->receive(limits, pool_);
  {
    const std::scoped_lock lock(stop_mutex_);
    done = true;
  }
  stop_cv_.notify_all();
  timer.join();
  pp::Hello hello;
  if (!message.ok()) {
    pp::say("no Hello from " + peer + ": " + message.status().to_string());
    return;
  }
  detail::ByteReader in = message->reader();
  if (message->type != pp::MessageType::Hello || !pp::get_hello(in, hello)) {
    pp::say("malformed Hello from " + peer);
    refuse(*channel, Status(StatusCode::DataLoss, "expected a Hello message"));
    return;
  }
  if (hello.max_version < pp::kSessionFieldsVersion) {
    refuse(*channel, failed_precondition_error("a remote host needs protocol version " +
                                               std::to_string(pp::kSessionFieldsVersion) +
                                               " or later; the engine speaks up to " +
                                               std::to_string(hello.max_version)));
    return;
  }
  // Socket writes happen without the lock: a peer that does not read holds only its thread.
  std::shared_ptr<pp::RemoteSession> target;
  bool resume = false;
  Status refusal;
  {
    const std::scoped_lock lock(mutex_);
    refusal = dispatch(channel, hello, peer, target, resume);
  }
  if (target != nullptr && !resume) {
    refusal = target->attach(channel, hello);
  } else if (target != nullptr) {
    refusal = target->resume(channel, hello);
    if (refusal.ok()) {
      pp::say("session from " + peer + " is resuming");
    } else if (refusal.code() == StatusCode::FailedPrecondition) {
      // The session ended after dispatch() found it, or it keeps no resume window and its
      // thread has not seen the lost connections yet. The engine left it: it ends now, and
      // the engine gets a new session as if it had ended already.
      target->end();
      target = nullptr;
      const std::scoped_lock lock(mutex_);
      refusal = dispatch(channel, hello, peer, target, resume);
    }
  }
  if (!refusal.ok() && channel != nullptr) {
    pp::say("refused a " +
            std::string(hello.channel == pp::ChannelRole::Data ? "data" : "control") +
            " connection from " + peer + ": " + refusal.message());
    refuse(*channel, refusal);
  }
}

Server::Slot* Server::find(std::uint64_t token) {
  for (Slot& slot : slots_) {
    if (slot.token == token && !slot.done->load()) {
      return &slot;
    }
  }
  return nullptr;
}

Status Server::dispatch(std::unique_ptr<pp::Channel>& channel, const pp::Hello& hello,
                        const std::string& peer, std::shared_ptr<pp::RemoteSession>& target,
                        bool& resume) {
  if (hello.channel == pp::ChannelRole::Data) {
    const Slot* slot = hello.session != 0 ? find(hello.session) : nullptr;
    if (slot == nullptr) {
      return failed_precondition_error("no session with that token");
    }
    target = slot->session;
    return {};
  }
  reap(false);
  if (hello.session != 0) {
    // The engine reconnects: the session resumes if it is still here. Otherwise (the host
    // restarted, or the resume window passed) it gets a new session, with a new token.
    // A session that ended (its thread may still be returning) is not resumed.
    const Slot* slot = find(hello.session);
    if (slot != nullptr && !slot->session->ended()) {
      target = slot->session;
      resume = true;
      return {};
    }
  }
  if (arguments_.max_sessions != 0 && sessions_started_ >= arguments_.max_sessions) {
    return {StatusCode::Unavailable, "the remote host ends after its " +
                                         std::to_string(arguments_.max_sessions) +
                                         " session(s) (--max-sessions) and serves no new one"};
  }
  // Sessions that ended count no more, while their plugin code returns.
  std::string peers;
  std::size_t live = 0;
  for (const Slot& slot : slots_) {
    if (!slot.session->ended()) {
      peers += (peers.empty() ? "" : ", ") + slot.peer;
      ++live;
    }
  }
  if (live >= arguments_.max_concurrent) {
    return {StatusCode::Unavailable,
            "the remote host serves at most " + std::to_string(arguments_.max_concurrent) +
                " engine session(s) at once (--max-concurrent-sessions), all in use (" + peers +
                ")"};
  }
  pp::RemoteSessionSetup setup;
  setup.registry = &registry_;
  setup.plugin = plugin_;
  setup.session = new_token();
  while (find(setup.session) != nullptr) {
    setup.session = new_token();
  }
  setup.attach_timeout_ns = kAttachTimeoutNs;
  setup.stuck_timeout_ns = kStuckTimeoutNs;
  setup.resume_window_ns = static_cast<std::int64_t>(arguments_.resume_window_ms) * 1'000'000;
  setup.bandwidth_bytes_per_s = arguments_.bandwidth;
  setup.max_call_ns = static_cast<std::int64_t>(arguments_.max_call_ms) * 1'000'000;
  setup.idle_timeout_ns = static_cast<std::int64_t>(arguments_.idle_timeout_ms) * 1'000'000;
  setup.max_protocol_version = static_cast<std::uint32_t>(
      std::min<std::uint64_t>(arguments_.max_protocol_version, pp::kProtocolVersion));
  setup.host_limits = host_limits_;
  setup.host_limits_unsupported = host_limits_unsupported_;
  Slot slot;
  slot.token = setup.session;
  slot.peer = peer;
  slot.session = std::make_shared<pp::RemoteSession>(std::move(setup));
  slot.done = std::make_shared<std::atomic<bool>>(false);
  ++sessions_started_;
  pp::say("session from " + peer + " started");
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  auto serve = [session = slot.session, done = slot.done, peer, hello,
                control = std::move(channel)]() mutable {
    const int code = session->run(std::move(control), hello);
    pp::say("session from " + peer + " ended: " + ending(code));
    done->store(true);
  };
  slot.thread = std::thread(std::move(serve));
  slots_.push_back(std::move(slot));
  return {};
}

void Server::join_hellos(bool all) noexcept {
  for (auto it = hellos_.begin(); it != hellos_.end();) {
    if (all || it->done->load()) {
      it->thread.join();
      it = hellos_.erase(it);
    } else {
      ++it;
    }
  }
}

void Server::reap(bool all) noexcept {
  for (auto it = slots_.begin(); it != slots_.end();) {
    if (!all && !it->done->load()) {
      ++it;
      continue;
    }
    it->session->end();
    if (it->thread.joinable()) {
      it->thread.join();
    }
    it = slots_.erase(it);
    ++sessions_ended_;
  }
}

}  // namespace

int run_remote_host(int argc, char** argv) {
  pp::g_host_program = "flowengine-remote-host";
  Arguments arguments;
  std::string problem;
  if (!parse(argc, argv, arguments, problem)) {
    return usage(problem);
  }
  Server server(std::move(arguments));
  return server.run();
}

}  // namespace fe::remote
