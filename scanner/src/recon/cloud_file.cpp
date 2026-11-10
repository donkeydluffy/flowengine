// The cloud encoding, in memory and in scratch files, and the cloud reference payload
// (flowengine_scanner/finalize.h).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "../io/binary_io.h"
#include "../io/file_stream.h"
#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kCloudMagic = "FECL";
constexpr std::string_view kCloudRefMagic = "FECR";
constexpr std::size_t kCloudVoxelBytes = 32;
constexpr std::size_t kCloudBlockHeaderBytes = 16;
// Magic, version, voxel size; the block count follows.
constexpr std::size_t kCloudCountOffset = 16;
constexpr std::size_t kCloudHeaderBytes = 20;
constexpr std::int32_t kMaxBlockCoord = 1 << 17;
constexpr std::size_t kScanChunk = std::size_t{4} << 20U;

void put_f32(Writer& w, float f) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof bits);
  w.u32(bits);
}

float get_f32(Reader& r) {
  const std::uint32_t bits = r.u32();
  float f = 0;
  std::memcpy(&f, &bits, sizeof f);
  return f;
}

void encode_block(Writer& w, const PreviewBlock& b) {
  w.i32(b.coord[0]);
  w.i32(b.coord[1]);
  w.i32(b.coord[2]);
  w.u32(static_cast<std::uint32_t>(b.voxels.size()));
  for (const PreviewVoxel& v : b.voxels) {
    w.u32(static_cast<std::uint32_t>(v.index) | (static_cast<std::uint32_t>(v.frames) << 16U));
    for (const float f : v.position) {
      put_f32(w, f);
    }
    for (const float f : v.normal) {
      put_f32(w, f);
    }
    put_f32(w, v.weight);
  }
}

// The block header: coordinate and voxel count.
Status decode_block_header(Reader& r, PreviewBlock& b, std::uint32_t& count) {
  b.coord = {r.i32(), r.i32(), r.i32()};
  count = r.u32();
  if (!r.ok() || count == 0 || count > kGridBlockVoxels) {
    return invalid_argument_error("cloud: bad voxel count");
  }
  for (const std::int32_t c : b.coord) {
    if (c < -kMaxBlockCoord || c >= kMaxBlockCoord) {
      return invalid_argument_error("cloud: block coordinate out of range");
    }
  }
  return {};
}

Status decode_block(Reader& r, PreviewBlock& b) {
  std::uint32_t count = 0;
  FE_RETURN_IF_ERROR(decode_block_header(r, b, count));
  if (count > r.remaining() / kCloudVoxelBytes) {
    return invalid_argument_error("cloud: bad voxel count");
  }
  b.voxels.resize(count);
  int previous = -1;
  for (PreviewVoxel& v : b.voxels) {
    const std::uint32_t head = r.u32();
    v.index = static_cast<std::uint16_t>(head & 0xFFFFU);
    v.frames = static_cast<std::uint16_t>(head >> 16U);
    for (float& f : v.position) {
      f = get_f32(r);
    }
    for (float& f : v.normal) {
      f = get_f32(r);
    }
    v.weight = get_f32(r);
    if (v.index >= kGridBlockVoxels || static_cast<int>(v.index) <= previous) {
      return invalid_argument_error("cloud: voxel indices not increasing");
    }
    previous = v.index;
  }
  return {};
}

void put_string(Writer& w, const std::string& s) {
  w.u32(static_cast<std::uint32_t>(s.size()));
  w.raw(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());  // NOLINT(*-reinterpret-cast)
}

bool get_string(Reader& r, std::string& out) {
  const std::uint32_t size = r.u32();
  if (!r.ok() || size > r.remaining()) {
    return false;
  }
  const std::uint8_t* bytes = r.bytes(size);
  out.assign(reinterpret_cast<const char*>(bytes), size);  // NOLINT(*-reinterpret-cast)
  return true;
}

}  // namespace

std::size_t Cloud::voxel_count() const noexcept {
  std::size_t n = 0;
  for (const PreviewBlock& b : blocks) {
    n += b.voxels.size();
  }
  return n;
}

