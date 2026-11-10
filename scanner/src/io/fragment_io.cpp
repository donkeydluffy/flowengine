// Fragment encoding and the fragment store file (flowengine_scanner/fragments.h).
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "flowengine/status.h"

#include "binary_io.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::kF64;
using detail::kU32;
using detail::kU64;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kFragmentMagic = "FEFR";
constexpr std::string_view kWhat = "fragment";
constexpr std::string_view kStoreMagic = "FEFS";
constexpr std::string_view kEntryMagic = "FRAG";
constexpr std::string_view kIndexMagic = "FIDX";
constexpr std::string_view kEndMagic = "FEND";
constexpr std::size_t kStoreHeaderBytes = 8;
constexpr std::size_t kEntryHeaderBytes = 16;
constexpr std::size_t kFooterBytes = 24;
constexpr std::size_t kIndexEntryBytes = (2 * kU32) + (3 * kU64) + (3 * kU32) + kU64;
constexpr std::size_t kMarkerBytes = kU32 + (3 * kF64) + kU32;
constexpr std::size_t kBlockHeaderBytes = 4 * kU32;
constexpr std::int32_t kMaxRecordBlock = 1 << 16;

void put_u32(std::uint8_t* p, std::uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) {
    p[i] = static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU);
  }
}
void put_u64(std::uint8_t* p, std::uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) {
    p[i] = static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU);
  }
}
std::uint32_t get_u32(const std::uint8_t* p) {
  std::uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) {
    v |= static_cast<std::uint32_t>(p[i]) << (8U * i);
  }
  return v;
}
std::uint64_t get_u64(const std::uint8_t* p) {
  std::uint64_t v = 0;
  for (unsigned i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(p[i]) << (8U * i);
  }
  return v;
}

Status data_loss(const std::string& path, const std::string& what) {
  return {StatusCode::DataLoss, "fragment store '" + path + "': " + what};
}

void write_index_entry(Writer& w, const FragmentIndexEntry& e) {
  w.u32(e.id);
  w.u32(e.world_epoch);
  w.u64(e.first_frame);
  w.u64(e.last_frame);
  w.u64(e.offset);
  w.u32(e.size);
  w.u32(e.records);
  w.u32(e.markers);
  w.u64(e.checksum);
}

FragmentIndexEntry read_index_entry(Reader& r) {
  FragmentIndexEntry e;
  e.id = r.u32();
  e.world_epoch = r.u32();
  e.first_frame = r.u64();
  e.last_frame = r.u64();
  e.offset = r.u64();
  e.size = r.u32();
  e.records = r.u32();
  e.markers = r.u32();
  e.checksum = r.u64();
  return e;
}

// 64-bit seek and tell (stores outgrow a 32-bit long on Windows).
int seek64(std::FILE* file, std::uint64_t offset, int whence) {
#ifdef _WIN32
  return _fseeki64(file, static_cast<__int64>(offset), whence);
#else
  return fseeko(file, static_cast<off_t>(offset), whence);
#endif
}

std::int64_t tell64(std::FILE* file) {
#ifdef _WIN32
  return _ftelli64(file);
#else
  return static_cast<std::int64_t>(ftello(file));
#endif
}

// Reads `size` bytes at `offset` of `file`.
Status read_at(std::FILE* file, std::uint64_t offset, std::uint8_t* out, std::size_t size,
               const std::string& path) {
  if (seek64(file, offset, SEEK_SET) != 0 || std::fread(out, 1, size, file) != size) {
    return data_loss(
        path, "cannot read " + std::to_string(size) + " bytes at offset " + std::to_string(offset));
  }
  return {};
}

