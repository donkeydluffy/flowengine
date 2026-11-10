// PreviewDelta encoding, merging and hashing (flowengine_scanner/preview.h).
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/preview.h"

namespace fe::scanner {
namespace {

constexpr std::string_view kMagic = "FEPV";
constexpr std::string_view kWhat = "preview_delta";
constexpr std::uint32_t kResetFlag = 1;
// magic, version, frame, epoch, flags, voxel_mm, first, last, block count.
constexpr std::size_t kHeaderBytes = 4 + 4 + 8 + 4 + 4 + 8 + 8 + 8 + 4;
constexpr std::size_t kCountOffset = kHeaderBytes - 4;
constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr unsigned kByteBits = 8;
constexpr std::uint32_t kByteMask = 0xFFU;
// preview_block_key() packs 21 bits per axis.
constexpr std::int32_t kMaxBlockCoord = std::int32_t{1} << 20;

void put_u16(std::uint8_t* p, std::uint16_t v) noexcept {
  p[0] = static_cast<std::uint8_t>(v & kByteMask);
  p[1] = static_cast<std::uint8_t>((v >> kByteBits) & kByteMask);
}
void put_u32(std::uint8_t* p, std::uint32_t v) noexcept {
  for (unsigned i = 0; i < 4; ++i) {
    p[i] = static_cast<std::uint8_t>((v >> (kByteBits * i)) & kByteMask);
  }
}
void put_u64(std::uint8_t* p, std::uint64_t v) noexcept {
  for (unsigned i = 0; i < 8; ++i) {
    p[i] = static_cast<std::uint8_t>((v >> (kByteBits * i)) & kByteMask);
  }
}
void put_f32(std::uint8_t* p, float v) noexcept {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &v, sizeof bits);
  put_u32(p, bits);
}
void put_f64(std::uint8_t* p, double v) noexcept {
  std::uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof bits);
  put_u64(p, bits);
}
std::uint16_t get_u16(const std::uint8_t* p) noexcept {
  return static_cast<std::uint16_t>(p[0] | (static_cast<unsigned>(p[1]) << kByteBits));
}
std::uint32_t get_u32(const std::uint8_t* p) noexcept {
  std::uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) {
    v |= static_cast<std::uint32_t>(p[i]) << (kByteBits * i);
  }
  return v;
}
std::uint64_t get_u64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(p[i]) << (kByteBits * i);
  }
  return v;
}
float get_f32(const std::uint8_t* p) noexcept {
  const std::uint32_t bits = get_u32(p);
  float v = 0;
  std::memcpy(&v, &bits, sizeof v);
  return v;
}
double get_f64(const std::uint8_t* p) noexcept {
  const std::uint64_t bits = get_u64(p);
  double v = 0;
  std::memcpy(&v, &bits, sizeof v);
  return v;
}

void put_voxel(std::uint8_t* p, const PreviewVoxel& v) noexcept {
  put_u16(p, v.index);
  put_u16(p + 2, v.frames);
  for (std::size_t i = 0; i < 3; ++i) {
    put_f32(p + 4 + (4 * i), v.position[i]);
    put_f32(p + 16 + (4 * i), v.normal[i]);
  }
  put_f32(p + 28, v.weight);
}

PreviewVoxel get_voxel(const std::uint8_t* p) noexcept {
  PreviewVoxel v;
  v.index = get_u16(p);
  v.frames = get_u16(p + 2);
  for (std::size_t i = 0; i < 3; ++i) {
    v.position[i] = get_f32(p + 4 + (4 * i));
    v.normal[i] = get_f32(p + 16 + (4 * i));
  }
  v.weight = get_f32(p + 28);
  return v;
}

std::size_t encoded_size(const PreviewDelta& delta) {
  std::size_t size = kHeaderBytes;
  for (const PreviewBlock& b : delta.blocks) {
    size += kPreviewBlockHeaderBytes + (b.voxels.size() * kPreviewVoxelBytes);
  }
  return size;
}

// The fields of a delta before its blocks.
struct Header {
  std::uint64_t frame = 0;
  std::uint32_t epoch = 0;
  bool reset = false;
  double voxel_mm = 0;
  std::uint64_t first = 0;
  std::uint64_t last = 0;
  std::uint32_t blocks = 0;
};

void put_header(std::uint8_t* p, const Header& h) noexcept {
  std::memcpy(p, kMagic.data(), kMagic.size());
  put_u32(p + 4, kPreviewDeltaFormatVersion);
  put_u64(p + 8, h.frame);
  put_u32(p + 16, h.epoch);
  put_u32(p + 20, h.reset ? kResetFlag : 0);
  put_f64(p + 24, h.voxel_mm);
  put_u64(p + 32, h.first);
  put_u64(p + 40, h.last);
  put_u32(p + kCountOffset, h.blocks);
}

Status bad(const std::string& message) {
  return invalid_argument_error(std::string(kWhat) + ": " + message);
}

