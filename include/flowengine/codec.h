// Payload codecs (FR-DATA-032, FR-DATA-022, FR-REC-005): named, versioned byte transforms,
// registered per NodeRegistry (NodeRegistry::codecs()) and bound to data types by schema ID.
//
// Where they apply:
// - Process plugin and remote node connections (protocol 8, docs/plugin-sdk.md "Codecs"):
//   the engine offers the codecs of the registry its loader registers into and the bindings
//   in force when the plugin is loaded or the peer connected; the host answers with the ones
//   it has too (same name and version). The payloads of a packet whose PacketHeader::
//   schema_id is bound to a shared codec then cross the connection encoded, both ways,
//   unless the connection shares memory (encoding would defeat it). An older peer shares
//   none: payloads cross as before.
// - Recordings: a codec compresses whole chunks (flowengine/recording/recording.h,
//   recording::chunk_codec()); format 1.6 names each codec and its version.
//
// The SDK ships one codec, "fe.lz" (lz_codec()): a self-written LZ77 block compressor with
// no third-party code, whose byte format docs/recording-format.md "Codec fe.lz" specifies.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

namespace fe {

// A codec. Implementations are stateless or thread-safe: encode() and decode() may run on
// several threads at once.
class Codec {
 public:
  Codec() = default;
  virtual ~Codec() = default;
  Codec(const Codec&) = delete;
  Codec& operator=(const Codec&) = delete;
  Codec(Codec&&) = delete;
  Codec& operator=(Codec&&) = delete;

  // Stable name: 1..64 characters of letters, digits, '.', '_' and '-'. Names starting
  // with "fe." are reserved for the codecs shipped with the SDK.
  virtual std::string_view name() const noexcept = 0;
  // Version of the encoded format (>= 1). Peers share a codec only with the same version;
  // a recording names the version it was written with.
  virtual std::uint32_t version() const noexcept = 0;
  // Replaces `output` with the encoding of the `size` bytes at `data`.
  virtual Status encode(const std::uint8_t* data, std::size_t size,
                        std::vector<std::uint8_t>& output) const = 0;
  // Replaces `output` with the decoding of the `size` bytes at `data`, at most `max_output`
  // bytes. DataLoss for input that is not a valid encoding or decodes to more than
  // `max_output` bytes. Must never read outside the input, nor allocate or write more than
  // `max_output` bytes, whatever the input.
  virtual Status decode(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                        std::vector<std::uint8_t>& output) const = 0;
};

// "fe.lz", version 1. Encoding never fails and adds at most 9 bytes to incompressible input
// (it is then stored as is); decoding checks every length against the input and the output
// bound before it copies or allocates.
inline constexpr std::string_view kLzCodecName = "fe.lz";
std::shared_ptr<const Codec> lz_codec();

// A data type bound to a codec: payloads of packets with this PacketHeader::schema_id.
struct CodecBinding {
  std::uint32_t schema_id = 0;
  std::string codec;
};

// Thread-safe registry of codecs and of the data types bound to them. It holds the codecs
// shipped with the SDK from the start; no data type is bound to any codec until bind().
class CodecRegistry {
 public:
  CodecRegistry();
  ~CodecRegistry() = default;
  CodecRegistry(const CodecRegistry&) = delete;
  CodecRegistry& operator=(const CodecRegistry&) = delete;
  CodecRegistry(CodecRegistry&&) = delete;
  CodecRegistry& operator=(CodecRegistry&&) = delete;

  // InvalidArgument for a null codec, a malformed or reserved ("fe.") name or version 0;
  // AlreadyExists for another codec of the same name (registering the same object again
  // succeeds).
  Status register_codec(std::shared_ptr<const Codec> codec);
  // nullptr when not registered.
  std::shared_ptr<const Codec> find(std::string_view name) const;
  // Registered codecs by name.
  std::vector<std::shared_ptr<const Codec>> codecs() const;

  // Binds the data type `schema_id` (not 0: packets without a schema are never encoded) to
  // the registered codec `codec`, replacing an earlier binding. NotFound for a codec that is
  // not registered. Connections established later use it (see the top of this file).
  Status bind(std::uint32_t schema_id, std::string_view codec);
  // NotFound when the data type is not bound.
  Status unbind(std::uint32_t schema_id);
  // Bindings by ascending schema ID.
  std::vector<CodecBinding> bindings() const;

 private:
  mutable std::mutex mutex_;
  std::map<std::string, std::shared_ptr<const Codec>, std::less<>> codecs_;
  std::map<std::uint32_t, std::string> bindings_;
};

}  // namespace fe