// The index entry of a fragment payload at `offset` (header fields only).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): payload size, its offset, its checksum.
Result<FragmentIndexEntry> entry_of(const std::uint8_t* payload, std::size_t size,
                                    std::uint64_t offset, std::uint64_t checksum) {
  FE_ASSIGN_OR_RETURN(const Fragment f, decode_fragment(payload, size));
  FragmentIndexEntry e;
  e.id = f.id;
  e.world_epoch = f.world_epoch;
  e.first_frame = f.first_frame;
  e.last_frame = f.last_frame;
  e.offset = offset;
  e.size = static_cast<std::uint32_t>(size);
  e.records = static_cast<std::uint32_t>(f.record_count());
  e.markers = static_cast<std::uint32_t>(f.markers.size());
  e.checksum = checksum;
  return e;
}

struct FileCloser {
  std::FILE* file;
  FileCloser(const FileCloser&) = delete;
  FileCloser& operator=(const FileCloser&) = delete;
  FileCloser(FileCloser&&) = delete;
  FileCloser& operator=(FileCloser&&) = delete;
  ~FileCloser() {
    if (file != nullptr) {
      std::fclose(file);
    }
  }
};

Result<std::uint64_t> file_size_of(std::FILE* file, const std::string& path) {
  if (seek64(file, 0, SEEK_END) != 0) {
    return data_loss(path, "cannot seek");
  }
  const std::int64_t size = tell64(file);
  if (size < 0) {
    return data_loss(path, "cannot tell the size");
  }
  return static_cast<std::uint64_t>(size);
}

Result<std::FILE*> open_for_reading(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return not_found_error("fragment store '" + path + "': cannot open (" +
                           std::string(std::strerror(errno)) + ")");
  }
  return file;
}

// The records of one block (the block header is read).
Status decode_records(Reader& r, std::uint32_t count, FragmentBlock& b) {
  const std::uint8_t* p = r.bytes(count * kFragmentRecordBytes);
  b.records.resize(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    const std::uint8_t* q = p + (i * kFragmentRecordBytes);
    const auto field = [q](std::size_t k) {
      return static_cast<std::uint16_t>(q[2 * k] | (q[(2 * k) + 1] << 8U));
    };
    FragmentRecord& rec = b.records[i];
    rec.offset = {field(0), field(1), field(2)};
    rec.view = {field(3), field(4)};
    rec.weight = field(5);
    if (rec.weight == 0) {
      return invalid_argument_error("fragment: record with weight 0");
    }
  }
  return {};
}

Status decode_block(Reader& r, FragmentBlock& b) {
  b.coord = {r.i32(), r.i32(), r.i32()};
  const std::uint32_t count = r.u32();
  if (!r.ok() || count == 0 || count > r.remaining() / kFragmentRecordBytes) {
    return invalid_argument_error("fragment: bad record count");
  }
  for (const std::int32_t c : b.coord) {
    if (c < -kMaxRecordBlock || c >= kMaxRecordBlock) {
      return invalid_argument_error("fragment: block coordinate out of range");
    }
  }
  return decode_records(r, count, b);
}

Status decode_markers(Reader& r, std::vector<FragmentMarker>& markers) {
  const std::uint32_t count = r.u32();
  if (!r.ok() || count > r.remaining() / kMarkerBytes) {
    return invalid_argument_error("fragment: marker count exceeds the data");
  }
  markers.resize(count);
  std::unordered_set<std::uint32_t> ids;
  for (FragmentMarker& m : markers) {
    m.id = r.u32();
    m.position = r.vec3();
    m.observations = r.u32();
    if (!ids.insert(m.id).second) {
      return invalid_argument_error("fragment: marker " + std::to_string(m.id) + " listed twice");
    }
  }
  return {};
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): data size, then the hash seed.
std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size, std::uint64_t seed) noexcept {
  constexpr std::uint64_t kPrime = 0x100000001b3ULL;
  std::uint64_t h = seed;
  for (std::size_t i = 0; i < size; ++i) {
    h ^= data[i];
    h *= kPrime;
  }
  return h;
}

