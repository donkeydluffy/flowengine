#include "process_plugin/shm_link.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"
#include "internal/shared_memory.h"
#include "platform/shm.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"

namespace fe::process_plugin {
namespace {

using detail::ByteReader;

// A borrowed buffer's key (its buffer_id()): segment << kKeyShift | block offset.
constexpr unsigned kKeyShift = 40;
constexpr std::uint64_t kMaxKeyBlock = (std::uint64_t{1} << kKeyShift) - 1;
constexpr std::uint32_t kMaxKeySegment = (1U << (64U - kKeyShift)) - 1;
// Segments one connection may attach (a bound on the host's mappings).
constexpr std::size_t kMaxAttached = 4096;
// References per ShmRelease frame (12 bytes each: far inside any message limit).
constexpr std::size_t kMaxReleasesPerFrame = 256;

struct Counters {
  std::atomic<std::uint64_t> shared_sent{0};
  std::atomic<std::uint64_t> shared_sent_bytes{0};
  std::atomic<std::uint64_t> returned{0};
  std::atomic<std::uint64_t> released{0};
  std::atomic<std::uint64_t> reclaimed{0};
  std::atomic<std::uint64_t> withdrawn{0};
  std::atomic<std::uint64_t> attached{0};
  std::atomic<std::uint64_t> refused{0};
  std::atomic<std::uint64_t> borrowed{0};
  std::atomic<std::uint64_t> detached{0};
};

Counters& counters() noexcept {
  static Counters instance;
  return instance;
}

Status violation(const std::string& what) {
  return {StatusCode::DataLoss, "plugin host protocol violation: " + what};
}

bool keyable(std::uint32_t segment, std::uint64_t block) noexcept {
  return segment != 0 && segment <= kMaxKeySegment && block <= kMaxKeyBlock;
}

std::uint64_t key_of(std::uint32_t segment, std::uint64_t block) noexcept {
  return (std::uint64_t{segment} << kKeyShift) | block;
}

std::uintptr_t address(const std::byte* pointer) noexcept {
  return reinterpret_cast<std::uintptr_t>(pointer);  // NOLINT(*-reinterpret-cast)
}

// ---- Owner (engine) ----

class OwnerLink final : public SharedPayloads {
 public:
  OwnerLink() = default;
  OwnerLink(const OwnerLink&) = delete;
  OwnerLink& operator=(const OwnerLink&) = delete;
  OwnerLink(OwnerLink&&) = delete;
  OwnerLink& operator=(OwnerLink&&) = delete;
  ~OwnerLink() override { OwnerLink::close(); }

  void start(Channel& /*channel*/) override {}

  void plan(const Outgoing& message, std::vector<PayloadLocation>& places,
            std::vector<Outgoing>& before) override {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return;
    }
    retire(before);
    bool any = false;
    places.assign(message.payloads.size(), PayloadLocation{});
    for (std::size_t i = 0; i < message.payloads.size(); ++i) {
      const BufferView& view = message.payloads[i];
      detail::SharedLocation where;
      if (!detail::locate_shared(view, where) || !keyable(where.segment, where.block) ||
          !attached(where.segment, before)) {
        continue;
      }
      Pin& pin = pins_[{where.segment, where.block}];
      if (pin.count++ == 0) {
        pin.buffer = view.buffer();
      }
      places[i] = {PayloadPlace::SenderSegment, where.segment, where.block, where.offset};
      any = true;
      counters().shared_sent.fetch_add(1, std::memory_order_relaxed);
      counters().shared_sent_bytes.fetch_add(view.length(), std::memory_order_relaxed);
    }
    if (!any) {
      places.clear();
    }
  }

  Status resolve(const PayloadLocation& place, std::uint64_t length, const BufferPool& /*pool*/,
                 BufferHandle& buffer, BufferView& window) override {
    if (place.place != PayloadPlace::ReceiverSegment) {
      return violation("a shared payload in a segment the engine does not share");
    }
    const std::scoped_lock lock(mutex_);
    const auto it = pins_.find({place.segment, place.block});
    if (it == pins_.end() || place.offset < place.block) {
      return violation("a payload sent back from a buffer the host does not hold");
    }
    Result<BufferView> view =
        BufferView::create(it->second.buffer, static_cast<std::size_t>(place.offset - place.block),
                           static_cast<std::size_t>(length));
    if (!view.ok()) {
      return violation("a payload sent back outside of its buffer");
    }
    buffer = it->second.buffer;
    window = std::move(view).value();
    counters().returned.fetch_add(1, std::memory_order_relaxed);
    return {};
  }

