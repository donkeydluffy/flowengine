// Payload codecs (flowengine/codec.h): the registry and the built-in "fe.lz" codec, an LZ77
// block compressor in the manner of LZ4's block format, self-written. The byte format is
// specified in docs/recording-format.md "Codec fe.lz"; in short:
//
//   header   mode u8 (0 = stored, 1 = sequences) | raw length u64 (little-endian)
//   stored   the raw bytes
//   sequences  { token u8 | [literal length extension] | literals | offset u16 | [match length
//              extension] }*, the last sequence ending after its literals
//
// The decoder is written for hostile input: the raw length is checked against the caller's
// bound and against the most the body could produce (255 bytes per byte) before anything is
// allocated; every length extension stops once it passes the bytes the output still lacks;
// literals are checked against both the input left and the output left, offsets against the
// output written so far, match lengths against the output left; and every loop iteration
// consumes at least one input byte, so it always ends. Anything else is DataLoss.
#include "flowengine/codec.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

namespace fe {

namespace {

constexpr std::uint8_t kModeStored = 0;
constexpr std::uint8_t kModeSequences = 1;
// Mode and raw length.
constexpr std::size_t kHeaderBytes = 9;
constexpr std::size_t kMinMatch = 4;
constexpr std::size_t kMaxOffset = 65535;
// Nibble value that announces a length extension.
constexpr std::size_t kNibbleMax = 15;
constexpr std::uint8_t kExtensionMore = 255;
// Output bytes one body byte can produce at most (a match length extension byte).
constexpr std::uint64_t kMaxExpansion = 255;
// Inputs below this are stored: no sequence could pay for its token and offset.
constexpr std::size_t kMinCompressBytes = 16;
// Larger inputs are stored: the hash table keeps 32-bit positions.
constexpr std::uint64_t kMaxCompressBytes = std::numeric_limits<std::uint32_t>::max();
// Misses before the search starts skipping bytes (1 more per 2^kSkipShift misses), which
// keeps incompressible input fast.
constexpr unsigned kSkipShift = 6;

std::uint32_t load32(const std::uint8_t* p) noexcept {
  return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
         (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
}

std::uint64_t load_u64(const std::uint8_t* p) noexcept {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < sizeof(value); ++i) {
    value |= static_cast<std::uint64_t>(p[i]) << (8U * i);
  }
  return value;
}

void put_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
  for (std::size_t i = 0; i < sizeof(value); ++i) {
    out.push_back(static_cast<std::uint8_t>(value >> (8U * i)));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the mode, then the raw length.
void put_header(std::vector<std::uint8_t>& out, std::uint8_t mode, std::uint64_t raw) {
  out.push_back(mode);
  put_u64(out, raw);
}

// The extension of a length whose nibble is 15: `extra` = length - 15.
void put_extension(std::vector<std::uint8_t>& out, std::size_t extra) {
  while (extra >= kExtensionMore) {
    out.push_back(kExtensionMore);
    extra -= kExtensionMore;
  }
  out.push_back(static_cast<std::uint8_t>(extra));
}

// Bytes at `a` and `b` (a < b) that are equal, from `from`, up to `available`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): where to start, then the bound.
std::size_t match_length(const std::uint8_t* a, const std::uint8_t* b, std::size_t from,
                         std::size_t available) noexcept {
  std::size_t n = from;
  while (n + sizeof(std::uint64_t) <= available) {
    std::uint64_t x = 0;
    std::uint64_t y = 0;
    std::memcpy(&x, a + n, sizeof(x));
    std::memcpy(&y, b + n, sizeof(y));
    if (x != y) {
      break;
    }
    n += sizeof(std::uint64_t);
  }
  while (n < available && a[n] == b[n]) {
    ++n;
  }
  return n;
}

unsigned hash_bits(std::size_t size) noexcept {
  if (size < (std::size_t{1} << 12U)) {
    return 10;
  }
  return size < (std::size_t{1} << 16U) ? 12 : 14;
}

std::uint32_t hash_of(std::uint32_t value, unsigned bits) noexcept {
  return (value * 2654435761U) >> (32U - bits);
}

class Sequences {
 public:
  explicit Sequences(std::vector<std::uint8_t>& out) noexcept : out_(&out) {}

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): count, offset, match as in the format.
  void emit(const std::uint8_t* literals, std::size_t count, std::size_t offset,
            std::size_t match) {
    const std::size_t token = out_->size();
    out_->push_back(0);
    std::uint8_t nibbles = 0;
    if (count >= kNibbleMax) {
      nibbles = static_cast<std::uint8_t>(kNibbleMax << 4U);
      put_extension(*out_, count - kNibbleMax);
    } else {
      nibbles = static_cast<std::uint8_t>(count << 4U);
    }
    out_->insert(out_->end(), literals, literals + count);
    if (match != 0) {
      out_->push_back(static_cast<std::uint8_t>(offset & 0xFFU));
      out_->push_back(static_cast<std::uint8_t>(offset >> 8U));
      const std::size_t extra = match - kMinMatch;
      if (extra >= kNibbleMax) {
        nibbles = static_cast<std::uint8_t>(nibbles | kNibbleMax);
        put_extension(*out_, extra - kNibbleMax);
      } else {
        nibbles = static_cast<std::uint8_t>(nibbles | extra);
      }
    }
    (*out_)[token] = nibbles;
  }

  std::size_t size() const noexcept { return out_->size(); }

 private:
  std::vector<std::uint8_t>* out_;
};

void store(const std::uint8_t* data, std::size_t size, std::vector<std::uint8_t>& output) {
  output.clear();
  output.reserve(kHeaderBytes + size);
  put_header(output, kModeStored, size);
  output.insert(output.end(), data, data + size);
}

class LzCodec final : public Codec {
 public:
  std::string_view name() const noexcept override { return kLzCodecName; }
  std::uint32_t version() const noexcept override { return 1; }

