# Plugin SDK: dynamic library plugins

A plugin is a shared library that provides node types to FlowEngine through a pure C ABI
(PRD §15.2). Plugin node types have the same descriptor and lifecycle as local C++ node
types (FR-PLUGIN-001): the engine wraps each one in an ordinary `fe::Node`, so scheduling,
Input Groups, checkpoints, freeze, operations, metrics and events treat it the same way.

| File | Who uses it |
|---|---|
| `include/flowengine/plugin/abi.h` | the ABI itself: C99, no C++ or third-party types, no exceptions |
| `include/flowengine/plugin_sdk.h` | plugin authors in C++ (header-only, links nothing from FlowEngine) |
| `include/flowengine/plugin_loader.h` | hosts: `fe::PluginLoader`, `fe::sha256_file` (module `fe_plugins`) |
| `examples/plugin/` | an example plugin and a run plan that uses it |

Build option `FE_WITH_PLUGINS` is ON on Windows, macOS and Linux and OFF on Android and iOS
(PRD §21). `fe_core` never depends on it. `EngineCapabilities::dynamic_plugins` is true when
the loader is linked into the program.

## Writing a plugin

In C++, derive from `fe::plugin::Node`, describe the type in a static `describe()`, and
export the manifest:

```cpp
#include "flowengine/plugin_sdk.h"

class Gain : public fe::plugin::Node {
 public:
  static fe::plugin::Status describe(const fe_host_api& api, fe_descriptor_builder* b);
  fe::plugin::Status process(fe_process_ctx* ctx) override;
};

FE_PLUGIN_ENTRY { return fe::plugin::manifest<Gain>("acme.gain", "1.0.0", "Acme"); }
```

The helper fills in the compatibility fields (ABI version, platform, architecture, pointer
size, build mode, host table size) from the plugin's own build. It catches every C++
exception in every callback and returns it as `FE_STATUS_INTERNAL` with the exception's
message, so no exception reaches the host. Build the plugin with hidden symbol visibility
(see `examples/CMakeLists.txt`). A plugin can also be written in plain C against `abi.h`;
`tests/plugins/c_plugin.c` is a complete example.

Optional capabilities are negotiated by extension ID, like CLAP extensions. A node type
returns its tables from `get_extension()`: `FE_NODE_EXT_STATE` (required for stateful node
types), `FE_NODE_EXT_OPERATIONS` (required when the type declares operations),
`FE_NODE_EXT_FREEZE`, `FE_NODE_EXT_CONFIG_UPDATE` and `FE_NODE_EXT_PARAM_VALIDATOR`. A
plugin lists the host extensions it cannot work without in its manifest. The loader refuses
a plugin when a required extension is missing or when a descriptor and its extensions do
not agree.

## Ownership and zero copy

Packets and buffers cross the boundary as opaque handles to the engine's
reference-counted objects. Payload bytes are never copied (FR-PLUGIN-011).

| Handle | Rule |
|---|---|
| received as a parameter, or returned by a `proc_`/`ctx_`/`op_`/`params_`/`packet_` query | borrowed: valid until the callback returns; never release it |
| returned by `*_retain`, `*_create`, `*_acquire`, `*_publish`, `*_finish`, `packet_payload_buffer` | owned: release it exactly once (`*_release` / `builder_destroy`) |
| passed to `lease_publish` or `builder_finish` | consumed: do not use it again |

`proc_emit` shares the packet and leaves the caller's handle untouched. The host counts
every owned handle per plugin. `fe::plugin::Owned<...>` releases a handle in its
destructor.

## Loading

`fe::PluginLoader::load(path)` makes these checks, in this order, before any plugin code
runs (`plugin_loader.h` lists the status code of each):

1. Safe mode (`allow_dynamic_loading = false`, FR-SEC-010).
2. SHA-256 allowlist, if configured (FR-SEC-005). The digest is computed before the library
   is opened, with the platform API: CommonCrypto on Apple, CNG (BCrypt) on Windows, and
   the kernel crypto API (`AF_ALG`) on Linux. FlowEngine has no cryptography of its own. If
   the platform cannot hash, a configured allowlist refuses every load with
   `Unimplemented`; it is never skipped.
3. The OS loader, then the `fe_plugin_entry` export and the manifest: ABI version,
   platform, architecture, pointer size, build mode (debug or release, see
   `FE_PLUGIN_BUILD_CURRENT`), host table size and required host extensions (FR-PLUGIN-012).
4. `init()`, then every node type's descriptor, which is validated exactly like a local
   node type's.

The library is hashed and then opened by path, so the allowlist holds only while nobody
less trusted than the process can write the plugin directory. A library serves one
`PluginLoader` at a time: a second loader in the same process refuses it with
`AlreadyExists`, because every load of a library shares its static state.

The library's static initializers run when the OS loader opens it, before step 3. Dynamic
libraries are trusted in-process code (FR-SEC-006). Run untrusted plugins in a separate
process.

`unload(name)` refuses while node instances, graph revisions (they keep copies of the
node factories) or plugin-owned handles exist, and reports what remains (FR-PLUGIN-013).
The CLI loads plugins for `validate`, `report`, `diff`, `run` and `types` with
`--plugin <library>`. Documents refer to plugin node types by type ID, the same way as to
local types.

## Versioning (NFR-COMP-002)

`FE_PLUGIN_ABI_VERSION` (`fe::kPluginAbiVersion`) is independent of the SDK version. The
policy is:

- Appending a member to a struct that carries `struct_size`, or adding an extension ID,
  is compatible. The reader checks `struct_size`, and the plugin's `host_api_size` tells
  the host which table the plugin expects.
- Any other change increments the ABI version. The new loader keeps accepting the
  previous version (`fe::kOldestPluginAbiVersion`) and adapts it until the next increment.
  Plugins older than that must be rebuilt against the new header. The loader names both
  versions when it refuses a plugin.
- `fe_plugin_entry` and the first two manifest members (`struct_size`, `abi_version`) never
  change. A loader can therefore always read a plugin's ABI version.

Version 1 is the first ABI, so there is no previous version yet.

## Not in ABI version 1

- `ExternalAsync` node types (deferred completion). The loader refuses them with
  `Unimplemented`.
- Custom matchers in plugin Input Groups (only the built-in matchers are available).
- Artifact export from plugin nodes during a Finalize freeze. `prepare_freeze` and
  `abort_freeze` are supported.
- State migrators for older state schema versions.
- Code signing beyond the SHA-256 allowlist.
- An explicit calling convention: the ABI uses the platform's default C convention, so on
  32-bit Windows neither side may change it (`/Gz`, `/Gr`). x64 and ARM64 have only one
  convention.
