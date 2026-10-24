#include "flowengine/buffer_view.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/status.h"

namespace fe {
namespace {

bool checked_mul(std::size_t a, std::size_t b, std::size_t& out) noexcept {
  if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) {
    return false;
  }
  out = a * b;
  return true;
}

bool checked_add(std::size_t a, std::size_t b, std::size_t& out) noexcept {
  if (b > std::numeric_limits<std::size_t>::max() - a) {
    return false;
  }
  out = a + b;
  return true;
}

// Span in bytes of `layout`, or false on overflow.
bool compute_span(const ViewLayout& layout, std::size_t& span) noexcept {
  if (layout.rank == 0) {
    span = 0;
    return true;
  }
  std::size_t last_offset = 0;
  for (std::uint32_t axis = 0; axis < layout.rank; ++axis) {
    if (layout.dims[axis] == 0) {
      span = 0;
      return true;
    }
    std::size_t step = 0;
    if (!checked_mul(layout.dims[axis] - 1, layout.strides[axis], step) ||
        !checked_add(last_offset, step, last_offset)) {
      return false;
    }
  }
  return checked_add(last_offset, layout.element_size, span);
}

Status validate_layout(const ViewLayout& layout) {
  if (layout.rank == 0 || layout.rank > kMaxViewRank) {
    return invalid_argument_error("view layout rank must be in [1, " +
                                  std::to_string(kMaxViewRank) + "]");
  }
  if (layout.element_size == 0) {
    return invalid_argument_error("view layout element_size must be > 0");
  }
  std::size_t span = 0;
  if (!compute_span(layout, span)) {
    return invalid_argument_error("view layout span overflows");
  }
  // Strides may be 0 (broadcast), so the span does not bound the element count; check it
  // separately so element_count() * element_size (the packed copy size) cannot wrap.
  std::size_t packed_bytes = layout.element_size;
  for (std::uint32_t axis = 0; axis < layout.rank; ++axis) {
    if (!checked_mul(packed_bytes, layout.dims[axis], packed_bytes)) {
      return invalid_argument_error("view layout element count overflows");
    }
  }
  return {};
}

// Copies the elements of a strided n-d region into `out`, densely packed, row-major.
// Precondition: every dim is non-zero.
void pack_strided(const ViewLayout& layout, const std::byte* src, std::byte* out) noexcept {
  const std::uint32_t inner = layout.rank - 1;
  const bool inner_contiguous = layout.strides[inner] == layout.element_size;
  const std::size_t row_bytes = layout.dims[inner] * layout.element_size;
  std::array<std::size_t, kMaxViewRank> index{};  // odometer over the outer axes
  while (true) {
    std::size_t row_offset = 0;
    for (std::uint32_t axis = 0; axis < inner; ++axis) {
      row_offset += index[axis] * layout.strides[axis];
    }
    const std::byte* row = src + row_offset;
    if (inner_contiguous) {
      std::memcpy(out, row, row_bytes);
      out += row_bytes;
    } else {
      for (std::size_t i = 0; i < layout.dims[inner]; ++i) {
        std::memcpy(out, row + (i * layout.strides[inner]), layout.element_size);
        out += layout.element_size;
      }
    }
    std::uint32_t axis = inner;
    while (axis > 0) {
      --axis;
      if (++index[axis] < layout.dims[axis]) {
        break;
      }
      index[axis] = 0;
      if (axis == 0) {
        return;
      }
    }
    if (inner == 0) {
      return;
    }
  }
}

}  // namespace

// ---- ViewLayout ----

Result<ViewLayout> ViewLayout::packed(std::initializer_list<std::size_t> dims,
                                      std::size_t element_size) {
  if (dims.size() == 0 || dims.size() > kMaxViewRank) {
    return invalid_argument_error("packed layout needs 1.." + std::to_string(kMaxViewRank) +
                                  " dims");
  }
  ViewLayout layout;
  layout.rank = static_cast<std::uint32_t>(dims.size());
  layout.element_size = element_size;
  std::size_t axis = 0;
  for (const std::size_t dim : dims) {
    layout.dims[axis++] = dim;
  }
  std::size_t stride = element_size;
  for (std::size_t i = layout.rank; i-- > 0;) {
    layout.strides[i] = stride;
    if (!checked_mul(stride, layout.dims[i], stride)) {
      return invalid_argument_error("packed layout size overflows");
    }
  }
  FE_RETURN_IF_ERROR(validate_layout(layout));
  return layout;
}

Result<ViewLayout> ViewLayout::strided(std::initializer_list<std::size_t> dims,
                                       std::initializer_list<std::size_t> strides,
                                       std::size_t element_size) {
  if (dims.size() != strides.size()) {
    return invalid_argument_error("strided layout needs one stride per dim");
  }
  if (dims.size() == 0 || dims.size() > kMaxViewRank) {
    return invalid_argument_error("strided layout needs 1.." + std::to_string(kMaxViewRank) +
                                  " dims");
  }
  ViewLayout layout;
  layout.rank = static_cast<std::uint32_t>(dims.size());
  layout.element_size = element_size;
  std::size_t axis = 0;
  for (const std::size_t dim : dims) {
    layout.dims[axis++] = dim;
  }
  axis = 0;
  for (const std::size_t stride : strides) {
    layout.strides[axis++] = stride;
  }
  FE_RETURN_IF_ERROR(validate_layout(layout));
  return layout;
}

