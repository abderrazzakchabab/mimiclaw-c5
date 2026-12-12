#include "mcp/mcp_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_console.h"
#include "mimi_config.h"
#include "tools/tool_registry.h"

static const char *TAG = "mcp";

#define MCP_CONFIG_FILE     MIMI_SPIFFS_BASE "/config/mcp.json"
#define MCP_MAX_SERVERS     6
#define MCP_MAX_TOOLS       32          /* across all servers: each one costs prompt tokens */
#define MCP_DESC_MAX        400
#define MCP_SCHEMA_MAX      4096        /* larger schemas are skipped, see mcp_list */
#define MCP_RESP_MAX        (256 * 1024)
#define MCP_TIMEOUT_MS      30000
#define MCP_PROTOCOL        "2025-06-18"

typedef struct {
    char name[24];
    char url[256];
    cJSON *headers;                     /* object of extra headers, owned */
    cJSON *allow;                       /* array of tool names, or NULL */
    bool enabled;
    /* runtime */
    char session[160];
    char protocol[24];
    char server_info[64];
    bool connected;
    int tool_count;
    int skipped;
    char error[160];
    int next_id;
} mcp_server_t;

typedef struct {
    int server;
    char name[65];                      /* name the model sees */
    char *remote;                       /* name on the server */
    char *description;
    char *schema;
} mcp_tool_t;

EXT_RAM_BSS_ATTR static mcp_server_t s_srv[MCP_MAX_SERVERS];
static int s_srv_count;
EXT_RAM_BSS_ATTR static mcp_tool_t s_tools[MCP_MAX_TOOLS];
static int s_tool_count;
static SemaphoreHandle_t s_lock;        /* guards servers + tools */
static volatile bool s_refreshing;

/* ── config file ──────────────────────────────────────────────────── */

static void server_clear(mcp_server_t *s)
{
    cJSON_Delete(s->headers);
    cJSON_Delete(s->allow);
    memset(s, 0, sizeof(*s));
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (n > 0 && n < 32768) ? heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM) : NULL;
    if (buf) {
        buf[fread(buf, 1, n, f)] = '\0';
    }
    fclose(f);
    return buf;
}

static void load_config(void)
{
    for (int i = 0; i < s_srv_count; i++) server_clear(&s_srv[i]);
    s_srv_count = 0;

    char *text = read_file(MCP_CONFIG_FILE);
    if (!text) return;
    cJSON *root = cJSON_Parse(text);
    free(text);
    cJSON *arr = root ? cJSON_GetObjectItem(root, "servers") : NULL;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        if (s_srv_count == MCP_MAX_SERVERS) break;
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(it, "name"));
        const char *url = cJSON_GetStringValue(cJSON_GetObjectItem(it, "url"));
        if (!name || !url) continue;
        mcp_server_t *s = &s_srv[s_srv_count++];
        memset(s, 0, sizeof(*s));
        strncpy(s->name, name, sizeof(s->name) - 1);
        strncpy(s->url, url, sizeof(s->url) - 1);
        cJSON *en = cJSON_GetObjectItem(it, "enabled");
        s->enabled = !en || cJSON_IsTrue(en);
        cJSON *h = cJSON_GetObjectItem(it, "headers");
        s->headers = cJSON_IsObject(h) ? cJSON_Duplicate(h, 1) : cJSON_CreateObject();
        const char *token = cJSON_GetStringValue(cJSON_GetObjectItem(it, "token"));
        if (token && *token && !cJSON_GetObjectItem(s->headers, "Authorization")) {
            char auth[600];
            snprintf(auth, sizeof(auth), "Bearer %s", token);
            cJSON_AddStringToObject(s->headers, "Authorization", auth);
        }
        cJSON *allow = cJSON_GetObjectItem(it, "tools");
        s->allow = cJSON_IsArray(allow) ? cJSON_Duplicate(allow, 1) : NULL;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "%d MCP server(s) configured", s_srv_count);
}