  Status control(Channel& /*channel*/, const Incoming& message) override {
    ByteReader in = message.reader();
    if (message.type == MessageType::ShmAttached) {
      std::uint32_t segment = 0;
      bool ok = false;
      if (!in.get(segment) || !get_bool(in, ok) || !in.at_end()) {
        return violation("malformed ShmAttached");
      }
      const std::scoped_lock lock(mutex_);
      const auto it = segments_.find(segment);
      if (it == segments_.end() ||
          (it->second != Attach::Pending && it->second != Attach::Withdrawn)) {
        return violation("ShmAttached for a segment not offered");
      }
      if (it->second == Attach::Withdrawn) {
        segments_.erase(it);  // Its ShmDetach is on the way to the host already.
      } else {
        it->second = ok ? Attach::Ready : Attach::Refused;
      }
      return {};
    }
    if (message.type == MessageType::ShmRelease) {
      return release(in);
    }
    return violation(std::string("unexpected ") + message_type_name(message.type));
  }

  void peer_lost(std::int64_t /*timeout_ns*/) noexcept override {}

  void close() noexcept override {
    std::map<std::pair<std::uint32_t, std::uint64_t>, Pin> pins;
    {
      const std::scoped_lock lock(mutex_);
      closed_ = true;
      pins.swap(pins_);
    }
    // The host is gone or going: what it held returns to the pools now.
    counters().reclaimed.fetch_add(pins.size(), std::memory_order_relaxed);
  }

 private:
  // Offered and not answered yet, attached, refused, or withdrawn before the answer came.
  enum class Attach : std::uint8_t { Pending, Ready, Refused, Withdrawn };

  struct Pin {
    BufferHandle buffer;
    std::uint64_t count = 0;
  };

  // With mutex_ held: whether the host attached `segment`; offers it (in `before`) the first
  // time.
  bool attached(std::uint32_t segment, std::vector<Outgoing>& before) {
    const auto it = segments_.find(segment);
    if (it != segments_.end()) {
      return it->second == Attach::Ready;
    }
    detail::SharedSegmentInfo info;
    if (!detail::shared_segment(segment, info)) {
      return false;
    }
    segments_.emplace(segment, Attach::Pending);
    Outgoing offer;
    offer.type = MessageType::ShmAttach;
    offer.head.put(segment);
    offer.head.put_text(info.name);
    offer.head.put(info.size);
    before.push_back(std::move(offer));
    return false;
  }

  // With mutex_ held: tells the host (in `before`) to unmap the segments it attached whose pool
  // has ended since the last check, so a long-lived host does not keep their memory.
  void retire(std::vector<Outgoing>& before) {
    const std::uint64_t retired = detail::retired_segments();
    if (retired == retired_seen_) {
      return;
    }
    retired_seen_ = retired;
    for (auto it = segments_.begin(); it != segments_.end();) {
      detail::SharedSegmentInfo info;
      if (detail::shared_segment(it->first, info)) {
        ++it;
        continue;
      }
      if (it->second == Attach::Withdrawn) {
        ++it;
        continue;
      }
      if (it->second == Attach::Ready || it->second == Attach::Pending) {
        Outgoing detach;
        detach.type = MessageType::ShmDetach;
        detach.head.put(it->first);
        before.push_back(std::move(detach));
        counters().withdrawn.fetch_add(1, std::memory_order_relaxed);
      }
      if (it->second == Attach::Pending) {
        // The host's ShmAttached is still to come: it is accepted, then forgotten.
        it->second = Attach::Withdrawn;
        ++it;
      } else {
        it = segments_.erase(it);
      }
    }
  }

