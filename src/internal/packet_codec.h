// Binary encoding of packets and plain values, shared by SpillToDisk files, checkpoint
// records and recordings (src/recording/). Native byte order: every supported platform is
// little-endian, and checkpoint records carry a format tag that is checked on read.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::detail {

class ByteWriter {
 public:
  template <typename T>
  void put(T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::array<std::uint8_t, sizeof(T)> raw{};
    std::memcpy(raw.data(), &value, sizeof(T));
    bytes_.insert(bytes_.end(), raw.begin(), raw.end());
  }
  void put_text(const std::string& text) {
    put(static_cast<std::uint64_t>(text.size()));
    put_raw(text.data(), text.size());
  }
  void put_blob(const std::vector<std::uint8_t>& blob) {
    put(static_cast<std::uint64_t>(blob.size()));
    bytes_.insert(bytes_.end(), blob.begin(), blob.end());
  }
  void put_raw(const void* data, std::size_t size) {
    const auto* begin = static_cast<const std::uint8_t*>(data);
    bytes_.insert(bytes_.end(), begin, begin + size);
  }
  const std::vector<std::uint8_t>& bytes() const noexcept { return bytes_; }
  std::vector<std::uint8_t> take() noexcept { return std::move(bytes_); }

 private:
  std::vector<std::uint8_t> bytes_;
};

class ByteReader {
 public:
  explicit ByteReader(const std::vector<std::uint8_t>& bytes) noexcept
      : data_(bytes.data()), size_(bytes.size()) {}
  ByteReader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}

  template <typename T>
  bool get(T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    if (size_ - offset_ < sizeof(T)) {
      return false;
    }
    std::memcpy(&value, data_ + offset_, sizeof(T));
    offset_ += sizeof(T);
    return true;
  }
  bool get_text(std::string& text);
  bool get_blob(std::vector<std::uint8_t>& blob);
  // Points `out` at the next `size` bytes (no copy).
  bool get_raw(std::size_t size, const std::uint8_t*& out) noexcept;
  bool at_end() const noexcept { return offset_ == size_; }
  std::size_t offset() const noexcept { return offset_; }
  std::size_t remaining() const noexcept { return size_ - offset_; }

 private:
  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t offset_ = 0;
};

void write_packet_header(ByteWriter& out, const PacketHeader& header);
bool read_packet_header(ByteReader& in, PacketHeader& header);
void write_metadata(ByteWriter& out, const Metadata& metadata);
bool read_metadata(ByteReader& in, Metadata& metadata);

// A payload view's plane, length and layout (its bytes are stored separately).
struct PayloadInfo {
  std::uint32_t plane = 0;
  std::uint64_t length = 0;
  ViewLayout layout;
};

void write_payload_info(ByteWriter& out, const BufferView& view);
bool read_payload_info(ByteReader& in, PayloadInfo& info);
// Copies `length` payload bytes from `data` into a buffer of `pool` (recorded as
// CopyReason::Spill) and returns the view with `info`'s plane and layout.
Result<BufferView> restore_payload(const BufferPool& pool, const PayloadInfo& info,
                                   const std::uint8_t* data);

// Header, metadata, payload layouts and payload bytes.
void write_packet(ByteWriter& out, const Packet& packet);
// Payload bytes are copied into buffers of `pool` (recorded as CopyReason::Spill).
// DataLoss for corrupt input.
Result<PacketRef> read_packet(ByteReader& in, const BufferPool& pool);

}  // namespace fe::detail
