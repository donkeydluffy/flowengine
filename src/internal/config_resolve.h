// Parameter resolution along the override chain (flowengine/config.h) shared by graph
// building, instantiation, transactions and operations.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/status.h"

namespace fe::detail {

// nullptr when `specs` declares no `id`.
const ParamSpec* find_spec(const std::vector<ParamSpec>& specs, std::string_view id) noexcept;

// Checks every value of one override layer: NotFound for an undeclared ID, check_param()
// otherwise. `where` prefixes messages ("graph 'g': node 'n': deployment value").
Status check_layer(const std::vector<ParamSpec>& specs, const ParamSet& layer,
                   const std::string& where);

// The layers of one node above the type defaults.
struct ParamLayers {
  ParamSet graph;
  ParamSet deployment;
  ParamSet run;
  ParamSet runtime;
};

// The effective value of every declared parameter (SecretRefs kept): the highest layer that
// sets it, else the default. InvalidArgument names a parameter no layer sets. `where` (may be
// empty) prefixes the message.
Result<ParamSet> effective_values(const std::vector<ParamSpec>& specs, const ParamLayers& layers,
                                  const std::string& where);

// Resolves SecretRefs through `resolver` and converts integers of Double parameters.
// FailedPrecondition when a secret cannot be resolved (the message names the reference,
// never a value).
Result<ParamSet> resolve_values(const std::vector<ParamSpec>& specs, const ParamSet& effective,
                                const SecretResolver& resolver, const std::string& where);

// Arguments of an operation: defaults applied, checked, secrets resolved.
Result<ParamSet> resolve_arguments(const std::vector<ParamSpec>& specs, const ParamSet& args,
                                   const SecretResolver& resolver, const std::string& where);

// "id=value, ..." in ID order; SecretRefs appear by name only, and values of `specs`
// declared sensitive are redacted (as "<redacted>") if they are not references.
std::string param_summary(const std::vector<ParamSpec>& specs, const ParamSet& values);
// 64-bit FNV-1a (16 hex digits) of param_summary().
std::string param_digest(const std::vector<ParamSpec>& specs, const ParamSet& values);

std::uint64_t fnv1a(std::string_view text, std::uint64_t seed = 1469598103934665603ULL) noexcept;

}  // namespace fe::detail
