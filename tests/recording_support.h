// Helpers for recording tests: a controllable clock, storages that are slow or fill up,
// a fan-out graph and reading helpers.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace fe_test {

namespace rec = fe::recording;

// A clock the test advances by hand.
class FakeClock {
 public:
  std::int64_t now() const { return now_.load(); }
  void set(std::int64_t now) { now_.store(now); }
  std::function<std::int64_t()> function() {
    return [this] { return now_.load(); };
  }

 private:
  std::atomic<std::int64_t> now_{1'000'000};
};

// Local files with an optional delay per write (a slow disk) and an optional capacity
// beyond which writes fail with ResourceExhausted (a full disk).
class TestStorage final : public rec::RecordingStorage {
 public:
  explicit TestStorage(std::chrono::microseconds delay = {}, std::uint64_t capacity = 0)
      : delay_(delay), capacity_(capacity) {}

  fe::Status create_directory(const std::string& path) override {
    return inner_->create_directory(path);
  }
  fe::Result<std::unique_ptr<rec::RecordingFile>> create(const std::string& path) override {
    FE_ASSIGN_OR_RETURN(std::unique_ptr<rec::RecordingFile> file, inner_->create(path));
    return std::unique_ptr<rec::RecordingFile>(new File(std::move(file), *this, path));
  }
  fe::Status remove(const std::string& path) override {
    {
      const std::scoped_lock lock(mutex_);
      for (auto it = files_.begin(); it != files_.end(); ++it) {
        if (it->first == path) {
          used_ -= it->second;
          files_.erase(it);
          break;
        }
      }
    }
    return inner_->remove(path);
  }

  std::uint64_t used() const {
    const std::scoped_lock lock(mutex_);
    return used_;
  }
  void set_delay(std::chrono::microseconds delay) {
    const std::scoped_lock lock(mutex_);
    delay_ = delay;
  }

 private:
  class File final : public rec::RecordingFile {
   public:
    File(std::unique_ptr<rec::RecordingFile> inner, TestStorage& storage, std::string path)
        : inner_(std::move(inner)), storage_(storage), path_(std::move(path)) {}
    fe::Status write(const std::uint8_t* data, std::size_t size) override {
      FE_RETURN_IF_ERROR(storage_.admit(path_, size));
      return inner_->write(data, size);
    }
    fe::Status flush() override { return inner_->flush(); }
    fe::Status close() override { return inner_->close(); }

   private:
    std::unique_ptr<rec::RecordingFile> inner_;
    TestStorage& storage_;
    std::string path_;
  };

  fe::Status admit(const std::string& path, std::size_t size) {
    std::chrono::microseconds delay{};
    {
      const std::scoped_lock lock(mutex_);
      if (capacity_ > 0 && used_ + size > capacity_) {
        return fe::resource_exhausted_error("test disk full");
      }
      used_ += size;
      bool found = false;
      for (auto& entry : files_) {
        if (entry.first == path) {
          entry.second += size;
          found = true;
        }
      }
      if (!found) {
        files_.emplace_back(path, size);
      }
      delay = delay_;
    }
    if (delay.count() > 0) {
      std::this_thread::sleep_for(delay);
    }
    return {};
  }

  std::shared_ptr<rec::RecordingStorage> inner_ = rec::local_storage();
  mutable std::mutex mutex_;
  std::chrono::microseconds delay_;
  std::uint64_t capacity_;
  std::uint64_t used_ = 0;
  std::vector<std::pair<std::string, std::uint64_t>> files_;
};

// Graph "fan": input "in" -> "pass" (out) -> sinks "a" and "b"; "pass" also feeds graph
// output "out".
inline fe::GraphRevision fan_graph(fe::NodeRegistry& registry) {
  NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  add_type(registry, describe("t.pass", {"in"}, {"out"}), pass);
  add_type(registry, describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("fan", registry);
  builder.add_node("pass", "t.pass")
      .add_node("a", "t.sink")
      .add_node("b", "t.sink")
      .connect({"pass", "out"}, {"a", "in"})
      .connect({"pass", "out"}, {"b", "in"})
      .add_input("in", {"pass", "in"});
  return build(builder);
}

// Packet with `sequence`, stream key, metadata {"device": device, "secret": "s"} and one
// payload of `bytes` bytes (none when 0).
inline fe::Packet data_packet(const fe::BufferPool& pool, std::uint64_t sequence,
                              std::size_t bytes = 0, std::uint64_t stream_key = 0,
                              const std::string& device = "cam0") {
  fe::Packet packet = seq_packet(sequence, stream_key);
  packet.header().event_time_ns = static_cast<std::int64_t>(sequence) * 1000;
  REQUIRE(packet.metadata().set_string("device", device).ok());
  REQUIRE(packet.metadata().set_string("secret", "s").ok());
  if (bytes > 0) {
    REQUIRE(packet.add_payload(fe::BufferView(make_filled(pool, bytes))).ok());
  }
  return packet;
}

inline rec::RecordingPoint point(rec::PointKind kind, rec::RecordLevel level) {
  rec::RecordingPoint point;
  point.kind = kind;
  point.level = level;
  return point;
}

inline std::unique_ptr<rec::Recorder> make_recorder(rec::RecordingPolicy policy,
                                                    rec::RecorderOptions options = {}) {
  fe::Result<std::unique_ptr<rec::Recorder>> recorder =
      rec::Recorder::create(std::move(policy), std::move(options));
  INFO(recorder.status().to_string());
  REQUIRE(recorder.ok());
  return std::move(recorder).value();
}

inline std::unique_ptr<rec::RecordingReader> open_recording(const std::string& path,
                                                            rec::ReaderOptions options = {}) {
  fe::Result<std::unique_ptr<rec::RecordingReader>> reader =
      rec::RecordingReader::open(path, std::move(options));
  INFO(reader.status().to_string());
  REQUIRE(reader.ok());
  return std::move(reader).value();
}

inline std::vector<rec::RecordingEntry> read_entries(const rec::RecordingReader& reader,
                                                     const rec::ReadQuery& query = {}) {
  fe::Result<std::vector<rec::RecordingEntry>> entries = reader.read_all(query);
  INFO(entries.status().to_string());
  REQUIRE(entries.ok());
  return std::move(entries).value();
}

// Data packets (control packets excluded) of `entries`, optionally of one channel.
inline std::vector<rec::RecordedPacket> data_packets(
    const std::vector<rec::RecordingEntry>& entries, std::uint32_t channel = 0) {
  std::vector<rec::RecordedPacket> packets;
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == rec::EntryKind::Packet && !entry.packet.control &&
        (channel == 0 || entry.packet.channel == channel)) {
      packets.push_back(entry.packet);
    }
  }
  return packets;
}

// The channel of point `point` observing `edge` (0 when none).
inline std::uint32_t channel_of(const rec::RecordingInfo& info, std::uint32_t point,
                                const std::string& edge = {}) {
  for (const rec::RecordedChannel& channel : info.channels) {
    if (channel.point == point && (edge.empty() || channel.edge == edge)) {
      return channel.id;
    }
  }
  return 0;
}

}  // namespace fe_test