std::vector<std::uint8_t> encode_fragment(const Fragment& fragment) {
  Writer w;
  w.reserve(64 + (fragment.markers.size() * kMarkerBytes) +
            (fragment.blocks.size() * kBlockHeaderBytes) +
            (fragment.record_count() * kFragmentRecordBytes));
  w.magic(kFragmentMagic);
  w.u32(kFragmentFormatVersion);
  w.u32(fragment.id);
  w.u32(fragment.world_epoch);
  w.u64(fragment.first_frame);
  w.u64(fragment.last_frame);
  w.u32(fragment.frames);
  w.f64(fragment.voxel_mm);
  w.u32(static_cast<std::uint32_t>(fragment.markers.size()));
  for (const FragmentMarker& m : fragment.markers) {
    w.u32(m.id);
    w.vec3(m.position);
    w.u32(m.observations);
  }
  w.u32(static_cast<std::uint32_t>(fragment.blocks.size()));
  std::array<std::uint8_t, kFragmentRecordBytes> bytes{};
  for (const FragmentBlock& b : fragment.blocks) {
    w.i32(b.coord[0]);
    w.i32(b.coord[1]);
    w.i32(b.coord[2]);
    w.u32(static_cast<std::uint32_t>(b.records.size()));
    for (const FragmentRecord& r : b.records) {
      const std::array<std::uint16_t, 6> fields = {r.offset[0], r.offset[1], r.offset[2],
                                                   r.view[0],   r.view[1],   r.weight};
      for (std::size_t i = 0; i < fields.size(); ++i) {
        bytes[2 * i] = static_cast<std::uint8_t>(fields[i] & 0xFFU);
        bytes[(2 * i) + 1] = static_cast<std::uint8_t>(fields[i] >> 8U);
      }
      w.raw(bytes.data(), bytes.size());
    }
  }
  return w.take();
}

Result<Fragment> decode_fragment(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kFragmentMagic, kFragmentFormatVersion, kWhat));
  Fragment f;
  f.id = r.u32();
  f.world_epoch = r.u32();
  f.first_frame = r.u64();
  f.last_frame = r.u64();
  f.frames = r.u32();
  f.voxel_mm = r.f64();
  if (!r.ok()) {
    return invalid_argument_error("fragment: truncated header");
  }
  if (!(f.voxel_mm > 0) || f.first_frame > f.last_frame) {
    return invalid_argument_error("fragment: bad voxel size or frame range");
  }
  FE_RETURN_IF_ERROR(decode_markers(r, f.markers));
  const std::uint32_t blocks = r.u32();
  if (!r.ok() || blocks > r.remaining() / kBlockHeaderBytes) {
    return invalid_argument_error("fragment: block count exceeds the data");
  }
  f.blocks.resize(blocks);
  for (FragmentBlock& b : f.blocks) {
    FE_RETURN_IF_ERROR(decode_block(r, b));
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return f;
}

// ---- FragmentStoreWriter ----

FragmentStoreWriter::FragmentStoreWriter(FragmentStoreWriter&& other) noexcept
    : file_(std::exchange(other.file_, nullptr)),
      path_(std::move(other.path_)),
      offset_(other.offset_),
      finished_(other.finished_),
      index_(std::move(other.index_)) {}

FragmentStoreWriter& FragmentStoreWriter::operator=(FragmentStoreWriter&& other) noexcept {
  if (this != &other) {
    abandon();
    file_ = std::exchange(other.file_, nullptr);
    path_ = std::move(other.path_);
    offset_ = other.offset_;
    finished_ = other.finished_;
    index_ = std::move(other.index_);
  }
  return *this;
}

FragmentStoreWriter::~FragmentStoreWriter() {
  abandon();
}

void FragmentStoreWriter::abandon() noexcept {
  if (file_ != nullptr) {
    std::fclose(file_);
    file_ = nullptr;
  }
}

Status FragmentStoreWriter::write(const void* data, std::size_t size) {
  if (std::fwrite(data, 1, size, file_) != size) {
    return internal_error("fragment store '" + path_ + "': write failed (" +
                          std::string(std::strerror(errno)) + ")");
  }
  offset_ += size;
  return {};
}