/* Rewrites the config file from the parsed file plus one change. */
static esp_err_t edit_config(const char *name, const char *url, const char *token,
                             const char *hdr_name, const char *hdr_value, bool remove)
{
    char *text = read_file(MCP_CONFIG_FILE);
    cJSON *root = text ? cJSON_Parse(text) : NULL;
    free(text);
    if (!root) root = cJSON_CreateObject();
    cJSON *arr = cJSON_GetObjectItem(root, "servers");
    if (!cJSON_IsArray(arr)) {
        cJSON_DeleteItemFromObject(root, "servers");
        arr = cJSON_AddArrayToObject(root, "servers");
    }

    int idx = -1, i = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        const char *n = cJSON_GetStringValue(cJSON_GetObjectItem(it, "name"));
        if (n && strcmp(n, name) == 0) { idx = i; break; }
        i++;
    }

    esp_err_t ret = ESP_OK;
    if (remove) {
        if (idx < 0) ret = ESP_ERR_NOT_FOUND;
        else cJSON_DeleteItemFromArray(arr, idx);
    } else if (url) {
        cJSON *srv = cJSON_CreateObject();
        cJSON_AddStringToObject(srv, "name", name);
        cJSON_AddStringToObject(srv, "url", url);
        if (token && *token) cJSON_AddStringToObject(srv, "token", token);
        cJSON_AddBoolToObject(srv, "enabled", true);
        if (idx >= 0) {                  /* keep custom headers and allowlist */
            cJSON *old = cJSON_GetArrayItem(arr, idx);
            cJSON *h = cJSON_GetObjectItem(old, "headers");
            cJSON *t = cJSON_GetObjectItem(old, "tools");
            if (h) cJSON_AddItemToObject(srv, "headers", cJSON_Duplicate(h, 1));
            if (t) cJSON_AddItemToObject(srv, "tools", cJSON_Duplicate(t, 1));
            cJSON_ReplaceItemInArray(arr, idx, srv);
        } else {
            cJSON_AddItemToArray(arr, srv);
        }
    } else if (hdr_name) {
        if (idx < 0) {
            ret = ESP_ERR_NOT_FOUND;
        } else {
            cJSON *srv = cJSON_GetArrayItem(arr, idx);
            cJSON *h = cJSON_GetObjectItem(srv, "headers");
            if (!cJSON_IsObject(h)) {
                cJSON_DeleteItemFromObject(srv, "headers");
                h = cJSON_AddObjectToObject(srv, "headers");
            }
            cJSON_DeleteItemFromObject(h, hdr_name);
            if (hdr_value && *hdr_value) cJSON_AddStringToObject(h, hdr_name, hdr_value);
        }
    }

    if (ret == ESP_OK) {
        char *out = cJSON_Print(root);
        FILE *f = out ? fopen(MCP_CONFIG_FILE, "w") : NULL;
        if (f) {
            fputs(out, f);
            fclose(f);
        } else {
            ret = ESP_FAIL;
        }
        free(out);
    }
    cJSON_Delete(root);
    return ret;
}

/* ── JSON-RPC over Streamable HTTP ────────────────────────────────── */

/* Picks the JSON-RPC response with the given id out of a plain JSON body or
 * an SSE stream ("data:" lines, events separated by a blank line). */
static cJSON *parse_response(char *body, bool sse, int id)
{
    if (!sse) return cJSON_Parse(body);
    cJSON *found = NULL;
    char *p = body;
    while (*p && !found) {
        char *end = strstr(p, "\n\n");
        char *end_r = strstr(p, "\r\n\r\n");
        if (!end || (end_r && end_r < end)) end = end_r;
        size_t ev_len = end ? (size_t)(end - p) : strlen(p);
        /* join this event's data: lines */
        char *data = heap_caps_malloc(ev_len + 1, MALLOC_CAP_SPIRAM);
        if (!data) break;
        size_t dl = 0;
        char *line = p;
        while (line < p + ev_len) {
            char *nl = memchr(line, '\n', p + ev_len - line);
            char *le = nl ? nl : p + ev_len;
            if (le > line && le[-1] == '\r') le--;
            if (le - line >= 5 && strncmp(line, "data:", 5) == 0) {
                char *d = line + 5;
                if (d < le && *d == ' ') d++;
                memcpy(data + dl, d, le - d);
                dl += le - d;
                data[dl++] = '\n';
            }
            line = nl ? nl + 1 : p + ev_len;
        }
        data[dl] = '\0';
        cJSON *msg = dl ? cJSON_Parse(data) : NULL;
        free(data);
        if (msg) {
            cJSON *mid = cJSON_GetObjectItem(msg, "id");
            if (cJSON_IsNumber(mid) && mid->valueint == id) found = msg;
            else cJSON_Delete(msg);      /* a server notification or request: ignore */
        }
        if (!end) break;
        p = end + (end == end_r ? 4 : 2);
    }
    return found;
}

