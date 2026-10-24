// Zero-copy views over shared buffers (FR-DATA-003).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>

#include "flowengine/buffer.h"
#include "flowengine/status.h"

namespace fe {

inline constexpr std::size_t kMaxViewRank = 4;

// N-dimensional layout over the bytes of a view. Axis i has dims[i] elements that are
// strides[i] bytes apart; axis 0 is the outermost. Rank 0 means "plain byte range".
struct ViewLayout {
  std::uint32_t rank = 0;
  std::size_t element_size = 1;
  std::array<std::size_t, kMaxViewRank> dims{};
  std::array<std::size_t, kMaxViewRank> strides{};

  // Row-major, densely packed layout (e.g. packed({height, width, channels}, 1)).
  static Result<ViewLayout> packed(std::initializer_list<std::size_t> dims,
                                   std::size_t element_size);
  // Explicit strides in bytes, e.g. for padded image rows.
  static Result<ViewLayout> strided(std::initializer_list<std::size_t> dims,
                                    std::initializer_list<std::size_t> strides,
                                    std::size_t element_size);

  std::size_t element_count() const noexcept;
  // Bytes from the first element to one past the last element (0 if any dim is 0).
  std::size_t span_bytes() const noexcept;
  // True when elements are contiguous in row-major order.
  bool is_packed() const noexcept;
};

// A window onto a BufferHandle: byte offset and length, an optional n-d layout (shape,
// strides, element size), and a plane index for multi-plane payloads. Creating, slicing or
// re-shaping a view never copies payload bytes; the view keeps its buffer alive.
class BufferView {
 public:
  BufferView() noexcept = default;
  // Covers the whole buffer as a byte range.
  explicit BufferView(BufferHandle buffer) noexcept;

  // Byte range [offset, offset + length) of `buffer`; OutOfRange if it does not fit.
  static Result<BufferView> create(BufferHandle buffer, std::size_t offset, std::size_t length);

  // Byte sub-range relative to this view. The result has rank 0 and keeps the plane.
  Result<BufferView> slice(std::size_t offset, std::size_t length) const;
  // Interprets this view's bytes with `layout`; OutOfRange if layout.span_bytes() > length().
  Result<BufferView> with_layout(const ViewLayout& layout) const;
  // Region of interest: `origin` and `extent` give one entry per layout axis. The result
  // shares strides with this view, so it is generally not packed.
  Result<BufferView> roi(std::initializer_list<std::size_t> origin,
                         std::initializer_list<std::size_t> extent) const;
  // Same bytes tagged with a plane index (e.g. 0 = Y, 1 = UV for NV12).
  BufferView with_plane(std::uint32_t plane) const;

  bool valid() const noexcept { return buffer_.valid(); }
  const BufferHandle& buffer() const noexcept { return buffer_; }
  std::size_t offset() const noexcept { return offset_; }
  std::size_t length() const noexcept { return length_; }
  const ViewLayout& layout() const noexcept { return layout_; }
  std::uint32_t plane() const noexcept { return plane_; }
  MemoryDomain memory_domain() const noexcept { return buffer_.memory_domain(); }
  std::int32_t numa_node() const noexcept { return buffer_.numa_node(); }

  // First byte of the view (read-only); nullptr when empty and for GpuDevice buffers.
  const std::byte* data() const noexcept;

 private:
  BufferHandle buffer_;
  std::size_t offset_ = 0;
  std::size_t length_ = 0;
  ViewLayout layout_;
  std::uint32_t plane_ = 0;
};

// Explicitly copies the bytes covered by `view` into a new buffer from `destination`,
// packing strided layouts densely in row-major order. Recorded as CopyReason::Explicit in
// the destination pool's CopyStats.
Result<BufferHandle> copy_payload(const BufferView& view, const BufferPool& destination);

}  // namespace fe