Status FragmentStoreWriter::open(const std::string& path) {
  abandon();
  path_ = path;
  offset_ = 0;
  finished_ = false;
  index_.clear();
  file_ = std::fopen(path.c_str(), "wb");
  if (file_ == nullptr) {
    return internal_error("fragment store '" + path + "': cannot create (" +
                          std::string(std::strerror(errno)) + ")");
  }
  std::array<std::uint8_t, kStoreHeaderBytes> header{};
  std::memcpy(header.data(), kStoreMagic.data(), 4);
  put_u32(header.data() + 4, kFragmentStoreFormatVersion);
  FE_RETURN_IF_ERROR(write(header.data(), header.size()));
  return std::fflush(file_) == 0 ? Status() : internal_error("fragment store: flush failed");
}

Status FragmentStoreWriter::append(const std::uint8_t* payload, std::size_t size) {
  if (file_ == nullptr || finished_) {
    return failed_precondition_error("fragment store: not open");
  }
  if (size > 0xFFFFFFFFULL) {
    return invalid_argument_error("fragment store: fragment larger than 4 GiB");
  }
  const std::uint64_t checksum = fnv1a64(payload, size);
  FE_ASSIGN_OR_RETURN(const FragmentIndexEntry entry,
                      entry_of(payload, size, offset_ + kEntryHeaderBytes, checksum));
  std::array<std::uint8_t, kEntryHeaderBytes> header{};
  std::memcpy(header.data(), kEntryMagic.data(), 4);
  put_u32(header.data() + 4, static_cast<std::uint32_t>(size));
  put_u64(header.data() + 8, checksum);
  FE_RETURN_IF_ERROR(write(header.data(), header.size()));
  FE_RETURN_IF_ERROR(write(payload, size));
  if (std::fflush(file_) != 0) {
    return internal_error("fragment store '" + path_ + "': flush failed");
  }
  index_.push_back(entry);
  return {};
}

Status FragmentStoreWriter::finish() {
  if (file_ == nullptr || finished_) {
    return failed_precondition_error("fragment store: not open");
  }
  Writer w;
  w.magic(kIndexMagic);
  w.u32(static_cast<std::uint32_t>(index_.size()));
  for (const FragmentIndexEntry& e : index_) {
    write_index_entry(w, e);
  }
  const std::vector<std::uint8_t> index = w.take();
  const std::uint64_t index_offset = offset_;
  FE_RETURN_IF_ERROR(write(index.data(), index.size()));
  std::array<std::uint8_t, kFooterBytes> footer{};
  put_u64(footer.data(), index_offset);
  put_u64(footer.data() + 8, fnv1a64(index.data(), index.size()));
  put_u32(footer.data() + 16, static_cast<std::uint32_t>(index_.size()));
  std::memcpy(footer.data() + 20, kEndMagic.data(), 4);
  FE_RETURN_IF_ERROR(write(footer.data(), footer.size()));
  if (std::fflush(file_) != 0) {
    return internal_error("fragment store '" + path_ + "': flush failed");
  }
#ifdef _WIN32
  const int synced = _commit(_fileno(file_));
#else
  const int synced = fsync(fileno(file_));
#endif
  const int closed = std::fclose(file_);
  file_ = nullptr;
  if (synced != 0 || closed != 0) {
    return internal_error("fragment store '" + path_ + "': sync or close failed");
  }
  finished_ = true;
  return {};
}

// ---- FragmentStoreReader ----