Result<Header> read_header(const std::uint8_t* data, std::size_t size) {
  if (size < kHeaderBytes || data == nullptr) {
    return bad(size < 8 ? "truncated header" : "truncated data");
  }
  if (std::memcmp(data, kMagic.data(), kMagic.size()) != 0) {
    return bad("bad magic (expected \"FEPV\")");
  }
  const std::uint32_t version = get_u32(data + 4);
  if (version == 0 || version > kPreviewDeltaFormatVersion) {
    return bad("unsupported format version " + std::to_string(version));
  }
  Header h;
  h.frame = get_u64(data + 8);
  h.epoch = get_u32(data + 16);
  const std::uint32_t flags = get_u32(data + 20);
  if ((flags & ~kResetFlag) != 0) {
    return bad("unknown flags " + std::to_string(flags));
  }
  h.reset = (flags & kResetFlag) != 0;
  h.voxel_mm = get_f64(data + 24);
  if (!(h.voxel_mm > 0) || !std::isfinite(h.voxel_mm)) {
    return bad("voxel size must be positive");
  }
  h.first = get_u64(data + 32);
  h.last = get_u64(data + 40);
  if (h.first == 0 || h.first > h.last) {
    return bad("bad delta range " + std::to_string(h.first) + ".." + std::to_string(h.last));
  }
  h.blocks = get_u32(data + kCountOffset);
  if (h.blocks > (size - kHeaderBytes) / kPreviewBlockHeaderBytes) {
    return bad("block count " + std::to_string(h.blocks) + " exceeds the input");
  }
  return h;
}

// The byte range of a block in a delta.
struct BlockRange {
  std::uint64_t key = 0;
  std::size_t offset = 0;
  std::size_t size = 0;
};

// Checks the block at `pos` (not whether it is unique in the delta).
Result<BlockRange> read_block(const std::uint8_t* data, std::size_t size, std::size_t pos) {
  if (size - pos < kPreviewBlockHeaderBytes) {
    return bad("truncated data");
  }
  const std::array<std::int32_t, 3> coord = {static_cast<std::int32_t>(get_u32(data + pos)),
                                             static_cast<std::int32_t>(get_u32(data + pos + 4)),
                                             static_cast<std::int32_t>(get_u32(data + pos + 8))};
  for (const std::int32_t c : coord) {
    if (c <= -kMaxBlockCoord || c >= kMaxBlockCoord) {
      return bad("block coordinate out of range");
    }
  }
  const std::uint32_t voxels = get_u32(data + pos + 12);
  if (voxels == 0 || voxels > kPreviewBlockVoxels) {
    return bad("block with " + std::to_string(voxels) + " voxels");
  }
  const std::size_t bytes = kPreviewBlockHeaderBytes + (voxels * kPreviewVoxelBytes);
  if (size - pos < bytes) {
    return bad("truncated data");
  }
  int previous = -1;
  for (std::uint32_t v = 0; v < voxels; ++v) {
    const std::uint8_t* p = data + pos + kPreviewBlockHeaderBytes + (v * kPreviewVoxelBytes);
    const int index = get_u16(p);
    if (index >= static_cast<int>(kPreviewBlockVoxels) || index <= previous) {
      return bad("voxel indices must increase and stay below 512");
    }
    if (get_u16(p + 2) == 0) {
      return bad("voxel without frames");
    }
    previous = index;
  }
  return BlockRange{preview_block_key(coord), pos, bytes};
}

// A delta's header and the byte range of each block, checked like decode_preview_delta() but
// without decoding the voxels.
struct DeltaIndex {
  Header header;
  std::vector<BlockRange> blocks;
};

Result<DeltaIndex> index_delta(const std::uint8_t* data, std::size_t size) {
  DeltaIndex d;
  FE_ASSIGN_OR_RETURN(d.header, read_header(data, size));
  d.blocks.reserve(d.header.blocks);
  std::unordered_set<std::uint64_t> seen;
  seen.reserve(d.header.blocks);
  std::size_t pos = kHeaderBytes;
  for (std::uint32_t b = 0; b < d.header.blocks; ++b) {
    FE_ASSIGN_OR_RETURN(const BlockRange range, read_block(data, size, pos));
    if (!seen.insert(range.key).second) {
      return bad("block appears twice");
    }
    d.blocks.push_back(range);
    pos += range.size;
  }
  if (pos != size) {
    return bad(std::to_string(size - pos) + " trailing bytes");
  }
  return d;
}

}  // namespace

std::uint64_t preview_block_key(const std::array<std::int32_t, 3>& coord) noexcept {
  constexpr std::uint64_t kBias = std::uint64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  constexpr unsigned kBits = 21;
  const auto pack = [](std::int32_t c) {
    return (static_cast<std::uint64_t>(static_cast<std::int64_t>(c)) + kBias) & kMask;
  };
  return pack(coord[0]) | (pack(coord[1]) << kBits) | (pack(coord[2]) << (2 * kBits));
}