  Status encode(const std::uint8_t* data, std::size_t size,
                std::vector<std::uint8_t>& output) const override {
    if (size < kMinCompressBytes || size > kMaxCompressBytes) {
      store(data, size, output);
      return {};
    }
    output.clear();
    output.reserve(kHeaderBytes + size);
    put_header(output, kModeSequences, size);
    // Larger than storing: give up and store.
    const std::size_t give_up = kHeaderBytes + size;
    const unsigned bits = hash_bits(size);
    std::vector<std::uint32_t> table(std::size_t{1} << bits, 0);
    Sequences sequences(output);
    const std::size_t last = size - kMinMatch;  // the last position a 4-byte read fits
    std::size_t anchor = 0;
    std::size_t p = 0;
    std::size_t misses = 0;
    while (p <= last) {
      const std::uint32_t value = load32(data + p);
      std::uint32_t& slot = table[hash_of(value, bits)];
      const std::size_t candidate = slot;
      slot = static_cast<std::uint32_t>(p);
      if (candidate >= p || p - candidate > kMaxOffset || load32(data + candidate) != value) {
        ++misses;
        p += 1 + (misses >> kSkipShift);
        continue;
      }
      misses = 0;
      std::size_t start = p;
      std::size_t from = candidate;
      std::size_t length = match_length(data + from, data + start, kMinMatch, size - start);
      // Extend backwards over literals that also match.
      while (start > anchor && from > 0 && data[start - 1] == data[from - 1]) {
        --start;
        --from;
        ++length;
      }
      sequences.emit(data + anchor, start - anchor, start - from, length);
      p = start + length;
      anchor = p;
      if (sequences.size() >= give_up) {
        store(data, size, output);
        return {};
      }
      // The position two bytes before the end of the match seeds the table for repeats.
      if (p >= 2 && p - 2 <= last) {
        table[hash_of(load32(data + p - 2), bits)] = static_cast<std::uint32_t>(p - 2);
      }
    }
    if (anchor < size) {
      sequences.emit(data + anchor, size - anchor, 0, 0);
    }
    if (output.size() >= give_up) {
      store(data, size, output);
    }
    return {};
  }

  Status decode(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                std::vector<std::uint8_t>& output) const override {
    output.clear();
    const Status status = decode_into(data, size, max_output, output);
    if (!status.ok()) {
      output.clear();
    }
    return status;
  }

