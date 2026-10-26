/* Test plugin "fe.test.c", written in C99 against flowengine/plugin/abi.h only. Building
 * it is the C-compiler check of the ABI header; loading it proves the ABI is usable from C.
 *   fe.test.c_forward  forwards its input unchanged (zero copy) and adds the size of the
 *                      payloads it read in place to its instance's byte count. */
#include "flowengine/plugin/abi.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const fe_host_api* g_api = NULL;

typedef struct forward_node {
  uint64_t bytes_seen;
} forward_node;

static void set_message(fe_error* error, const char* message) {
  size_t n;
  if (error == NULL) {
    return;
  }
  n = strlen(message);
  if (n >= FE_ERROR_MESSAGE_SIZE) {
    n = FE_ERROR_MESSAGE_SIZE - 1;
  }
  memcpy(error->message, message, n);
  error->message[n] = '\0';
}

static uint32_t forward_describe(const fe_host_api* api, fe_descriptor_builder* builder,
                                 fe_error* error) {
  fe_node_info info;
  fe_port_desc port;
  uint32_t code;
  memset(&info, 0, sizeof(info));
  info.struct_size = sizeof(info);
  info.type_id = "fe.test.c_forward";
  info.display_name = "C forward";
  info.version_major = 1;
  info.concurrency_model = 1; /* InstanceSerial */
  info.concurrency_limit = 1;
  info.thread_model = 1; /* NodeManaged: placement is reported to cover its entry thread only */
  info.state_schema_version = 1;
  info.repeatable = 1;
  code = api->desc_set_info(builder, &info, error);
  if (code != FE_STATUS_OK) {
    return code;
  }
  memset(&port, 0, sizeof(port));
  port.struct_size = sizeof(port);
  port.id = "in";
  port.data_type = "test.frame";
  port.required = 1;
  code = api->desc_add_port(builder, FE_PORT_INPUT, &port, error);
  if (code != FE_STATUS_OK) {
    return code;
  }
  port.id = "out";
  return api->desc_add_port(builder, FE_PORT_OUTPUT, &port, error);
}

static uint32_t forward_create(fe_host* host, void** instance, fe_error* error) {
  forward_node* node = (forward_node*)calloc(1, sizeof(forward_node));
  (void)host;
  if (node == NULL) {
    set_message(error, "out of memory");
    return FE_STATUS_RESOURCE_EXHAUSTED;
  }
  *instance = node;
  return FE_STATUS_OK;
}

static void forward_destroy(void* instance) {
  free(instance);
}

static uint32_t forward_process(void* instance, fe_process_ctx* ctx, fe_error* error) {
  forward_node* node = (forward_node*)instance;
  const fe_packet* in = g_api->proc_input(ctx, 0, 0);
  fe_payload_view view;
  size_t i;
  uint32_t code;
  if (in == NULL) {
    return FE_STATUS_OK;
  }
  for (i = 0; i < g_api->packet_payload_count(in); ++i) {
    if (g_api->packet_payload(in, i, &view) == FE_STATUS_OK && view.data != NULL) {
      node->bytes_seen += view.length;
    }
  }
  code = g_api->proc_emit(ctx, 0, in, error);
  return code == FE_STATUS_CANCELLED ? FE_STATUS_OK : code;
}

static const fe_plugin_node_type k_forward = {
    sizeof(fe_plugin_node_type),
    0,
    forward_describe,
    forward_create,
    forward_destroy,
    NULL, /* configure */
    NULL, /* prepare */
    NULL, /* warmup */
    NULL, /* start */
    forward_process,
    NULL, /* flush */
    NULL, /* stop */
    NULL, /* on_cancel */
    NULL, /* get_extension */
};

static uint32_t plugin_init(const fe_host_api* api, fe_host* host, fe_error* error) {
  (void)host;
  if (api->struct_size < sizeof(fe_host_api)) {
    set_message(error, "host function table too old");
    return FE_STATUS_FAILED_PRECONDITION;
  }
  g_api = api;
  return FE_STATUS_OK;
}

static void plugin_deinit(void) {
  g_api = NULL;
}

static size_t plugin_type_count(void) {
  return 1;
}

static const fe_plugin_node_type* plugin_type(size_t index) {
  return index == 0 ? &k_forward : NULL;
}

static const fe_plugin_manifest k_manifest = {
    sizeof(fe_plugin_manifest),
    FE_PLUGIN_ABI_VERSION,
    FE_PLUGIN_OS_CURRENT,
    FE_PLUGIN_ARCH_CURRENT,
    (uint32_t)sizeof(void*),
    FE_PLUGIN_BUILD_CURRENT,
    (uint32_t)sizeof(fe_host_api),
    0,
    NULL,
    0,
    "fe.test.c",
    "1.0.0",
    "FlowEngine tests",
    plugin_init,
    plugin_deinit,
    plugin_type_count,
    plugin_type,
    NULL,
};

FE_PLUGIN_ENTRY {
  return &k_manifest;
}