std::size_t ViewLayout::element_count() const noexcept {
  if (rank == 0) {
    return 0;
  }
  std::size_t count = 1;
  for (std::uint32_t axis = 0; axis < rank; ++axis) {
    count *= dims[axis];
  }
  return count;
}

std::size_t ViewLayout::span_bytes() const noexcept {
  std::size_t span = 0;
  return compute_span(*this, span) ? span : 0;
}

bool ViewLayout::is_packed() const noexcept {
  std::size_t expected = element_size;
  for (std::uint32_t i = rank; i-- > 0;) {
    if (dims[i] > 1 && strides[i] != expected) {
      return false;
    }
    expected *= dims[i];
  }
  return rank > 0;
}

// ---- BufferView ----

BufferView::BufferView(BufferHandle buffer) noexcept
    : buffer_(std::move(buffer)), length_(buffer_.size()) {}

Result<BufferView> BufferView::create(BufferHandle buffer, std::size_t offset, std::size_t length) {
  if (!buffer.valid()) {
    return invalid_argument_error("view over an empty BufferHandle");
  }
  std::size_t end = 0;
  if (!checked_add(offset, length, end) || end > buffer.size()) {
    return out_of_range_error("view [" + std::to_string(offset) + ", +" + std::to_string(length) +
                              ") exceeds buffer size " + std::to_string(buffer.size()));
  }
  BufferView view(std::move(buffer));
  view.offset_ = offset;
  view.length_ = length;
  return view;
}

Result<BufferView> BufferView::slice(std::size_t offset, std::size_t length) const {
  std::size_t end = 0;
  if (!checked_add(offset, length, end) || end > length_) {
    return out_of_range_error("slice [" + std::to_string(offset) + ", +" + std::to_string(length) +
                              ") exceeds view length " + std::to_string(length_));
  }
  BufferView view = *this;
  view.offset_ = offset_ + offset;
  view.length_ = length;
  view.layout_ = ViewLayout{};
  return view;
}

Result<BufferView> BufferView::with_layout(const ViewLayout& layout) const {
  FE_RETURN_IF_ERROR(validate_layout(layout));
  if (layout.span_bytes() > length_) {
    return out_of_range_error("layout spans " + std::to_string(layout.span_bytes()) +
                              " bytes but the view has " + std::to_string(length_));
  }
  BufferView view = *this;
  view.layout_ = layout;
  return view;
}

Result<BufferView> BufferView::roi(std::initializer_list<std::size_t> origin,
                                   std::initializer_list<std::size_t> extent) const {
  if (layout_.rank == 0) {
    return failed_precondition_error("roi requires a view with a layout");
  }
  if (origin.size() != layout_.rank || extent.size() != layout_.rank) {
    return invalid_argument_error("roi needs one origin and extent entry per layout axis");
  }
  ViewLayout layout = layout_;
  std::size_t start = 0;
  const std::size_t* o = origin.begin();
  const std::size_t* e = extent.begin();
  for (std::uint32_t axis = 0; axis < layout_.rank; ++axis) {
    std::size_t end = 0;
    // origin < dims (even for a zero extent) keeps origin * stride within the parent span.
    if (o[axis] >= layout_.dims[axis] || !checked_add(o[axis], e[axis], end) ||
        end > layout_.dims[axis]) {
      return out_of_range_error("roi exceeds view dims on axis " + std::to_string(axis));
    }
    start += o[axis] * layout_.strides[axis];  // <= (dims - 1) * stride <= parent span
    layout.dims[axis] = e[axis];
  }
  BufferView view = *this;
  view.offset_ = offset_ + start;
  view.length_ = layout.span_bytes();
  view.layout_ = layout;
  return view;
}

BufferView BufferView::with_plane(std::uint32_t plane) const {
  BufferView view = *this;
  view.plane_ = plane;
  return view;
}

const std::byte* BufferView::data() const noexcept {
  // nullptr for a buffer without host bytes (GpuDevice), whatever the offset.
  return buffer_.data() != nullptr ? buffer_.data() + offset_ : nullptr;
}

// ---- copy_payload ----

Result<BufferHandle> copy_payload(const BufferView& view, const BufferPool& destination) {
  if (!view.valid()) {
    return invalid_argument_error("copy_payload of an empty view");
  }
  if (!host_accessible(view.memory_domain()) || !host_accessible(destination.memory_domain())) {
    return failed_precondition_error("copy_payload copies host memory only (" +
                                     std::string(memory_domain_name(view.memory_domain())) +
                                     " -> " +
                                     std::string(memory_domain_name(destination.memory_domain())) +
                                     "); device memory is copied through its DeviceBackend");
  }
  const ViewLayout& layout = view.layout();
  const bool strided = layout.rank > 0 && !layout.is_packed();
  std::size_t bytes = view.length();
  if (strided && !checked_mul(layout.element_count(), layout.element_size, bytes)) {
    return invalid_argument_error("copy_payload size overflows");
  }
  FE_ASSIGN_OR_RETURN(WritableLease lease, destination.acquire(bytes));
  if (strided) {
    if (layout.element_count() != 0) {
      pack_strided(layout, view.data(), lease.data());
    }
  } else if (bytes != 0) {
    std::memcpy(lease.data(), view.data(), bytes);
  }
  destination.copy_stats().record(CopyReason::Explicit, bytes);
  return std::move(lease).publish();
}

}  // namespace fe
