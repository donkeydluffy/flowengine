// File-backed FIFO of packets for SpillToDisk edges.
//
// Records are appended to segment files of about kSegmentBytes; a segment is deleted as
// soon as all its records have been read, so disk use stays bounded by the live records
// plus one segment. The format is private to the process (native byte order, no
// versioning): spill files are scratch data, never exchanged. Files are created lazily on
// the first push and removed when the store is destroyed. Not thread-safe: the owning
// edge serializes access.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"

namespace fe::detail {

class SpillStore {
 public:
  static constexpr std::size_t kSegmentBytes = std::size_t{8} << 20U;

  // `file_prefix` is a path prefix (directory + unique stem). Restored payloads are copied
  // into `restore_pool` and recorded as CopyReason::Spill in its CopyStats.
  SpillStore(std::string file_prefix, SpillOptions limits, BufferPool restore_pool);
  SpillStore(const SpillStore&) = delete;
  SpillStore& operator=(const SpillStore&) = delete;
  SpillStore(SpillStore&&) = delete;
  SpillStore& operator=(SpillStore&&) = delete;
  ~SpillStore();

  bool empty() const noexcept { return records_.empty(); }
  std::size_t size() const noexcept { return records_.size(); }
  std::size_t bytes() const noexcept { return bytes_; }
  // Whether a packet with `payload_bytes` fits the limits.
  bool has_room(std::size_t payload_bytes) const noexcept;
  // Payload bytes of the oldest record. Precondition: !empty().
  std::size_t front_bytes() const noexcept { return records_.front().payload_bytes; }
  // Whether the oldest record is a control packet. Precondition: !empty().
  bool front_control() const noexcept { return records_.front().control; }
  // Control packets among the records.
  std::size_t control_count() const noexcept { return control_; }

  // Appends a packet. Precondition: has_room(). Fails with DataLoss on I/O errors.
  Status push(const Packet& packet, std::size_t payload_bytes);
  // Removes and returns the oldest packet. Precondition: !empty(). Returns nullptr and keeps
  // the record while the restore pool has no free buffer for one of its payloads (they stay
  // alive while consumers hold restored packets): restore_waiting() is then true until a
  // pop() succeeds. Fails with DataLoss on I/O errors, or the restore pool's other errors.
  Result<PacketRef> pop();
  // The last pop() found the restore pool full.
  bool restore_waiting() const noexcept { return waiting_; }
  // Whether pop() may restore a payload now: not restore_waiting(), or a buffer of the
  // restore pool was released since that pop() began.
  bool may_restore() const;
  const std::string& restore_pool_name() const noexcept { return restore_pool_.name(); }
  // Drops every record and deletes all files.
  void clear() noexcept;

 private:
  struct Segment {
    std::uint64_t number = 0;
    std::string path;
    std::FILE* file = nullptr;
    std::size_t write_offset = 0;
    std::size_t pending_records = 0;
  };
  struct Record {
    std::uint64_t segment = 0;
    std::size_t offset = 0;
    std::size_t meta_bytes = 0;
    std::size_t payload_bytes = 0;
    bool control = false;
  };

  Result<Segment*> writable_segment();
  Segment* segment(std::uint64_t number) noexcept;
  const Segment* segment(std::uint64_t number) const noexcept;
  void release_read_segment(std::uint64_t number) noexcept;
  static void close_and_remove(Segment& segment) noexcept;
  // Buffers released to the restore pool so far (acquisitions less those in use).
  std::uint64_t restore_pool_releases() const;
  // Reads the next payload of a record from `source` into a restore pool buffer added to
  // `packet`: false when the pool has no free buffer.
  Result<bool> restore_payload(const Segment& source, const PayloadInfo& info,
                               Packet& packet) const;

  std::string file_prefix_;
  SpillOptions limits_;
  BufferPool restore_pool_;
  std::deque<Segment> segments_;
  std::deque<Record> records_;
  std::size_t bytes_ = 0;
  std::size_t control_ = 0;
  std::uint64_t next_segment_ = 0;
  // pop() found the restore pool full; restore_pool_releases() when that pop() began.
  bool waiting_ = false;
  std::uint64_t releases_at_wait_ = 0;
};

}  // namespace fe::detail