std::vector<std::uint8_t> encode_preview_delta(const PreviewDelta& delta) {
  std::vector<std::uint8_t> bytes(encoded_size(delta));
  put_header(bytes.data(),
             Header{delta.frame, delta.world_epoch, delta.reset, delta.voxel_mm, delta.first_delta,
                    delta.last_delta, static_cast<std::uint32_t>(delta.blocks.size())});
  std::uint8_t* p = bytes.data() + kHeaderBytes;
  for (const PreviewBlock& b : delta.blocks) {
    for (std::size_t i = 0; i < 3; ++i) {
      put_u32(p + (4 * i), static_cast<std::uint32_t>(b.coord[i]));
    }
    put_u32(p + 12, static_cast<std::uint32_t>(b.voxels.size()));
    p += kPreviewBlockHeaderBytes;
    for (const PreviewVoxel& v : b.voxels) {
      put_voxel(p, v);
      p += kPreviewVoxelBytes;
    }
  }
  return bytes;
}

Result<PreviewDelta> decode_preview_delta(const std::uint8_t* data, std::size_t size) {
  FE_ASSIGN_OR_RETURN(const DeltaIndex index, index_delta(data, size));
  PreviewDelta d;
  d.frame = index.header.frame;
  d.world_epoch = index.header.epoch;
  d.reset = index.header.reset;
  d.voxel_mm = index.header.voxel_mm;
  d.first_delta = index.header.first;
  d.last_delta = index.header.last;
  d.blocks.resize(index.blocks.size());
  for (std::size_t b = 0; b < index.blocks.size(); ++b) {
    const std::uint8_t* p = data + index.blocks[b].offset;
    PreviewBlock& block = d.blocks[b];
    for (std::size_t i = 0; i < 3; ++i) {
      block.coord[i] = static_cast<std::int32_t>(get_u32(p + (4 * i)));
    }
    block.voxels.resize(get_u32(p + 12));
    p += kPreviewBlockHeaderBytes;
    for (PreviewVoxel& v : block.voxels) {
      v = get_voxel(p);
      p += kPreviewVoxelBytes;
    }
  }
  return d;
}

Result<std::vector<std::uint8_t>> merge_preview_deltas(const std::uint8_t* queued,
                                                       std::size_t queued_size,
                                                       const std::uint8_t* incoming,
                                                       std::size_t incoming_size) {
  FE_ASSIGN_OR_RETURN(const DeltaIndex queued_index, index_delta(queued, queued_size));
  FE_ASSIGN_OR_RETURN(const DeltaIndex incoming_index, index_delta(incoming, incoming_size));
  const Header& q = queued_index.header;
  const Header& in = incoming_index.header;
  if (in.first != q.last + 1) {
    return bad("cannot merge delta " + std::to_string(in.first) + " after delta " +
               std::to_string(q.last));
  }
  if (!in.reset && (in.epoch != q.epoch || in.voxel_mm != q.voxel_mm)) {
    return bad("a delta of another epoch or voxel size must reset");
  }
  std::vector<const BlockRange*> kept;
  std::size_t size = kHeaderBytes;
  if (!in.reset) {
    std::unordered_set<std::uint64_t> replaced;
    replaced.reserve(incoming_index.blocks.size());
    for (const BlockRange& r : incoming_index.blocks) {
      replaced.insert(r.key);
    }
    for (const BlockRange& r : queued_index.blocks) {
      if (replaced.count(r.key) == 0) {
        kept.push_back(&r);
        size += r.size;
      }
    }
  }
  size += incoming_size - kHeaderBytes;
  std::vector<std::uint8_t> bytes(size);
  put_header(bytes.data(),
             Header{in.frame, in.epoch, q.reset || in.reset, in.voxel_mm, q.first, in.last,
                    static_cast<std::uint32_t>(kept.size() + incoming_index.blocks.size())});
  std::size_t pos = kHeaderBytes;
  for (const BlockRange* r : kept) {
    std::memcpy(bytes.data() + pos, queued + r->offset, r->size);
    pos += r->size;
  }
  std::memcpy(bytes.data() + pos, incoming + kHeaderBytes, incoming_size - kHeaderBytes);
  return bytes;
}

std::uint64_t preview_block_hash(const PreviewBlock& block) {
  std::uint64_t h = kFnvOffset;
  const auto mix = [&h](const std::uint8_t* p, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
      h = (h ^ p[i]) * kFnvPrime;
    }
  };
  std::array<std::uint8_t, kPreviewVoxelBytes> buffer{};
  for (std::size_t i = 0; i < 3; ++i) {
    put_u32(buffer.data() + (4 * i), static_cast<std::uint32_t>(block.coord[i]));
  }
  mix(buffer.data(), 12);
  for (const PreviewVoxel& v : block.voxels) {
    put_voxel(buffer.data(), v);
    mix(buffer.data(), buffer.size());
  }
  return h;
}

std::uint64_t preview_digest(const std::vector<PreviewBlock>& blocks) {
  std::uint64_t sum = 0;
  for (const PreviewBlock& b : blocks) {
    sum += preview_block_hash(b);
  }
  return sum;
}

}  // namespace fe::scanner