namespace {

// The index block ("FIDX" to the footer) of a finished store: `count` entries (from the
// footer), each payload after the previous one and before the index.
// NOLINTBEGIN(bugprone-easily-swappable-parameters): entry count, then the index offset.
Result<std::vector<FragmentIndexEntry>> parse_index(const std::vector<std::uint8_t>& index,
                                                    std::uint32_t footer_count,
                                                    std::uint64_t index_offset,
                                                    const std::string& path) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  Reader r(index.data(), index.size());
  if (!r.magic(kIndexMagic)) {
    return data_loss(path, "bad index magic");
  }
  const std::uint32_t count = r.u32();
  if (!r.ok() || count != footer_count || count > r.remaining() / kIndexEntryBytes) {
    return data_loss(path, "bad index count");
  }
  std::vector<FragmentIndexEntry> entries;
  entries.reserve(count);
  std::uint64_t previous_end = kStoreHeaderBytes;
  for (std::uint32_t i = 0; i < count; ++i) {
    const FragmentIndexEntry e = read_index_entry(r);
    if (e.offset < previous_end + kEntryHeaderBytes || e.size > index_offset ||
        e.offset > index_offset - e.size) {
      return data_loss(path, "index entry " + std::to_string(i) + " out of range or overlapping");
    }
    previous_end = e.offset + e.size;
    entries.push_back(e);
  }
  if (!r.ok() || r.remaining() != 0) {
    return data_loss(path, "bad index size");
  }
  return entries;
}

}  // namespace

Result<FragmentStoreReader> FragmentStoreReader::open(const std::string& path) {
  FE_ASSIGN_OR_RETURN(std::FILE * raw, open_for_reading(path));
  const FileCloser closer{raw};
  FragmentStoreReader reader;
  reader.path_ = path;
  FE_ASSIGN_OR_RETURN(reader.size_, file_size_of(raw, path));
  if (reader.size_ < kStoreHeaderBytes + kFooterBytes) {
    return data_loss(path, "too short for a finished store");
  }
  std::array<std::uint8_t, kStoreHeaderBytes> header{};
  FE_RETURN_IF_ERROR(read_at(raw, 0, header.data(), header.size(), path));
  if (std::memcmp(header.data(), kStoreMagic.data(), 4) != 0 || get_u32(header.data() + 4) == 0 ||
      get_u32(header.data() + 4) > kFragmentStoreFormatVersion) {
    return data_loss(path, "not a fragment store (bad magic or version)");
  }
  std::array<std::uint8_t, kFooterBytes> footer{};
  FE_RETURN_IF_ERROR(read_at(raw, reader.size_ - kFooterBytes, footer.data(), footer.size(), path));
  if (std::memcmp(footer.data() + 20, kEndMagic.data(), 4) != 0) {
    return data_loss(path, "no footer (unfinished store; recover() reads it)");
  }
  const std::uint64_t index_offset = get_u64(footer.data());
  const std::uint64_t index_end = reader.size_ - kFooterBytes;
  if (index_offset < kStoreHeaderBytes || index_offset > index_end) {
    return data_loss(path, "index offset out of range");
  }
  std::vector<std::uint8_t> index(static_cast<std::size_t>(index_end - index_offset));
  FE_RETURN_IF_ERROR(read_at(raw, index_offset, index.data(), index.size(), path));
  if (fnv1a64(index.data(), index.size()) != get_u64(footer.data() + 8)) {
    return data_loss(path, "index checksum mismatch");
  }
  FE_ASSIGN_OR_RETURN(reader.index_,
                      parse_index(index, get_u32(footer.data() + 16), index_offset, path));
  return reader;
}