typedef struct {
    mcp_server_t *srv;
    bool sse;
} hdr_ctx_t;

/* Response headers arrive through events; esp_http_client_get_header() only
 * sees the request's own headers. */
static esp_err_t on_http_event(esp_http_client_event_t *e)
{
    if (e->event_id != HTTP_EVENT_ON_HEADER || !e->user_data) return ESP_OK;
    hdr_ctx_t *ctx = e->user_data;
    if (strcasecmp(e->header_key, "Mcp-Session-Id") == 0 && e->header_value[0]) {
        strncpy(ctx->srv->session, e->header_value, sizeof(ctx->srv->session) - 1);
        ctx->srv->session[sizeof(ctx->srv->session) - 1] = '\0';
    } else if (strcasecmp(e->header_key, "Content-Type") == 0) {
        ctx->sse = strstr(e->header_value, "text/event-stream") != NULL;
    }
    return ESP_OK;
}

/* POSTs one JSON-RPC message. For requests (id > 0) returns the parsed
 * response; for notifications returns NULL with *status set. */
static cJSON *rpc_post(mcp_server_t *s, const char *method, cJSON *params, int id, int *status)
{
    cJSON *req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "jsonrpc", "2.0");
    if (id > 0) cJSON_AddNumberToObject(req, "id", id);
    cJSON_AddStringToObject(req, "method", method);
    if (params) cJSON_AddItemToObject(req, "params", params);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    *status = -1;
    if (!body) return NULL;

    hdr_ctx_t hctx = { .srv = s };
    esp_http_client_config_t cfg = {
        .url = s->url,
        .event_handler = on_http_event,
        .user_data = &hctx,
        .method = HTTP_METHOD_POST,
        .timeout_ms = MCP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) {
        free(body);
        return NULL;
    }
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Accept", "application/json, text/event-stream");
    if (s->protocol[0]) esp_http_client_set_header(c, "MCP-Protocol-Version", s->protocol);
    if (s->session[0]) esp_http_client_set_header(c, "Mcp-Session-Id", s->session);
    cJSON *h;
    cJSON_ArrayForEach(h, s->headers) {
        if (cJSON_IsString(h)) esp_http_client_set_header(c, h->string, h->valuestring);
    }

    cJSON *result = NULL;
    char *resp = NULL;
    int len = (int)strlen(body);
    esp_err_t err = esp_http_client_open(c, len);
    if (err == ESP_OK && esp_http_client_write(c, body, len) == len) {
        esp_http_client_fetch_headers(c);
        *status = esp_http_client_get_status_code(c);
        bool sse = hctx.sse;

        if (id > 0 && *status >= 200 && *status < 300) {
            size_t cap = 8192, used = 0;
            resp = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
            while (resp) {
                if (used + 1024 > cap) {
                    if (cap >= MCP_RESP_MAX) break;
                    char *bigger = heap_caps_realloc(resp, cap * 2, MALLOC_CAP_SPIRAM);
                    if (!bigger) break;
                    resp = bigger;
                    cap *= 2;
                }
                int n = esp_http_client_read(c, resp + used, cap - used - 1);
                if (n <= 0) break;
                used += n;
                resp[used] = '\0';
                /* SSE streams may stay open: stop once our response arrived. */
                const char *tail = resp + (used > 2048 ? used - 2048 : 0);
                if (sse && strstr(resp, "\"id\"") && (strstr(tail, "\n\n") || strstr(tail, "\r\n\r\n"))) {
                    cJSON *probe = parse_response(resp, true, id);
                    if (probe) { result = probe; break; }
                }
            }
            if (resp && !result) {
                resp[used] = '\0';
                result = parse_response(resp, sse, id);
            }
        }
    } else {
        int tls_code = 0, tls_flags = 0;
        esp_err_t tls_err = esp_http_client_get_and_clear_last_tls_error(c, &tls_code, &tls_flags);
        ESP_LOGW(TAG, "%s: %s failed: %s (tls %s, code -0x%x, cert flags 0x%x, errno %d)",
                 s->name, method, esp_err_to_name(err), esp_err_to_name(tls_err),
                 -tls_code, tls_flags, esp_http_client_get_errno(c));
    }
    free(resp);
    free(body);
    esp_http_client_cleanup(c);
    return result;
}