 private:
  static Status decode_into(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                            std::vector<std::uint8_t>& output);
};

Status corrupt(const std::string& what) {
  return {StatusCode::DataLoss, "fe.lz: " + what};
}

// Decodes the sequences of a body into an output of its raw length (already allocated): the
// input `in[0, size)` is read at `at_`, the output `out[0, length)` written at `written_`.
class SequenceDecoder {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the input, then the output.
  SequenceDecoder(const std::uint8_t* in, std::size_t size, std::uint8_t* out,
                  std::size_t length) noexcept
      : in_(in), size_(size), out_(out), length_(length) {}

  Status run() {
    while (written_ < length_) {
      if (at_ == size_) {
        return corrupt("input ends after " + std::to_string(written_) + " of " +
                       std::to_string(length_) + " bytes");
      }
      const std::uint8_t token = in_[at_++];
      FE_RETURN_IF_ERROR(literals(token));
      if (written_ == length_) {
        // The last sequence: literals only.
        if ((token & 0x0FU) != 0) {
          return corrupt("match after the end of the output");
        }
        break;
      }
      FE_RETURN_IF_ERROR(match(token));
    }
    if (at_ != size_) {
      return corrupt(std::to_string(size_ - at_) + " bytes after the end of the output");
    }
    return {};
  }

 private:
  // Adds a length extension to `length`: false when the input ends first or the length passes
  // the bytes the output still lacks.
  bool extension(std::size_t& length) noexcept {
    const std::size_t cap = length_ - written_;
    std::uint8_t byte = kExtensionMore;
    while (byte == kExtensionMore) {
      if (at_ == size_) {
        return false;
      }
      byte = in_[at_++];
      length += byte;
      if (length > cap) {
        return false;
      }
    }
    return true;
  }

  Status literals(std::uint8_t token) {
    std::size_t count = token >> 4U;
    if (count == kNibbleMax && !extension(count)) {
      return corrupt("bad literal length at input byte " + std::to_string(at_));
    }
    if (count > length_ - written_ || count > size_ - at_) {
      return corrupt("literals overrun at input byte " + std::to_string(at_));
    }
    if (count != 0) {
      std::memcpy(out_ + written_, in_ + at_, count);
    }
    at_ += count;
    written_ += count;
    return {};
  }

  Status match(std::uint8_t token) {
    if (size_ - at_ < 2) {
      return corrupt("input ends inside an offset");
    }
    const std::size_t offset =
        static_cast<std::size_t>(in_[at_]) | (static_cast<std::size_t>(in_[at_ + 1]) << 8U);
    at_ += 2;
    if (offset == 0 || offset > written_) {
      return corrupt("offset " + std::to_string(offset) + " outside the " +
                     std::to_string(written_) + " bytes written");
    }
    std::size_t length = kMinMatch + (token & 0x0FU);
    if ((token & 0x0FU) == kNibbleMax && !extension(length)) {
      return corrupt("bad match length at input byte " + std::to_string(at_));
    }
    if (length > length_ - written_) {
      return corrupt("match overruns the output at input byte " + std::to_string(at_));
    }
    std::uint8_t* to = out_ + written_;
    const std::uint8_t* from = to - offset;
    if (offset >= length) {
      std::memcpy(to, from, length);
    } else {
      // Overlapping: a repeat of the last `offset` bytes. What is written repeats them too, so
      // each copy can take twice as much from `from` as the last (never past `to`).
      for (std::size_t done = 0; done < length;) {
        const std::size_t n = std::min(offset + done, length - done);
        std::memcpy(to + done, from, n);
        done += n;
      }
    }
    written_ += length;
    return {};
  }