  Status release(ByteReader& in) {
    std::uint32_t count = 0;
    if (!in.get(count) || count > kMaxReleasesPerFrame) {
      return violation("malformed ShmRelease");
    }
    std::vector<BufferHandle> freed;
    const std::scoped_lock lock(mutex_);
    for (std::uint32_t i = 0; i < count; ++i) {
      std::uint32_t segment = 0;
      std::uint64_t block = 0;
      if (!in.get(segment) || !in.get(block)) {
        return violation("malformed ShmRelease");
      }
      const auto it = pins_.find({segment, block});
      if (it == pins_.end()) {
        return violation("ShmRelease of a buffer the host does not hold");
      }
      if (--it->second.count == 0) {
        freed.push_back(std::move(it->second.buffer));
        pins_.erase(it);
      }
    }
    if (!in.at_end()) {
      return violation("malformed ShmRelease");
    }
    counters().released.fetch_add(count, std::memory_order_relaxed);
    return {};
  }

  std::mutex mutex_;
  bool closed_ = false;
  // detail::retired_segments() at the last retire().
  std::uint64_t retired_seen_ = 0;
  std::map<std::uint32_t, Attach> segments_;
  std::map<std::pair<std::uint32_t, std::uint64_t>, Pin> pins_;
};

// ---- Borrower (plugin host) ----

// What the wrapped buffers need: the mappings their bytes are in and the queue of references
// to give back. Kept alive by the link and by every wrapped buffer (they may outlive the
// connection); deleted with the last of them, which unmaps the segments.
class Borrowed final : public detail::ExternalOwner {
 public:
  Borrowed() = default;
  Borrowed(const Borrowed&) = delete;
  Borrowed& operator=(const Borrowed&) = delete;
  Borrowed(Borrowed&&) = delete;
  Borrowed& operator=(Borrowed&&) = delete;
  ~Borrowed() = default;

  void retain() noexcept { refs_.fetch_add(1, std::memory_order_relaxed); }
  void drop() noexcept {
    if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete this;
    }
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void released(std::uint64_t key) noexcept override {
    {
      const std::scoped_lock lock(mutex_);
      unuse(static_cast<std::uint32_t>(key >> kKeyShift));
      if (!stopped_) {
        queue_.push_back(key);
      }
    }
    wake_.notify_one();
    drop();
  }

  // ShmDetach: the engine's pool of segment `id` ended. Unmapped now, or when the last
  // buffer wrapped from it goes (none should be left: the pool outlived every lease).
  void detach(std::uint32_t id) {
    const std::scoped_lock lock(mutex_);
    const auto it = mappings_.find(id);
    if (it == mappings_.end()) {
      return;  // Refused when it was offered: never mapped.
    }
    if (it->second.live == 0) {
      mappings_.erase(it);
    } else {
      it->second.retired = true;
    }
  }