/* Sends a request and unwraps result/error. On failure returns NULL and
 * writes a message to err. Re-initializes once if the session expired. */
static bool connect_server(mcp_server_t *s);

static cJSON *rpc_call(mcp_server_t *s, const char *method, cJSON *params, char *err, size_t err_size)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        int status;
        cJSON *p = params ? cJSON_Duplicate(params, 1) : NULL;
        cJSON *resp = rpc_post(s, method, p, ++s->next_id, &status);
        if (status == 404 && s->session[0] && attempt == 0 && strcmp(method, "initialize") != 0) {
            ESP_LOGI(TAG, "%s: session expired, reconnecting", s->name);
            s->session[0] = '\0';
            if (connect_server(s)) continue;
        }
        if (!resp) {
            if (status < 0) snprintf(err, err_size, "no connection to %s", s->name);
            else if (status == 401 || status == 403) snprintf(err, err_size, "HTTP %d: check the token/headers", status);
            else snprintf(err, err_size, "HTTP %d, no valid JSON-RPC reply", status);
            return NULL;
        }
        cJSON *e = cJSON_GetObjectItem(resp, "error");
        if (e) {
            const char *m = cJSON_GetStringValue(cJSON_GetObjectItem(e, "message"));
            snprintf(err, err_size, "%s", m ? m : "JSON-RPC error");
            cJSON_Delete(resp);
            return NULL;
        }
        cJSON *r = cJSON_DetachItemFromObject(resp, "result");
        cJSON_Delete(resp);
        if (!r) snprintf(err, err_size, "reply has no result");
        return r;
    }
    return NULL;
}

/* ── connect + tool discovery ─────────────────────────────────────── */

static bool connect_server(mcp_server_t *s)
{
    char err[120] = "";
    s->protocol[0] = '\0';
    s->session[0] = '\0';
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "protocolVersion", MCP_PROTOCOL);
    cJSON_AddObjectToObject(params, "capabilities");
    cJSON *ci = cJSON_AddObjectToObject(params, "clientInfo");
    cJSON_AddStringToObject(ci, "name", "mimiclaw");
    cJSON_AddStringToObject(ci, "version", "1.0");
    cJSON *r = rpc_call(s, "initialize", params, err, sizeof(err));
    cJSON_Delete(params);
    if (!r) {
        snprintf(s->error, sizeof(s->error), "initialize: %s", err);
        return false;
    }
    const char *pv = cJSON_GetStringValue(cJSON_GetObjectItem(r, "protocolVersion"));
    strncpy(s->protocol, pv ? pv : MCP_PROTOCOL, sizeof(s->protocol) - 1);
    cJSON *si = cJSON_GetObjectItem(r, "serverInfo");
    const char *sn = cJSON_GetStringValue(cJSON_GetObjectItem(si, "name"));
    const char *sv = cJSON_GetStringValue(cJSON_GetObjectItem(si, "version"));
    snprintf(s->server_info, sizeof(s->server_info), "%s %s", sn ? sn : "?", sv ? sv : "");
    cJSON_Delete(r);

    int status;
    rpc_post(s, "notifications/initialized", NULL, 0, &status);
    s->connected = true;
    s->error[0] = '\0';
    return true;
}

static void tool_free(mcp_tool_t *t)
{
    free(t->remote);
    free(t->description);
    free(t->schema);
    memset(t, 0, sizeof(*t));
}

static char *psram_strdup(const char *src, size_t max)
{
    size_t n = strlen(src);
    if (n > max) n = max;
    char *d = heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
    if (d) {
        memcpy(d, src, n);
        d[n] = '\0';
    }
    return d;
}

static bool allowed(const mcp_server_t *s, const char *tool)
{
    if (!s->allow) return true;
    cJSON *it;
    cJSON_ArrayForEach(it, s->allow) {
        if (cJSON_IsString(it) && strcmp(it->valuestring, tool) == 0) return true;
    }
    return false;
}