std::uint64_t cloud_file_bytes(std::uint64_t blocks, std::uint64_t voxels) noexcept {
  return kCloudHeaderBytes + (blocks * kCloudBlockHeaderBytes) + (voxels * kCloudVoxelBytes);
}

std::vector<std::uint8_t> encode_cloud(const Cloud& cloud) {
  Writer w;
  w.reserve(cloud_file_bytes(cloud.blocks.size(), cloud.voxel_count()));
  w.magic(kCloudMagic);
  w.u32(kCloudFormatVersion);
  w.f64(cloud.voxel_mm);
  w.u32(static_cast<std::uint32_t>(cloud.blocks.size()));
  for (const PreviewBlock& b : cloud.blocks) {
    encode_block(w, b);
  }
  return w.take();
}

Result<Cloud> decode_cloud(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kCloudMagic, kCloudFormatVersion, "cloud"));
  Cloud cloud;
  cloud.voxel_mm = r.f64();
  const std::uint32_t blocks = r.u32();
  if (!r.ok() || !(cloud.voxel_mm > 0) || blocks > r.remaining() / kCloudBlockHeaderBytes) {
    return invalid_argument_error("cloud: bad header");
  }
  cloud.blocks.resize(blocks);
  for (PreviewBlock& b : cloud.blocks) {
    FE_RETURN_IF_ERROR(decode_block(r, b));
  }
  FE_RETURN_IF_ERROR(check_end(r, "cloud"));
  return cloud;
}

Status CloudView::read_block(std::size_t i, PreviewBlock& out) {
  out = cloud_->blocks[i];
  return {};
}

Status CloudCollector::add_block(const PreviewBlock& block) {
  cloud.blocks.push_back(block);
  return {};
}

// ---- Cloud reference ----

std::vector<std::uint8_t> encode_cloud_ref(const CloudFileRef& ref) {
  Writer w;
  w.magic(kCloudRefMagic);
  w.u32(kCloudRefFormatVersion);
  w.f64(ref.voxel_mm);
  w.u64(ref.blocks);
  w.u64(ref.voxels);
  w.u64(ref.bytes);
  put_string(w, ref.path);
  put_string(w, ref.keep_path);
  put_string(w, ref.scratch_prefix);
  return w.take();
}

Result<CloudFileRef> decode_cloud_ref(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kCloudRefMagic, kCloudRefFormatVersion, "cloud_ref"));
  CloudFileRef ref;
  ref.voxel_mm = r.f64();
  ref.blocks = r.u64();
  ref.voxels = r.u64();
  ref.bytes = r.u64();
  if (!get_string(r, ref.path) || !get_string(r, ref.keep_path) ||
      !get_string(r, ref.scratch_prefix) || !(ref.voxel_mm > 0)) {
    return invalid_argument_error("cloud_ref: bad content");
  }
  FE_RETURN_IF_ERROR(check_end(r, "cloud_ref"));
  return ref;
}

// ---- Cloud files ----

struct CloudFileWriter::File {
  detail::OutFile out;
};

CloudFileWriter::CloudFileWriter() : file_(std::make_unique<File>()) {}
CloudFileWriter::~CloudFileWriter() = default;

Status CloudFileWriter::open(const std::string& path, double voxel_mm) {
  blocks_ = 0;
  voxels_ = 0;
  FE_RETURN_IF_ERROR(file_->out.open(path));
  Writer w;
  w.magic(kCloudMagic);
  w.u32(kCloudFormatVersion);
  w.f64(voxel_mm);
  w.u32(0);
  const std::vector<std::uint8_t> header = w.take();
  file_->out.write(header.data(), header.size());
  return {};
}

Status CloudFileWriter::add_block(const PreviewBlock& block) {
  Writer w;
  w.reserve(kCloudBlockHeaderBytes + (block.voxels.size() * kCloudVoxelBytes));
  encode_block(w, block);
  const std::vector<std::uint8_t> bytes = w.take();
  file_->out.write(bytes.data(), bytes.size());
  ++blocks_;
  voxels_ += block.voxels.size();
  return file_->out.status();
}

Status CloudFileWriter::finish() {
  if (blocks_ > 0xFFFFFFFFU) {
    return out_of_range_error("cloud file: more than 2^32 blocks");
  }
  Writer w;
  w.u32(static_cast<std::uint32_t>(blocks_));
  const std::vector<std::uint8_t> count = w.take();
  file_->out.patch(kCloudCountOffset, count.data(), count.size());
  return file_->out.close();
}