  const std::uint8_t* in_;
  std::size_t size_;
  std::uint8_t* out_;
  std::size_t length_;
  std::size_t at_ = 0;
  std::size_t written_ = 0;
};

Status LzCodec::decode_into(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                            std::vector<std::uint8_t>& output) {
  if (data == nullptr || size < kHeaderBytes) {
    return corrupt("input of " + std::to_string(size) + " bytes has no header");
  }
  const std::uint8_t mode = data[0];
  const std::uint64_t raw = load_u64(data + 1);
  const std::size_t body = size - kHeaderBytes;
  if (raw > max_output) {
    return corrupt("decodes to " + std::to_string(raw) + " bytes, more than the " +
                   std::to_string(max_output) + " expected");
  }
  const auto length = static_cast<std::size_t>(raw);
  const std::uint8_t* in = data + kHeaderBytes;
  if (mode == kModeStored) {
    if (body != length) {
      return corrupt("stored block of " + std::to_string(body) + " bytes, the header says " +
                     std::to_string(length));
    }
    output.assign(in, in + body);
    return {};
  }
  if (mode != kModeSequences) {
    return corrupt("unknown mode " + std::to_string(mode));
  }
  // Checked before anything is allocated: no body produces more than 255 bytes per byte.
  if (raw / kMaxExpansion > body) {
    return corrupt(std::to_string(body) + " bytes cannot decode to " + std::to_string(raw));
  }
  output.resize(length);
  return SequenceDecoder(in, body, output.data(), length).run();
}

bool valid_codec_name(std::string_view name) noexcept {
  constexpr std::size_t kMaxName = 64;
  if (name.empty() || name.size() > kMaxName) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-';
  });
}

}  // namespace

std::shared_ptr<const Codec> lz_codec() {
  static const std::shared_ptr<const Codec> kCodec = std::make_shared<LzCodec>();
  return kCodec;
}

CodecRegistry::CodecRegistry() {
  const std::shared_ptr<const Codec> lz = lz_codec();
  codecs_.emplace(std::string(lz->name()), lz);
}

Status CodecRegistry::register_codec(std::shared_ptr<const Codec> codec) {
  if (codec == nullptr) {
    return invalid_argument_error("codec must not be null");
  }
  const std::string name(codec->name());
  if (!valid_codec_name(name)) {
    return invalid_argument_error("codec name '" + name +
                                  "' must be 1..64 letters, digits, '.', '_' or '-'");
  }
  if (codec->version() == 0) {
    return invalid_argument_error("codec '" + name + "': version must be >= 1");
  }
  const std::scoped_lock lock(mutex_);
  const auto found = codecs_.find(name);
  if (found != codecs_.end()) {
    if (found->second == codec) {
      return {};
    }
    return {StatusCode::AlreadyExists, "codec '" + name + "' is already registered"};
  }
  if (name.rfind("fe.", 0) == 0) {
    return invalid_argument_error("codec name '" + name +
                                  "' is reserved for the codecs shipped with the SDK");
  }
  codecs_.emplace(name, std::move(codec));
  return {};
}

std::shared_ptr<const Codec> CodecRegistry::find(std::string_view name) const {
  const std::scoped_lock lock(mutex_);
  const auto found = codecs_.find(name);
  return found != codecs_.end() ? found->second : nullptr;
}

std::vector<std::shared_ptr<const Codec>> CodecRegistry::codecs() const {
  const std::scoped_lock lock(mutex_);
  std::vector<std::shared_ptr<const Codec>> out;
  out.reserve(codecs_.size());
  for (const auto& entry : codecs_) {
    out.push_back(entry.second);
  }
  return out;
}

Status CodecRegistry::bind(std::uint32_t schema_id, std::string_view codec) {
  if (schema_id == 0) {
    return invalid_argument_error("schema id must not be 0");
  }
  const std::scoped_lock lock(mutex_);
  if (codecs_.find(codec) == codecs_.end()) {
    return not_found_error("codec '" + std::string(codec) + "' is not registered");
  }
  bindings_[schema_id] = std::string(codec);
  return {};
}

Status CodecRegistry::unbind(std::uint32_t schema_id) {
  const std::scoped_lock lock(mutex_);
  if (bindings_.erase(schema_id) == 0) {
    return not_found_error("schema " + std::to_string(schema_id) + " is not bound to a codec");
  }
  return {};
}

std::vector<CodecBinding> CodecRegistry::bindings() const {
  const std::scoped_lock lock(mutex_);
  std::vector<CodecBinding> out;
  out.reserve(bindings_.size());
  for (const auto& [schema, codec] : bindings_) {
    out.push_back(CodecBinding{schema, codec});
  }
  return out;
}

}  // namespace fe