/* Builds mcp_<server>_<tool>, keeping only characters tool names allow. */
static void model_name(char *out, const char *server, const char *tool)
{
    char raw[160];
    snprintf(raw, sizeof(raw), "mcp_%s_%s", server, tool);
    int o = 0;
    for (int i = 0; raw[i] && o < 64; i++) {
        char c = raw[i];
        out[o++] = (isalnum((unsigned char)c) || c == '_' || c == '-') ? c : '_';
    }
    out[o] = '\0';
}

/* Fetches one server's tools into tmp[]; returns how many were added. */
static int list_tools(int si, mcp_tool_t *tmp, int room)
{
    mcp_server_t *s = &s_srv[si];
    int added = 0;
    s->skipped = 0;
    char err[120] = "";
    char *cursor = NULL;
    do {
        cJSON *params = cJSON_CreateObject();
        if (cursor) cJSON_AddStringToObject(params, "cursor", cursor);
        free(cursor);
        cursor = NULL;
        cJSON *r = rpc_call(s, "tools/list", params, err, sizeof(err));
        cJSON_Delete(params);
        if (!r) {
            snprintf(s->error, sizeof(s->error), "tools/list: %s", err);
            break;
        }
        cJSON *t;
        cJSON_ArrayForEach(t, cJSON_GetObjectItem(r, "tools")) {
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(t, "name"));
            if (!name || !allowed(s, name)) continue;
            if (added == room) { s->skipped++; continue; }
            cJSON *schema = cJSON_GetObjectItem(t, "inputSchema");
            char *sj = schema ? cJSON_PrintUnformatted(schema) : strdup("{\"type\":\"object\",\"properties\":{}}");
            if (!sj || strlen(sj) > MCP_SCHEMA_MAX) {
                ESP_LOGW(TAG, "%s: skipping %s (input schema too large)", s->name, name);
                free(sj);
                s->skipped++;
                continue;
            }
            const char *desc = cJSON_GetStringValue(cJSON_GetObjectItem(t, "description"));
            char d[MCP_DESC_MAX + 32];
            snprintf(d, sizeof(d), "[MCP %s] %s", s->name, desc ? desc : name);
            mcp_tool_t *mt = &tmp[added];
            mt->server = si;
            model_name(mt->name, s->name, name);
            mt->remote = psram_strdup(name, 128);
            mt->description = psram_strdup(d, MCP_DESC_MAX);
            mt->schema = psram_strdup(sj, MCP_SCHEMA_MAX);
            free(sj);
            if (!mt->remote || !mt->description || !mt->schema) {
                tool_free(mt);
                continue;
            }
            added++;
        }
        const char *next = cJSON_GetStringValue(cJSON_GetObjectItem(r, "nextCursor"));
        if (next && *next) cursor = strdup(next);
        cJSON_Delete(r);
    } while (cursor);
    s->tool_count = added;
    return added;
}

static void refresh_task(void *arg)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_config();
    for (int i = 0; i < s_tool_count; i++) tool_free(&s_tools[i]);
    s_tool_count = 0;
    xSemaphoreGive(s_lock);
    tool_registry_rebuild_json();

    /* Network work happens without the lock so tool calls are not blocked
       for the length of a slow handshake; results are swapped in after. */
    EXT_RAM_BSS_ATTR static mcp_tool_t tmp[MCP_MAX_TOOLS];
    int n = 0;
    for (int i = 0; i < s_srv_count; i++) {
        mcp_server_t *s = &s_srv[i];
        if (!s->enabled) {
            snprintf(s->error, sizeof(s->error), "disabled");
            continue;
        }
        if (!connect_server(s)) {
            ESP_LOGW(TAG, "%s: %s", s->name, s->error);
            continue;
        }
        int got = list_tools(i, tmp + n, MCP_MAX_TOOLS - n);
        n += got;
        ESP_LOGI(TAG, "%s (%s): %d tool(s)%s%s%s", s->name, s->server_info, got,
                 s->skipped ? ", some skipped (see mcp_list)" : "",
                 s->error[0] ? ", error: " : "", s->error);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_tools, tmp, sizeof(mcp_tool_t) * n);
    memset(tmp, 0, sizeof(tmp));
    s_tool_count = n;
    xSemaphoreGive(s_lock);
    tool_registry_rebuild_json();
    s_refreshing = false;
    vTaskDelete(NULL);
}