  // Sends the queued references on `channel` until stop().
  void flush(Channel& channel) {
    std::vector<std::uint64_t> keys;
    for (;;) {
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return stopped_ || !queue_.empty(); });
        if (stopped_) {
          return;
        }
        keys.swap(queue_);
      }
      for (std::size_t first = 0; first < keys.size(); first += kMaxReleasesPerFrame) {
        const std::size_t count = std::min(kMaxReleasesPerFrame, keys.size() - first);
        Outgoing message;
        message.type = MessageType::ShmRelease;
        message.head.put(static_cast<std::uint32_t>(count));
        for (std::size_t i = first; i < first + count; ++i) {
          message.head.put(static_cast<std::uint32_t>(keys[i] >> kKeyShift));
          message.head.put(keys[i] & kMaxKeyBlock);
        }
        if (!channel.send(message).ok()) {
          return;  // The connection is gone: the engine dropped every reference already.
        }
      }
      keys.clear();
    }
  }

  void stop() noexcept {
    {
      const std::scoped_lock lock(mutex_);
      stopped_ = true;
      queue_.clear();
    }
    wake_.notify_all();
  }

  // The reader thread: maps segment `id` (ShmAttach). False when it cannot (the payloads of
  // that segment stay copied); DataLoss for an offer that breaks the protocol.
  Result<bool> attach(std::uint32_t id, const std::string& name, std::uint64_t size) {
    {
      const std::scoped_lock lock(mutex_);
      if (id == 0 || id > kMaxKeySegment || mappings_.count(id) != 0) {
        return violation("ShmAttach of segment " + std::to_string(id));
      }
      if (mappings_.size() >= kMaxAttached || size > SIZE_MAX) {
        return false;
      }
    }
    Result<platform::SharedMapping> mapped =
        platform::SharedMapping::open(name, static_cast<std::size_t>(size));
    if (!mapped.ok()) {
      return false;
    }
    const std::scoped_lock lock(mutex_);
    mappings_.emplace(id, Mapped{std::move(mapped).value()});
    if (owner_name_.empty()) {
      owner_name_ = name;
    }
    return true;
  }

  // Wraps the bytes of a SenderSegment location.
  Status borrow(const PayloadLocation& place, std::uint64_t length, const BufferPool& pool,
                BufferHandle& buffer) {
    const std::byte* data = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      const auto it = mappings_.find(place.segment);
      const std::uint64_t size = it != mappings_.end() ? it->second.mapping.size() : 0;
      if (it == mappings_.end() || !keyable(place.segment, place.block) ||
          place.block > place.offset || place.offset > size || length > size - place.offset) {
        return violation("a shared payload outside of an attached segment");
      }
      data = it->second.mapping.data() + place.offset;
      ++it->second.live;
    }
    retain();
    Result<BufferHandle> wrapped = detail::adopt_external(
        pool, data, static_cast<std::size_t>(length), *this, key_of(place.segment, place.block));
    if (!wrapped.ok()) {
      {
        const std::scoped_lock lock(mutex_);
        unuse(place.segment);
      }
      drop();
      return wrapped.status();
    }
    buffer = std::move(wrapped).value();
    counters().borrowed.fetch_add(1, std::memory_order_relaxed);
    return {};
  }

  // Where `view` lies when it is in a borrowed buffer: a ReceiverSegment location.
  bool locate(const BufferView& view, PayloadLocation& place) {
    const BufferHandle& buffer = view.buffer();
    if (!buffer.valid() || buffer.memory_domain() != MemoryDomain::SharedMemory) {
      return false;
    }
    const std::uint64_t key = buffer.buffer_id();
    const auto segment = static_cast<std::uint32_t>(key >> kKeyShift);
    const std::scoped_lock lock(mutex_);
    const auto it = mappings_.find(segment);
    if (it == mappings_.end()) {
      return false;
    }
    const std::uintptr_t base = address(it->second.mapping.data());
    const std::uintptr_t first = address(view.data());
    const std::size_t size = it->second.mapping.size();
    if (first < base || first - base > size || view.length() > size - (first - base)) {
      return false;
    }
    place = {PayloadPlace::ReceiverSegment, segment, key & kMaxKeyBlock, first - base};
    return true;
  }

  std::string owner_name() {
    const std::scoped_lock lock(mutex_);
    return owner_name_;
  }

 private:
  // An attached segment: its mapping, the wrapped buffers alive in it, and whether the
  // engine's pool ended (ShmDetach).
  struct Mapped {
    platform::SharedMapping mapping;
    std::uint64_t live = 0;
    bool retired = false;
  };

  // With mutex_ held: a buffer wrapped from segment `id` went away.
  void unuse(std::uint32_t id) noexcept {
    const auto it = mappings_.find(id);
    if (it != mappings_.end() && --it->second.live == 0 && it->second.retired) {
      mappings_.erase(it);
    }
  }

  std::atomic<std::uint64_t> refs_{1};
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopped_ = false;
  std::vector<std::uint64_t> queue_;
  std::map<std::uint32_t, Mapped> mappings_;
  // A segment name of the engine (the owner whose segments are reaped when it dies).
  std::string owner_name_;
};

class BorrowerLink final : public SharedPayloads {
 public:
  BorrowerLink() : borrowed_(new Borrowed()) {}
  BorrowerLink(const BorrowerLink&) = delete;
  BorrowerLink& operator=(const BorrowerLink&) = delete;
  BorrowerLink(BorrowerLink&&) = delete;
  BorrowerLink& operator=(BorrowerLink&&) = delete;
  ~BorrowerLink() override {
    BorrowerLink::close();
    borrowed_->drop();
  }

