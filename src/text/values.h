// JSON encoders/decoders of the values documents are made of.
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/packet.h"
#include "flowengine/text/json.h"

#include "text/codec.h"

namespace fe::text::detail {

// Parameter values (see flowengine/text/documents.h). `expected` converts to a declared
// type where the JSON form allows it.
JsonValue encode_param_value(const ParamValue& value);
std::optional<ParamValue> decode_param_value(Decoder& decoder, const JsonValue& value,
                                             const std::string& path,
                                             std::optional<ParamType> expected);
JsonValue encode_params(const ParamSet& params);
// `specs` (may be null) gives the declared types.
ParamSet decode_params(Decoder& decoder, const JsonValue* value, const std::string& path,
                       const std::vector<ParamSpec>* specs);
JsonValue encode_overlay(const ConfigOverlay& overlay);
ConfigOverlay decode_overlay(Decoder& decoder, const JsonValue* value, const std::string& path);

JsonValue encode_metadata_value(const MetadataValue& value);
std::optional<MetadataValue> decode_metadata_value(Decoder& decoder, const JsonValue& value,
                                                   const std::string& path);
JsonValue encode_metadata(const Metadata& metadata);
void decode_metadata(Decoder& decoder, const JsonValue* value, const std::string& path,
                     Metadata& out);

JsonValue encode_packet(const Packet& packet, bool all, Decoder& errors, const std::string& path);
Packet decode_packet(Decoder& decoder, const JsonValue& value, const std::string& path);

JsonValue encode_budget(const MatcherBudget& budget, bool all);
MatcherBudget decode_budget(Decoder& decoder, const JsonValue* value, const std::string& path);

// The configuration a group's text form starts from: the matcher's factory defaults.
InputGroupConfig base_group_config(MatcherKind matcher);
JsonValue encode_group_config(const InputGroupConfig& config, bool all, Decoder& errors,
                              const std::string& path);
InputGroupConfig decode_group_config(Decoder& decoder, const JsonValue& value,
                                     const std::string& path);

bool same_edge_options(const EdgeOptions& a, const EdgeOptions& b) noexcept;
JsonValue encode_edge_options(const EdgeOptions& options, bool all, Decoder& errors,
                              const std::string& path);
EdgeOptions decode_edge_options(Decoder& decoder, const JsonValue& value, const std::string& path);

}  // namespace fe::text::detail