static void start_refresh(void)
{
    if (s_refreshing) return;
    s_refreshing = true;
    /* TLS handshakes need a deep stack. */
    if (xTaskCreate(refresh_task, "mcp_refresh", 10 * 1024, NULL, 3, NULL) != pdPASS) {
        s_refreshing = false;
        ESP_LOGE(TAG, "cannot start MCP refresh task");
    }
}

/* ── tool registry hooks ──────────────────────────────────────────── */

void mcp_client_append_tools(cJSON *arr)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < s_tool_count; i++) {
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "name", s_tools[i].name);
        cJSON_AddStringToObject(tool, "description", s_tools[i].description);
        cJSON *schema = cJSON_Parse(s_tools[i].schema);
        cJSON_AddItemToObject(tool, "input_schema", schema ? schema : cJSON_CreateObject());
        cJSON_AddItemToArray(arr, tool);
    }
    xSemaphoreGive(s_lock);
}

bool mcp_client_owns_tool(const char *name)
{
    return name && strncmp(name, "mcp_", 4) == 0;
}

static void append(char *out, size_t size, size_t *used, const char *text)
{
    size_t n = strlen(text);
    if (*used + n >= size) n = size - *used - 1;
    memcpy(out + *used, text, n);
    *used += n;
    out[*used] = '\0';
}

esp_err_t mcp_client_call_tool(const char *name, const char *input_json,
                               char *output, size_t output_size)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = -1;
    for (int i = 0; i < s_tool_count; i++) {
        if (strcmp(s_tools[i].name, name) == 0) { idx = i; break; }
    }
    if (idx < 0) {
        xSemaphoreGive(s_lock);
        snprintf(output, output_size, "Error: unknown MCP tool %s (server offline or removed)", name);
        return ESP_ERR_NOT_FOUND;
    }
    mcp_server_t *s = &s_srv[s_tools[idx].server];
    cJSON *params = cJSON_CreateObject();
    cJSON_AddStringToObject(params, "name", s_tools[idx].remote);
    cJSON *args = input_json ? cJSON_Parse(input_json) : NULL;
    cJSON_AddItemToObject(params, "arguments", cJSON_IsObject(args) ? args : cJSON_CreateObject());
    if (args && !cJSON_IsObject(args)) cJSON_Delete(args);

    char err[120] = "";
    ESP_LOGI(TAG, "call %s -> %s/%s", name, s->name, s_tools[idx].remote);
    cJSON *r = rpc_call(s, "tools/call", params, err, sizeof(err));
    xSemaphoreGive(s_lock);
    cJSON_Delete(params);
    if (!r) {
        snprintf(output, output_size, "Error: MCP %s: %s", s->name, err);
        return ESP_FAIL;
    }

    size_t used = 0;
    output[0] = '\0';
    if (cJSON_IsTrue(cJSON_GetObjectItem(r, "isError"))) append(output, output_size, &used, "Error: ");
    cJSON *c;
    cJSON_ArrayForEach(c, cJSON_GetObjectItem(r, "content")) {
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItem(c, "type"));
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(c, "text"));
        if (used) append(output, output_size, &used, "\n");
        if (text) {
            append(output, output_size, &used, text);
        } else if (type && strcmp(type, "resource") == 0) {
            cJSON *res = cJSON_GetObjectItem(c, "resource");
            const char *rt = cJSON_GetStringValue(cJSON_GetObjectItem(res, "text"));
            const char *uri = cJSON_GetStringValue(cJSON_GetObjectItem(res, "uri"));
            append(output, output_size, &used, rt ? rt : uri ? uri : "[resource]");
        } else {
            char note[48];
            snprintf(note, sizeof(note), "[%s content omitted]", type ? type : "binary");
            append(output, output_size, &used, note);
        }
    }
    if (!used) {                         /* no content blocks: fall back to structured output */
        cJSON *sc = cJSON_GetObjectItem(r, "structuredContent");
        char *j = sc ? cJSON_PrintUnformatted(sc) : NULL;
        append(output, output_size, &used, j ? j : "(empty result)");
        free(j);
    }
    if (used >= output_size - 1 && output_size > 40) {
        strcpy(output + output_size - 32, "\n...[truncated]");
    }
    cJSON_Delete(r);
    return ESP_OK;
}

