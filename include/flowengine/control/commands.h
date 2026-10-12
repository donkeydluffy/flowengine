// JSON commands of the Control API (optional module fe_control): the one binding of
// flowengine/control/control.h that fe_service (POST /v1/<command>) and the flowengine CLI
// (flowengine control) share. docs/control-api.md lists every command with its arguments
// and result.
//
// A command takes a JSON object of arguments and returns a JSON value. dispatch() looks the
// command up, checks the caller's permission (PermissionDenied, audited, before the
// arguments are read), converts the arguments, calls the ControlPlane method and converts
// the result. Unknown members of the arguments are rejected (InvalidArgument naming them),
// like unknown fields of documents.
#pragma once

#include <string_view>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/event.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::control {

struct CommandInfo {
  // "documents.publish", "deployments.start", ...
  std::string_view name;
  Permission permission = Permission::Read;
  std::string_view summary;
};

// Every command, by name.
const std::vector<CommandInfo>& commands();
// nullptr for an unknown name.
const CommandInfo* find_command(std::string_view name) noexcept;

// Runs `command` for `caller` with `args` (an object; null = no arguments). NotFound for an
// unknown command, PermissionDenied, InvalidArgument for bad arguments, the method's error
// otherwise.
Result<text::JsonValue> dispatch(ControlPlane& plane, const Principal& caller,
                                 std::string_view command, const text::JsonValue& args);

// JSON forms shared with the event stream: {"code": "NotFound", "message": "..."} and one
// event (strings redacted through `plane`).
text::JsonValue status_to_json(const Status& status);
text::JsonValue event_to_json(const ControlPlane& plane, const Event& event);

}  // namespace fe::control
