// Chunk codecs of recordings (flowengine/recording/recording.h): a RecordingCodec over any
// fe::Codec (flowengine/codec.h), the SDK's "fe.lz" under its reserved chunk codec id, and the
// bounded decode every reader calls.
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/codec.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

namespace fe::recording {

namespace {

class CodecAdapter final : public RecordingCodec {
 public:
  CodecAdapter(std::shared_ptr<const Codec> codec, std::uint32_t id) noexcept
      : codec_(std::move(codec)), id_(id) {}

  std::uint32_t id() const noexcept override { return id_; }
  std::string_view name() const noexcept override { return codec_->name(); }
  std::uint32_t version() const noexcept override { return codec_->version(); }
  Status encode(const std::vector<std::uint8_t>& input,
                std::vector<std::uint8_t>& output) override {
    return codec_->encode(input.data(), input.size(), output);
  }
  Status decode(const std::vector<std::uint8_t>& input,
                std::vector<std::uint8_t>& output) override {
    return codec_->decode(input.data(), input.size(), std::numeric_limits<std::size_t>::max(),
                          output);
  }
  Status decode_bounded(const std::vector<std::uint8_t>& input, std::size_t max_output,
                        std::vector<std::uint8_t>& output) override {
    return codec_->decode(input.data(), input.size(), max_output, output);
  }

 private:
  std::shared_ptr<const Codec> codec_;
  std::uint32_t id_;
};

}  // namespace

Status RecordingCodec::decode_bounded(const std::vector<std::uint8_t>& input,
                                      std::size_t max_output, std::vector<std::uint8_t>& output) {
  FE_RETURN_IF_ERROR(decode(input, output));
  if (output.size() > max_output) {
    output.clear();
    return {StatusCode::DataLoss, "codec '" + std::string(name()) + "' decoded more than " +
                                      std::to_string(max_output) + " bytes"};
  }
  return {};
}

std::shared_ptr<RecordingCodec> chunk_codec(std::shared_ptr<const Codec> codec, std::uint32_t id) {
  if (codec == nullptr) {
    return nullptr;
  }
  return std::make_shared<CodecAdapter>(std::move(codec), id);
}

std::shared_ptr<RecordingCodec> lz_chunk_codec() {
  static const std::shared_ptr<RecordingCodec> kCodec = chunk_codec(lz_codec(), kLzChunkCodecId);
  return kCodec;
}

}  // namespace fe::recording
