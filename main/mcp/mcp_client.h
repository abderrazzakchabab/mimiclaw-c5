#pragma once

/* MCP client (Model Context Protocol, Streamable HTTP transport).
 *
 * Servers are listed in /spiffs/config/mcp.json:
 *   {"servers":[{"name":"docs","url":"https://host/mcp",
 *                "token":"<bearer, optional>",
 *                "headers":{"X-Api-Key":"..."},        optional
 *                "tools":["only","these"],             optional allowlist
 *                "enabled":true}]}
 * Each server's tools are offered to the model as mcp_<server>_<tool>. */

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "cJSON.h"

/* Load the config file. Call after SPIFFS is mounted. */
esp_err_t mcp_client_init(void);
/* Connect to every enabled server in the background (after Wi-Fi is up),
 * then refresh the tool list the model sees. */
void mcp_client_start(void);

/* Tool registry hooks. */
void mcp_client_append_tools(cJSON *tools_array);
bool mcp_client_owns_tool(const char *name);
esp_err_t mcp_client_call_tool(const char *name, const char *input_json,
                               char *output, size_t output_size);

/* Serial console commands: mcp_list, mcp_add, mcp_remove, mcp_header, mcp_refresh. */
void mcp_client_register_cli(void);
