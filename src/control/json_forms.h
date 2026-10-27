// JSON forms of Control API results, shared by the commands (commands.cpp) and the
// diagnostic bundle (diagnostics.cpp). Member names are the C++ member names in
// lowerCamelCase, enumerations their C++ enumerator names, as in documents.
#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/control/control.h"
#include "flowengine/cpu.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::control::detail {

text::JsonValue string_json(std::string_view text);
text::JsonValue capabilities_json(const EngineCapabilities& capabilities);
text::JsonValue domain_metrics_json(const DomainMetrics& domain);
text::JsonValue topology_json(const CpuTopology& topology);
// A node type as the graph editor needs it: ports, parameters and Input Groups.
text::JsonValue node_type_json(const NodeDescriptor& descriptor);
text::JsonValue node_metrics_json(const NodeMetrics& node);
// A node's warmup report: state, estimatedNs, done, total, fraction (null when the total is
// unknown), elapsedNs.
text::JsonValue warmup_json(const WarmupInfo& warmup);
// A node's Deadline Hint outcomes (NodeMetrics::deadline).
text::JsonValue deadline_metrics_json(const DeadlineMetrics& deadline);
text::JsonValue edge_metrics_json(const EdgeMetrics& edge);
text::JsonValue progress_json(const RunProgress& progress);
// Revision cutover and Domain update reports (docs/control-api.md).
text::JsonValue cutover_report_json(const CutoverReport& report);
text::JsonValue membership_report_json(const MembershipReport& report);
text::JsonValue domain_update_json(const DomainUpdateReport& report);
text::JsonValue deployment_json(const DeploymentInfo& info);
text::JsonValue plan_run_json(const PlanRunInfo& info);
text::JsonValue plan_run_result_json(const PlanRunResult& result);
// `directory` is the recording's directory under the recording root (its name, as
// recording.start took it), never its path under the data directory; nor is the stopReason's.
text::JsonValue recording_json(const RecordingInfo& info);
text::JsonValue document_info_json(const DocumentInfo& info);
text::JsonValue operation_record_json(const OperationRecord& record);
text::JsonValue config_commit_json(const ConfigCommit& commit);
text::JsonValue provenance_json(const ParamProvenance& provenance);
text::JsonValue param_set_json(const ParamSet& params);
// Debug sessions (docs/control-api.md "Debugging"); payload bytes as lowercase hex.
text::JsonValue breakpoint_json(const BreakpointInfo& info);
text::JsonValue debug_stop_json(const DebugStop& stop);
text::JsonValue debug_session_json(const DebugSessionInfo& info);
text::JsonValue debug_event_json(const DebugEvent& event);
text::JsonValue packet_view_json(const PacketView& view);
text::JsonValue inspection_json(const Inspection& inspection);
// {"code": "<StatusCode name>", "message"}.
text::JsonValue status_json(const Status& status);
text::JsonValue repro_bundle_json(const ReproBundleInfo& info);

// `value` with every string (keys included) passed through `plane.redact()`, and the
// values of members whose key names a credential replaced by "[REDACTED]" whatever their
// type, unless they are SecretRef objects. Keys are split into words (at '_', '-', '.' and
// camelCase; any case): a word containing "password" or "secret", a last word ending in
// "token" ("accessToken", "authtoken"; not "max_tokens" or "tokenCount"), or an API key
// ("apiKey", "x-api-key").
text::JsonValue redact_json(const ControlPlane& plane, const text::JsonValue& value);
// The same rules with `redact` (null = no string replacement) in place of plane.redact().
text::JsonValue redact_json(const text::JsonValue& value,
                            const std::function<std::string(std::string_view)>& redact);

// A packet written for a debug intervention (docs/control-api.md "Packet intervention"):
// {"header": {packetId, streamKey, sequence (or frame), eventTimeNs, ingestTimeNs, schemaId,
// schemaVersion, configEpoch}, "metadata": {key: bool | integer | number | string},
// "payloads": [{"hex": "<hex digits>"}]} (each member optional), at most
// kMaxDebugPacketBytes of payload. InvalidArgument naming the member at fault.
Result<Packet> packet_from_json(const text::JsonValue& value);

// `text` with every occurrence of `path` replaced by `name`: how Control API responses name a
// directory under the data directory (a recording or a repro bundle under the recording
// root), as recording::RecorderOptions::name does in the recorder's events. Unchanged when
// `path` is empty or is `name`.
std::string name_path(std::string text, const std::string& path, const std::string& name);
Status name_path(const Status& status, const std::string& path, const std::string& name);

}  // namespace fe::control::detail