  void start(Channel& channel) override {
    flusher_ = std::thread([this, &channel] { borrowed_->flush(channel); });
  }

  void plan(const Outgoing& message, std::vector<PayloadLocation>& places,
            std::vector<Outgoing>& /*before*/) override {
    bool any = false;
    places.assign(message.payloads.size(), PayloadLocation{});
    for (std::size_t i = 0; i < message.payloads.size(); ++i) {
      any = borrowed_->locate(message.payloads[i], places[i]) || any;
    }
    if (!any) {
      places.clear();
    }
  }

  Status resolve(const PayloadLocation& place, std::uint64_t length, const BufferPool& pool,
                 BufferHandle& buffer, BufferView& window) override {
    if (place.place != PayloadPlace::SenderSegment) {
      return violation("a payload sent back to a host that shares no segment");
    }
    FE_RETURN_IF_ERROR(borrowed_->borrow(place, length, pool, buffer));
    window = BufferView(buffer);
    return {};
  }

  Status control(Channel& channel, const Incoming& message) override {
    ByteReader in = message.reader();
    if (message.type == MessageType::ShmDetach) {
      std::uint32_t segment = 0;
      if (!in.get(segment) || !in.at_end()) {
        return violation("malformed ShmDetach");
      }
      borrowed_->detach(segment);
      counters().detached.fetch_add(1, std::memory_order_relaxed);
      return {};
    }
    if (message.type != MessageType::ShmAttach) {
      return violation(std::string("unexpected ") + message_type_name(message.type));
    }
    std::uint32_t segment = 0;
    std::string name;
    std::uint64_t size = 0;
    if (!in.get(segment) || !in.get_text(name) || !in.get(size) || !in.at_end()) {
      return violation("malformed ShmAttach");
    }
    FE_ASSIGN_OR_RETURN(const bool ok, borrowed_->attach(segment, name, size));
    counters().attached.fetch_add(ok ? 1 : 0, std::memory_order_relaxed);
    counters().refused.fetch_add(ok ? 0 : 1, std::memory_order_relaxed);
    Outgoing answer;
    answer.type = MessageType::ShmAttached;
    answer.head.put(segment);
    put_bool(answer.head, ok);
    return channel.send(answer);
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void peer_lost(std::int64_t timeout_ns) noexcept override {
    const std::string name = borrowed_->owner_name();
    if (!name.empty()) {
      platform::reap_owner_of(name, timeout_ns);
    }
  }

  void close() noexcept override {
    borrowed_->stop();
    const std::scoped_lock lock(close_mutex_);
    if (flusher_.joinable() && flusher_.get_id() != std::this_thread::get_id()) {
      flusher_.join();
    }
  }

 private:
  Borrowed* borrowed_;
  std::mutex close_mutex_;
  std::thread flusher_;
};

}  // namespace

bool shared_memory_offered(platform::TransportKind transport) noexcept {
  if (transport != platform::TransportKind::UnixSocket &&
      transport != platform::TransportKind::NamedPipe) {
    return false;
  }
  const char* setting = std::getenv("FLOWENGINE_SHM_IPC");  // NOLINT(concurrency-mt-unsafe)
  if (setting == nullptr) {
    return true;
  }
  const std::string_view value(setting);
  return value != "0" && value != "off" && value != "false";
}

std::shared_ptr<SharedPayloads> make_owner_link() {
  return std::make_shared<OwnerLink>();
}

std::shared_ptr<SharedPayloads> make_borrower_link() {
  return std::make_shared<BorrowerLink>();
}

SharedPayloadCounters shared_payload_counters() noexcept {
  const Counters& all = counters();
  SharedPayloadCounters out;
  out.shared_sent = all.shared_sent.load();
  out.shared_sent_bytes = all.shared_sent_bytes.load();
  out.returned = all.returned.load();
  out.released = all.released.load();
  out.reclaimed = all.reclaimed.load();
  out.withdrawn = all.withdrawn.load();
  out.attached = all.attached.load();
  out.refused = all.refused.load();
  out.borrowed = all.borrowed.load();
  out.detached = all.detached.load();
  return out;
}

}  // namespace fe::process_plugin