std::uint64_t CloudFileWriter::bytes() const noexcept {
  return file_->out.bytes();
}

struct CloudFileReader::File {
  detail::InFile in;
  std::string path;
};

namespace {

// The voxel size and block count of a cloud file's header; the error says what is wrong.
Result<std::pair<double, std::uint32_t>> read_cloud_header(detail::InFile& in, std::uint64_t size) {
  if (size < kCloudHeaderBytes) {
    return invalid_argument_error("truncated header");
  }
  std::vector<std::uint8_t> bytes(kCloudHeaderBytes);
  FE_RETURN_IF_ERROR(in.read_at(0, bytes.data(), kCloudHeaderBytes));
  Reader header(bytes.data(), bytes.size());
  FE_RETURN_IF_ERROR(check_header(header, kCloudMagic, kCloudFormatVersion, "cloud"));
  const double voxel_mm = header.f64();
  const std::uint32_t blocks = header.u32();
  if (!(voxel_mm > 0)) {
    return invalid_argument_error("bad voxel size");
  }
  return std::make_pair(voxel_mm, blocks);
}

}  // namespace

CloudFileReader::CloudFileReader() : file_(std::make_unique<File>()) {}
CloudFileReader::~CloudFileReader() = default;

Status CloudFileReader::open(const std::string& path) {
  file_->path = path;
  index_.clear();
  voxels_ = 0;
  FE_RETURN_IF_ERROR(file_->in.open(path));
  const std::uint64_t size = file_->in.size();
  const auto corrupt = [&path](const std::string& what) {
    return Status{StatusCode::DataLoss, "cloud file '" + path + "': " + what};
  };
  Result<std::pair<double, std::uint32_t>> header = read_cloud_header(file_->in, size);
  if (!header.ok()) {
    return header.status().code() == StatusCode::InvalidArgument
               ? corrupt(std::string(header.status().message()))
               : header.status();
  }
  voxel_mm_ = header->first;
  const std::uint32_t blocks = header->second;
  index_.reserve(blocks);
  // The block headers, read in chunks of the file in order.
  std::vector<std::uint8_t> chunk;
  std::uint64_t window = 0;
  std::uint64_t offset = kCloudHeaderBytes;
  while (offset < size) {
    if (offset + kCloudBlockHeaderBytes > window + chunk.size()) {
      window = offset;
      chunk.resize(static_cast<std::size_t>(std::min<std::uint64_t>(kScanChunk, size - offset)));
      if (chunk.size() < kCloudBlockHeaderBytes) {
        return corrupt("truncated block at " + std::to_string(offset));
      }
      FE_RETURN_IF_ERROR(file_->in.read_at(offset, chunk.data(), chunk.size()));
    }
    Reader r(chunk.data() + (offset - window), kCloudBlockHeaderBytes);
    PreviewBlock b;
    std::uint32_t count = 0;
    const Status block = decode_block_header(r, b, count);
    const std::uint64_t end = offset + kCloudBlockHeaderBytes + (count * kCloudVoxelBytes);
    if (!block.ok() || end > size) {
      return corrupt("bad block at " + std::to_string(offset));
    }
    index_.push_back(Entry{b.coord, count, offset});
    voxels_ += count;
    offset = end;
  }
  if (index_.size() != blocks) {
    return corrupt(std::to_string(index_.size()) + " blocks, the header says " +
                   std::to_string(blocks));
  }
  return {};
}

Status CloudFileReader::read_block(std::size_t i, PreviewBlock& out) {
  const Entry& e = index_[i];
  buffer_.resize(kCloudBlockHeaderBytes + (e.voxels * kCloudVoxelBytes));
  FE_RETURN_IF_ERROR(file_->in.read_at(e.offset, buffer_.data(), buffer_.size()));
  Reader r(buffer_.data(), buffer_.size());
  const Status status = decode_block(r, out);
  if (!status.ok()) {
    return {StatusCode::DataLoss,
            "cloud file '" + file_->path + "': " + std::string(status.message())};
  }
  return {};
}

}  // namespace fe::scanner