/* ── init + console commands ──────────────────────────────────────── */

esp_err_t mcp_client_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    load_config();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

void mcp_client_start(void)
{
    if (s_srv_count) start_refresh();
}

static int cmd_mcp_list(int argc, char **argv)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_srv_count) printf("No MCP servers. Add one: mcp_add <name> <url> [token]\n");
    for (int i = 0; i < s_srv_count; i++) {
        mcp_server_t *s = &s_srv[i];
        printf("%s  %s\n  %s", s->name, s->url,
               s->connected && !s->error[0] ? "connected" : "NOT connected");
        if (s->server_info[0]) printf(" (%s)", s->server_info);
        printf(", %d tool(s)", s->tool_count);
        if (s->skipped) printf(", %d skipped (limit %d tools / schema >%d bytes)", s->skipped, MCP_MAX_TOOLS, MCP_SCHEMA_MAX);
        if (s->error[0]) printf("\n  error: %s", s->error);
        printf("\n");
        for (int t = 0; t < s_tool_count; t++) {
            if (s_tools[t].server == i) printf("    %s\n", s_tools[t].name);
        }
    }
    if (s_refreshing) printf("(still connecting...)\n");
    printf("internal RAM free %u (largest %u), DMA-capable free %u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    xSemaphoreGive(s_lock);
    return 0;
}

static int cmd_mcp_add(int argc, char **argv)
{
    if (argc < 3) {
        printf("Usage: mcp_add <name> <https-url> [bearer-token]\n");
        return 1;
    }
    if (strlen(argv[1]) > 16) {
        printf("Name too long (max 16 chars, it prefixes every tool name)\n");
        return 1;
    }
    if (strncmp(argv[2], "http", 4) != 0) {
        printf("URL must start with https:// (or http://)\n");
        return 1;
    }
    if (edit_config(argv[1], argv[2], argc > 3 ? argv[3] : NULL, NULL, NULL, false) != ESP_OK) {
        printf("Could not write %s\n", MCP_CONFIG_FILE);
        return 1;
    }
    printf("Saved %s. Connecting in the background; check with mcp_list.\n", argv[1]);
    start_refresh();
    return 0;
}

static int cmd_mcp_remove(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: mcp_remove <name>\n");
        return 1;
    }
    esp_err_t e = edit_config(argv[1], NULL, NULL, NULL, NULL, true);
    if (e == ESP_ERR_NOT_FOUND) {
        printf("No server named %s\n", argv[1]);
        return 1;
    }
    printf("Removed %s.\n", argv[1]);
    start_refresh();
    return 0;
}

static int cmd_mcp_header(int argc, char **argv)
{
    if (argc < 3) {
        printf("Usage: mcp_header <name> <Header-Name> [value]   (no value removes it)\n");
        return 1;
    }
    esp_err_t e = edit_config(argv[1], NULL, NULL, argv[2], argc > 3 ? argv[3] : "", false);
    if (e == ESP_ERR_NOT_FOUND) {
        printf("No server named %s\n", argv[1]);
        return 1;
    }
    printf("Header %s updated for %s. Reconnecting...\n", argv[2], argv[1]);
    start_refresh();
    return 0;
}

static int cmd_mcp_refresh(int argc, char **argv)
{
    printf(s_refreshing ? "Already refreshing.\n" : "Reconnecting to MCP servers...\n");
    start_refresh();
    return 0;
}

void mcp_client_register_cli(void)
{
    const esp_console_cmd_t cmds[] = {
        { .command = "mcp_list", .help = "Show MCP servers, status and tools", .func = &cmd_mcp_list },
        { .command = "mcp_add", .help = "Add/replace an MCP server: mcp_add <name> <url> [bearer-token]", .func = &cmd_mcp_add },
        { .command = "mcp_remove", .help = "Remove an MCP server: mcp_remove <name>", .func = &cmd_mcp_remove },
        { .command = "mcp_header", .help = "Set a custom HTTP header: mcp_header <name> <Header> [value]", .func = &cmd_mcp_header },
        { .command = "mcp_refresh", .help = "Reconnect to all MCP servers and reload their tools", .func = &cmd_mcp_refresh },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) esp_console_cmd_register(&cmds[i]);
}