Result<FragmentStoreReader> FragmentStoreReader::recover(const std::string& path) {
  FE_ASSIGN_OR_RETURN(std::FILE * raw, open_for_reading(path));
  const FileCloser closer{raw};
  FragmentStoreReader reader;
  reader.path_ = path;
  FE_ASSIGN_OR_RETURN(reader.size_, file_size_of(raw, path));
  std::array<std::uint8_t, kStoreHeaderBytes> header{};
  if (reader.size_ < kStoreHeaderBytes ||
      !read_at(raw, 0, header.data(), header.size(), path).ok() ||
      std::memcmp(header.data(), kStoreMagic.data(), 4) != 0) {
    return data_loss(path, "not a fragment store");
  }
  std::uint64_t offset = kStoreHeaderBytes;
  std::vector<std::uint8_t> payload;
  while (offset + kEntryHeaderBytes <= reader.size_) {
    std::array<std::uint8_t, kEntryHeaderBytes> entry{};
    if (!read_at(raw, offset, entry.data(), entry.size(), path).ok() ||
        std::memcmp(entry.data(), kEntryMagic.data(), 4) != 0) {
      break;
    }
    const std::uint32_t size = get_u32(entry.data() + 4);
    const std::uint64_t checksum = get_u64(entry.data() + 8);
    if (offset + kEntryHeaderBytes + size > reader.size_) {
      break;
    }
    payload.resize(size);
    if (!read_at(raw, offset + kEntryHeaderBytes, payload.data(), size, path).ok() ||
        fnv1a64(payload.data(), size) != checksum) {
      break;
    }
    Result<FragmentIndexEntry> e =
        entry_of(payload.data(), size, offset + kEntryHeaderBytes, checksum);
    if (!e.ok()) {
      break;
    }
    reader.index_.push_back(*e);
    offset += kEntryHeaderBytes + size;
  }
  return reader;
}

Result<std::vector<std::uint8_t>> FragmentStoreReader::read(std::size_t i) const {
  if (i >= index_.size()) {
    return out_of_range_error("fragment store: no entry " + std::to_string(i));
  }
  const FragmentIndexEntry& e = index_[i];
  FE_ASSIGN_OR_RETURN(std::FILE * raw, open_for_reading(path_));
  const FileCloser closer{raw};
  std::vector<std::uint8_t> payload(e.size);
  FE_RETURN_IF_ERROR(read_at(raw, e.offset, payload.data(), payload.size(), path_));
  if (fnv1a64(payload.data(), payload.size()) != e.checksum) {
    return data_loss(path_, "checksum mismatch in fragment " + std::to_string(e.id));
  }
  return payload;
}

Result<Fragment> FragmentStoreReader::fragment(std::size_t i) const {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> payload, read(i));
  Result<Fragment> f = decode_fragment(payload.data(), payload.size());
  if (!f.ok()) {
    return data_loss(path_, f.status().message());
  }
  return f;
}

Result<std::vector<FragmentMarker>> FragmentStoreReader::markers(std::size_t i) const {
  if (i >= index_.size()) {
    return out_of_range_error("fragment store: no entry " + std::to_string(i));
  }
  const FragmentIndexEntry& e = index_[i];
  // Magic, version, id, epoch, first and last frame, frames, voxel size, marker count.
  constexpr std::size_t kHeaderBytes = (6 * kU32) + (3 * kU64);
  const std::size_t size =
      std::min<std::size_t>(e.size, kHeaderBytes + (std::size_t{e.markers} * kMarkerBytes));
  FE_ASSIGN_OR_RETURN(std::FILE * raw, open_for_reading(path_));
  const FileCloser closer{raw};
  std::vector<std::uint8_t> prefix(size);
  FE_RETURN_IF_ERROR(read_at(raw, e.offset, prefix.data(), prefix.size(), path_));
  Reader r(prefix.data(), prefix.size());
  std::vector<FragmentMarker> markers;
  Status status = check_header(r, kFragmentMagic, kFragmentFormatVersion, kWhat);
  if (status.ok()) {
    const std::uint32_t id = r.u32();
    const std::uint32_t epoch = r.u32();
    r.bytes((2 * kU64) + kU32 + kF64);
    status = !r.ok() || id != e.id || epoch != e.world_epoch
                 ? invalid_argument_error("header does not match the index")
                 : decode_markers(r, markers);
  }
  if (status.ok() && markers.size() != e.markers) {
    status = invalid_argument_error("marker count does not match the index");
  }
  if (!status.ok()) {
    return data_loss(path_,
                     "fragment " + std::to_string(e.id) + ": " + std::string(status.message()));
  }
  return markers;
}

}  // namespace fe::scanner
