// SPDX-License-Identifier: MIT
#include "dp_portal.h"
#include "dp_meter.h"
#include "dp_meter_json.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cJSON.h"
#include "dc_evlog.h"
#include "dc_portal.h"
#include "dc_wifi.h"
#include "dp_relay.h"
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#include "dp_v2_pwr_service.h"
#endif
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(CONFIG_DP_V2_GPIO7_EXPERIMENT)
#include "dp_v2_experiment.h"
#endif

static const char *TAG = "dp_portal";

#define DP_PRODUCT      "dragonpwr"
#define DP_DISPLAY_NAME "DragonPWR"
#define DP_API_VERSION  2

// The family shares one NVS namespace, same as dp_relay and the stock firmware.
#define DP_NVS_NAMESPACE "app_nvs"

// Fixed per boot: lets a client tell a reboot from a reconnect.
static char s_boot_id[9];
// Base MAC as 12 hex digits, so the same unit reads the same across reflashes.
static char s_device_id[13];

// ---------------------------------------------------------------- helpers

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"out of memory\"}");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, body);
    cJSON_free(body);
    return err;
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    httpd_resp_set_status(req, status);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    return send_json(req, root);
}

// Reads a request body into a caller-supplied buffer, NUL-terminated. Bodies
// here are tiny (a form pair or a two-key object); anything larger is refused
// rather than grown.
static int recv_body(httpd_req_t *req, char *buf, size_t size)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= size) {
        return -1;
    }
    int total = 0;
    while (total < req->content_len) {
        int got = httpd_req_recv(req, buf + total, req->content_len - total);
        if (got <= 0) {
            return -1;
        }
        total += got;
    }
    buf[total] = '\0';
    return total;
}

// --------------------------------------------------------- control token
// Matches the family's db_tok scheme (see dc_ui's dcAuthHeaders/'web' sentinel
// and managed_components/dc_portal's /console page): the browser always sends
// a non-empty X-Dragon-Auth / X-DragonBreath-Auth header, defaulting to the
// 'web' CSRF sentinel when no real token is configured. A cross-origin <form>
// POST cannot set custom headers, so requiring *some* value here defeats CSRF
// even before a token is set; once one is set, only an exact match passes.
//
// The stock-compatible /set route cannot use the presence tier - HA-Panda-PWR
// and other clients written against the stock API send no header - so it has
// its own gate, stock_authorize(), below.

#define DP_NVS_TOKEN "ctrl_tok"
#define DP_TOKEN_MAX 64

// Printable ASCII with no spaces: the token travels in a header and httpd
// trims surrounding whitespace, so a token with spaces could never match
// itself - and clearing it needs a match, so it would lock the owner out.
static bool token_valid(const char *token)
{
    const size_t len = strlen(token);
    if (len == 0 || len > DP_TOKEN_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (token[i] < 0x21 || token[i] > 0x7e) {
            return false;
        }
    }
    return true;
}

static esp_err_t token_store(const char *token)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(DP_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    if (token[0] == '\0') {
        err = nvs_erase_key(handle, DP_NVS_TOKEN);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_str(handle, DP_NVS_TOKEN, token);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

// ESP_OK with out empty when no token is set. Any other failure - a read
// error, or a stored value token_store could not have written - is returned
// as an error so authorize() fails closed: treating it as "no token" would
// silently drop the lock the owner set.
static esp_err_t token_load(char *out, size_t out_size)
{
    out[0] = '\0';
    nvs_handle_t handle;
    esp_err_t err = nvs_open(DP_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;   // namespace not created yet
    }
    if (err != ESP_OK) {
        return err;
    }
    size_t len = out_size;
    err = nvs_get_str(handle, DP_NVS_TOKEN, out, &len);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        out[0] = '\0';
        return ESP_OK;
    }
    if (err == ESP_OK && !token_valid(out)) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK) {
        out[0] = '\0';
    }
    return err;
}

// Compares every byte of the stored token whatever the input, so response
// time does not leak how long a matching prefix was.
static bool token_matches(const char *given, const char *stored)
{
    const size_t want_len = strlen(stored);
    const size_t given_len = strnlen(given, DP_TOKEN_MAX + 1);
    unsigned diff = want_len ^ given_len;
    for (size_t i = 0; i < want_len; i++) {
        const char g = i < given_len ? given[i] : 0;
        diff |= (unsigned char)(stored[i] ^ g);
    }
    return diff == 0;
}

// Loads the token for a gate. Returns false when it cannot be read, in which
// case nothing may pass. The way out is erasing NVS over serial (README).
static bool token_read(char *out, size_t out_size)
{
    const esp_err_t err = token_load(out, out_size);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "control token unreadable (%s); refusing commands",
                 esp_err_to_name(err));
        return false;
    }
    return true;
}

static bool auth_header(httpd_req_t *req, char *out, size_t out_size)
{
    return (httpd_req_get_hdr_value_str(req, "X-Dragon-Auth", out, out_size) == ESP_OK && out[0]) ||
           (httpd_req_get_hdr_value_str(req, "X-DragonBreath-Auth", out, out_size) == ESP_OK && out[0]);
}

static bool authorize(httpd_req_t *req, void *ctx)
{
    (void)ctx;
    char header[DP_TOKEN_MAX + 1] = {0};
    if (!auth_header(req, header, sizeof(header))) {
        return false;
    }
    char stored[DP_TOKEN_MAX + 1] = {0};
    if (!token_read(stored, sizeof(stored))) {
        return false;
    }
    if (stored[0] == '\0') {
        return true;   // presence-only tier: no token configured yet
    }
    return token_matches(header, stored);
}

// "http://host[:port]" -> "host[:port]", or NULL if it is not an http(s) origin.
static const char *origin_host(const char *origin)
{
    if (strncmp(origin, "http://", 7) == 0) {
        return origin + 7;
    }
    if (strncmp(origin, "https://", 8) == 0) {
        return origin + 8;
    }
    return NULL;
}

// Gate for the stock /set route. Stock clients send no auth header and cannot
// be taught to, so with no token configured the CSRF gate is an Origin check
// instead: a browser always sends Origin on a cross-origin POST, and the stock
// clients never do. Once a token is configured /set needs it like any other
// command - otherwise the token would protect everything except the route that
// switches mains. Stock clients stop working then, which the owner opted into.
static bool stock_authorize(httpd_req_t *req)
{
    if (authorize(req, NULL)) {
        return true;
    }
    char stored[DP_TOKEN_MAX + 1] = {0};
    if (!token_read(stored, sizeof(stored)) || stored[0] != '\0') {
        return false;
    }
    if (httpd_req_get_hdr_value_len(req, "Origin") == 0) {
        return true;
    }
    char origin[128];
    char host[64];
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    const char *from = origin_host(origin);
    return from && strcmp(from, host) == 0;
}

// ------------------------------------------------------------ product API

static esp_err_t info_get(httpd_req_t *req)
{
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "product", DP_PRODUCT);
    cJSON_AddStringToObject(root, "display_name", DP_DISPLAY_NAME);
    if (!cJSON_AddNumberToObject(root, "api_version", DP_API_VERSION)) {
        cJSON_Delete(root);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    cJSON_AddStringToObject(root, "version", app ? app->version : "unknown");
    // dc_ui reads the running version from "firmware" (footer, Maintenance,
    // and the only on-screen way to tell an OTA stuck); "version" stays for
    // anything already reading it.
    cJSON_AddStringToObject(root, "firmware", app ? app->version : "unknown");
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON_AddStringToObject(root, "boot_id", s_boot_id);

    // What "Boot inactive slot" would boot. dc_ui shows the button only when
    // this is present, so leave it out when the slot has no readable app.
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t other_desc;
    if (other && esp_ota_get_partition_description(other, &other_desc) == ESP_OK) {
        cJSON *slot = cJSON_AddObjectToObject(root, "inactive_slot");
        cJSON_AddStringToObject(slot, "label", other->label);
        cJSON_AddStringToObject(slot, "project", other_desc.project_name);
        cJSON_AddStringToObject(slot, "version", other_desc.version);
    }

    // The shared Dragon-family SPA uses these capabilities to decide whether
    // the DragonPWR dashboard can offer a link to product-owned output controls.
    // C3 V2 advertises no output control until hardware qualification.
    cJSON *caps = cJSON_AddArrayToObject(root, "capabilities");
#if !defined(CONFIG_IDF_TARGET_ESP32C3)
    cJSON_AddItemToArray(caps, cJSON_CreateString("power_switch"));
    cJSON_AddItemToArray(caps, cJSON_CreateString("usb_switch"));
#endif
#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(CONFIG_DP_V2_GPIO7_EXPERIMENT)
    // Distinct lab capability, never the normal power_switch capability.
    cJSON_AddItemToArray(caps, cJSON_CreateString("experimental_power"));
#endif
    cJSON_AddItemToArray(caps, cJSON_CreateString("polling"));

    cJSON *ui = cJSON_AddObjectToObject(root, "ui");
    cJSON_AddNumberToObject(ui, "schema", 1);
    cJSON_AddStringToObject(ui, "product", DP_PRODUCT);
    cJSON_AddStringToObject(ui, "display_name", DP_DISPLAY_NAME);
    return send_json(req, root);
}

static esp_err_t state_get(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    // Include current boot identity in every snapshot. dc_ui may stay open
    // across a reboot or OTA; these values must not go stale between info GETs.
    const esp_app_desc_t *app = esp_app_get_description();
    cJSON_AddStringToObject(root, "firmware", app ? app->version : "unknown");
    cJSON_AddStringToObject(root, "boot_id", s_boot_id);
    cJSON_AddStringToObject(root, "device_id", s_device_id);
    cJSON *outputs = cJSON_AddObjectToObject(root, "outputs");
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    cJSON_AddNullToObject(outputs, "mains");
    cJSON_AddNullToObject(outputs, "usb1");
    cJSON_AddNullToObject(root, "restore");
    // Software command scheduler status, NOT physical AC/output feedback.
    dp_v2_pwr_model_t pwr_snapshot;
    cJSON *pwr = cJSON_AddObjectToObject(root, "pwr_control");
    if (dp_v2_pwr_service_snapshot(&pwr_snapshot) == DP_V2_PWR_OK) {
        cJSON_AddBoolToObject(pwr, "enabled", pwr_snapshot.enabled);
        cJSON_AddStringToObject(pwr, "requested_state",
                                pwr_snapshot.phase == DP_V2_PWR_FAULT ? "fault" :
                                pwr_snapshot.phase == DP_V2_PWR_ON ? "on" : "off");
    } else {
        cJSON_AddBoolToObject(pwr, "enabled", false);
        cJSON_AddStringToObject(pwr, "requested_state", "unavailable");
    }
    cJSON_AddBoolToObject(pwr, "lab_gpio7_active", dp_v2_pwr_service_lab_active());
    cJSON_AddNullToObject(pwr, "physical_ac_state");
#else
    cJSON_AddBoolToObject(outputs, "mains", dp_relay_get(DP_OUTPUT_MAINS));
    cJSON_AddBoolToObject(outputs, "usb1", dp_relay_get(DP_OUTPUT_USB1));
    cJSON_AddStringToObject(root, "restore",
                            dp_restore_to_str(dp_relay_get_restore()));
#endif
    // V1 metering is observational; V2 has no qualified meter driver.
#if defined(CONFIG_IDF_TARGET_ESP32C2)
    dp_meter_snapshot_t sample = dp_meter_snapshot();
    cJSON *meter = dp_meter_json(&sample);
#else
    cJSON *meter = dp_meter_json(NULL);
#endif
    if (!meter || !cJSON_AddItemToObject(root, "meter", meter)) {
        cJSON_Delete(meter);
        cJSON_Delete(root);
        return send_error(req, "500 Internal Server Error", "meter serialization failed");
    }
    cJSON_AddNullToObject(root, "printer");

    // Headroom for whatever comes next - a TLS printer client is the obvious
    // candidate. largest_block matters as much as free: mbedTLS wants
    // contiguous buffers, and a fragmented heap fails a handshake with plenty
    // free in total. min_free is the low-water mark since boot.
    cJSON *heap = cJSON_AddObjectToObject(root, "heap");
    cJSON_AddNumberToObject(heap, "free", heap_caps_get_free_size(MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(heap, "min_free",
                            heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT));
    cJSON_AddNumberToObject(heap, "largest_block",
                            heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return send_json(req, root);
}

// dc_ui's event log card. Same body as dc_portal's /api/v1/system/logs, but
// readable without a token like /api/v2/state: the card fetches it with no
// auth header, and the log holds no secrets - token changes are logged only as
// "set" or "cleared".
static esp_err_t logs_get(httpd_req_t *req)
{
    // ~6 KiB: too big for the httpd task's stack, so take it from the heap.
    dc_evlog_entry_t *entries = calloc(DC_EVLOG_MAX_ENTRIES, sizeof(*entries));
    if (!entries) {
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    const size_t count = dc_evlog_snapshot(entries, DC_EVLOG_MAX_ENTRIES);
    cJSON *root = cJSON_CreateObject();
    cJSON *list = cJSON_AddArrayToObject(root, "entries");
    if (!list) {
        cJSON_Delete(root);
        free(entries);
        return send_error(req, "500 Internal Server Error", "out of memory");
    }
    for (size_t i = 0; i < count; i++) {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddNumberToObject(entry, "ms", entries[i].ms);
        cJSON_AddStringToObject(entry, "text", entries[i].text);
        cJSON_AddItemToArray(list, entry);
    }
    free(entries);
    return send_json(req, root);
}

static esp_err_t command_post(httpd_req_t *req)
{
    if (!authorize(req, NULL)) {
        return send_error(req, "403 Forbidden", "authorization required");
    }
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "body required");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        return send_error(req, "400 Bad Request", "invalid JSON");
    }
    const cJSON *output = cJSON_GetObjectItemCaseSensitive(root, "output");
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(root, "on");
    if (!cJSON_IsString(output) || !cJSON_IsBool(on)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "output and on are required");
    }

    dp_output_t target;
    if (strcmp(output->valuestring, "mains") == 0) {
        target = DP_OUTPUT_MAINS;
    } else if (strcmp(output->valuestring, "usb1") == 0) {
        target = DP_OUTPUT_USB1;
    } else {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "unknown output");
    }
    const bool want = cJSON_IsTrue(on);
    cJSON_Delete(root);

    // TODO(phase 2): the mid-print interlock belongs here - refuse to switch
    // the mains output off while the bound printer reports printing, paused or
    // heating. Every power-off path must funnel through one gate.
    esp_err_t err = dp_relay_set(target, want);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return state_get(req);
}

#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(CONFIG_DP_V2_GPIO7_EXPERIMENT)
// Deliberately not advertised in capabilities or exposed through /set or
// /api/v2/command. This is a local-bench-only HTTP control, not secure against
// LAN interception or a hostile AP client. Require a real configured token.
static esp_err_t experimental_gpio7_post(httpd_req_t *req)
{
    char stored[DP_TOKEN_MAX + 1] = {0};
    if (!token_read(stored, sizeof(stored)) || stored[0] == 0 || !authorize(req, NULL)) {
        return send_error(req, "403 Forbidden", "configured control token required");
    }
    char acknowledgement[48] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Dragon-Lab-Confirm",
                                     acknowledgement, sizeof(acknowledgement)) != ESP_OK ||
        strcmp(acknowledgement, "GPIO7-HUMAN-MONITORED") != 0) {
        return send_error(req, "403 Forbidden", "explicit lab confirmation required");
    }
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "JSON body required");
    }
    cJSON *json = cJSON_Parse(body);
    if (!json) {
        return send_error(req, "400 Bad Request", "invalid JSON");
    }
    const cJSON *pin_level = cJSON_GetObjectItemCaseSensitive(json, "level");
    const cJSON *ms = cJSON_GetObjectItemCaseSensitive(json, "duration_ms");
    // No boolean aliases or implicit float->int truncation.
    const bool valid = cJSON_IsNumber(pin_level) && cJSON_IsNumber(ms) &&
        (pin_level->valuedouble == 0.0 || pin_level->valuedouble == 1.0) &&
        ms->valuedouble >= 100.0 && ms->valuedouble <= 2000.0 &&
        ms->valuedouble == (double)ms->valueint;
    const int level = valid ? pin_level->valueint : -1;
    const uint32_t duration = valid ? (uint32_t)ms->valueint : 0;
    cJSON_Delete(json);
    if (!valid) {
        return send_error(req, "400 Bad Request", "level 0/1 and integer duration_ms 100..2000 required");
    }
    esp_err_t err = dp_v2_experiment_gpio7_pulse(level, duration);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "experiment", "gpio7 pulse released");
    cJSON_AddNumberToObject(result, "commanded_gpio_level", level);
    cJSON_AddNumberToObject(result, "duration_ms", duration);
    cJSON_AddNullToObject(result, "physical_ac_state");
    return send_json(req, result);
}

static esp_err_t experimental_power_post(httpd_req_t *req)
{
    char stored[DP_TOKEN_MAX + 1] = {0};
    if (!token_read(stored, sizeof(stored)) || !stored[0] || !authorize(req, NULL)) {
        return send_error(req, "403 Forbidden", "configured control token required");
    }
    char confirm[48] = {0};
    if (httpd_req_get_hdr_value_str(req, "X-Dragon-Lab-Confirm",
                                    confirm, sizeof(confirm)) != ESP_OK ||
        strcmp(confirm, "GPIO7-HUMAN-MONITORED") != 0) {
        return send_error(req, "403 Forbidden", "lab acknowledgement required");
    }
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "JSON body required");
    }
    cJSON *json = cJSON_Parse(body);
    if (!json) return send_error(req, "400 Bad Request", "invalid JSON");
    const cJSON *on = cJSON_GetObjectItemCaseSensitive(json, "on");
    const cJSON *ms = cJSON_GetObjectItemCaseSensitive(json, "duration_ms");
    const bool wants_on = cJSON_IsTrue(on);
    const bool valid = cJSON_IsBool(on) &&
        (!wants_on || (cJSON_IsNumber(ms) && ms->valuedouble >= 100.0 &&
                       ms->valuedouble <= 300000.0 &&
                       ms->valuedouble == (double)ms->valueint));
    const uint32_t duration = wants_on && valid ? (uint32_t)ms->valueint : 0;
    cJSON_Delete(json);
    if (!valid) {
        return send_error(req, "400 Bad Request",
                          "on must be boolean; ON needs integer duration_ms 100..300000");
    }
    const dp_v2_pwr_result_t result = dp_v2_pwr_service_lab_command(wants_on, duration);
    if (result == DP_V2_PWR_INVALID || result == DP_V2_PWR_UNAVAILABLE) {
        return send_error(req, "409 Conflict", "lab power command unavailable or invalid");
    }
    if (result != DP_V2_PWR_OK) {
        return send_error(req, "500 Internal Server Error", "GPIO7 command failed; software FAULT possible");
    }
    // Only requested software state is returned; physical output is unknown.
    return state_get(req);
}

#endif

// ------------------------------------------- stock-compatible API surface
// Kept so integrations written against the stock firmware - notably
// juanillo62gm/HA-Panda-PWR - keep working across the firmware swap.

// Stock accepts a raw form body such as "usb=1&power=1", not JSON.
static bool form_flag(const char *body, const char *key, bool *out)
{
    const size_t key_len = strlen(key);
    for (const char *p = body; *p; p++) {
        if ((p == body || p[-1] == '&') &&
            strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            *out = p[key_len + 1] != '0';
            return true;
        }
    }
    return false;
}

static esp_err_t stock_set_post(httpd_req_t *req)
{
    if (!stock_authorize(req)) {
        return send_error(req, "403 Forbidden", "authorization required");
    }
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "body required");
    }
    bool value = false;
    bool touched = false;
    // First failure wins. Both outputs are still attempted, as stock would,
    // but a client is never told "ok" about a switch that did not happen.
    esp_err_t err = ESP_OK;
    if (form_flag(body, "power", &value)) {
        esp_err_t e = dp_relay_set(DP_OUTPUT_MAINS, value);
        if (err == ESP_OK) {
            err = e;
        }
        touched = true;
    }
    if (form_flag(body, "usb", &value)) {
        esp_err_t e = dp_relay_set(DP_OUTPUT_USB1, value);
        if (err == ESP_OK) {
            err = e;
        }
        touched = true;
    }
    if (!touched) {
        return send_error(req, "400 Bad Request", "no recognised parameter");
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t stock_state_get(httpd_req_t *req)
{
    // The stock field set, so existing clients parse it unchanged. Meter values
    // read zero until dp_meter lands. V2 switch state is unavailable.
    cJSON *root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "countdown_state", 0);
    cJSON_AddStringToObject(root, "auto_poweroff", "0");
    cJSON_AddStringToObject(root, "countdown", "0");
    cJSON_AddNumberToObject(root, "voltage", 0);
    cJSON_AddNumberToObject(root, "current", 0);
    cJSON_AddNumberToObject(root, "power", 0);
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    cJSON_AddNullToObject(root, "power_state");
    cJSON_AddNullToObject(root, "usb_state");
#else
    cJSON_AddNumberToObject(root, "power_state", dp_relay_get(DP_OUTPUT_MAINS) ? 1 : 0);
    cJSON_AddNumberToObject(root, "usb_state", dp_relay_get(DP_OUTPUT_USB1) ? 1 : 0);
#endif
    cJSON_AddNumberToObject(root, "ele", 0);
    return send_json(req, root);
}

static esp_err_t token_post(httpd_req_t *req)
{
    if (!authorize(req, NULL)) {
        return send_error(req, "403 Forbidden", "authorization required");
    }
    char body[128];
    if (recv_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "body required");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        return send_error(req, "400 Bad Request", "invalid JSON");
    }
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "token");
    if (!cJSON_IsString(token) ||
        (token->valuestring[0] != '\0' && !token_valid(token->valuestring))) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request",
                          "token (1-64 printable characters, no spaces; empty "
                          "clears it) is required");
    }
    esp_err_t err = token_store(token->valuestring);
    const bool token_set = token->valuestring[0] != '\0';
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    dc_evlog_add(token_set ? "control token set" : "control token cleared");
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddBoolToObject(reply, "ok", true);
    cJSON_AddBoolToObject(reply, "token_set", token_set);
    return send_json(req, reply);
}

// ------------------------------------------------------ dc_portal callbacks

static cJSON *describe_product(void *ctx)
{
    (void)ctx;
    cJSON *root = cJSON_CreateObject();
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    cJSON_AddArrayToObject(root, "sections");
#else
    cJSON *sections = cJSON_AddArrayToObject(root, "sections");

    cJSON *section = cJSON_CreateObject();
    cJSON_AddStringToObject(section, "title", "Power");
    cJSON_AddStringToObject(section, "description",
                            "What the outlet does when mains power returns.");
    cJSON *fields = cJSON_AddArrayToObject(section, "fields");

    cJSON *field = cJSON_CreateObject();
    cJSON_AddStringToObject(field, "key", "restore");
    cJSON_AddStringToObject(field, "label", "After a power cut");
    cJSON_AddStringToObject(field, "type", "select");
    cJSON_AddStringToObject(field, "value", dp_restore_to_str(dp_relay_get_restore()));
    cJSON_AddStringToObject(field, "hint",
                            "Off is the safe default: the outlet stays off until "
                            "something asks for it.");
    cJSON *options = cJSON_AddArrayToObject(field, "options");
    static const char *const VALUES[] = { "off", "on", "last" };
    static const char *const LABELS[] = { "Stay off", "Switch on", "Restore last state" };
    for (int i = 0; i < 3; i++) {
        cJSON *option = cJSON_CreateObject();
        cJSON_AddStringToObject(option, "value", VALUES[i]);
        cJSON_AddStringToObject(option, "label", LABELS[i]);
        cJSON_AddItemToArray(options, option);
    }
    cJSON_AddItemToArray(fields, field);
    cJSON_AddItemToArray(sections, section);
#endif
    return root;
}

static esp_err_t apply_product(const cJSON *values, void *ctx,
                               char *message, size_t message_size)
{
    (void)ctx;
    const cJSON *restore = cJSON_GetObjectItemCaseSensitive(values, "restore");
    if (cJSON_IsString(restore)) {
        // Every field is optional on POST, but an unrecognised value is a real
        // error rather than something to silently coerce to the default.
        dp_restore_t parsed = dp_restore_from_str(restore->valuestring, DP_RESTORE_INVALID);
        if (parsed == DP_RESTORE_INVALID) {
            snprintf(message, message_size, "unknown restore policy");
            return ESP_ERR_INVALID_ARG;
        }
        esp_err_t err = dp_relay_set_restore(parsed);
        if (err != ESP_OK) {
            snprintf(message, message_size, "could not save: %s", esp_err_to_name(err));
            return err;
        }
        snprintf(message, message_size, "restore policy set to %s",
                 dp_restore_to_str(parsed));
    }
    return ESP_OK;
}

// Every path that reboots goes through here. A reboot drops the relay: the
// outputs are re-driven from scratch by dp_relay_init. Cutting mains under
// whatever is plugged in - mid-print, most likely - is not something to do
// silently, so require the user to switch the outlet off first.
static esp_err_t refuse_reboot_if_on(const char *what, char *message,
                                     size_t message_size)
{
#if defined(CONFIG_IDF_TARGET_ESP32C3)
    // C3 dp_relay_get() is an inactive placeholder, never an outlet readback.
    // Block during experimental GPIO ownership and whenever model status is
    // active, faulted, enabled, or unreadable.
    if (!dp_v2_pwr_service_maintenance_allowed()) {
        snprintf(message, message_size,
                 "V2 power control is active, faulted, or unavailable: cannot %s",
                 what);
        return ESP_ERR_INVALID_STATE;
    }
#else
    if (dp_relay_get(DP_OUTPUT_MAINS)) {
        snprintf(message, message_size,
                 "Switch the outlet off first: %s reboots the device, which drops "
                 "the relay and cuts power to whatever is plugged in.", what);
        return ESP_ERR_INVALID_STATE;
    }
#endif
    return ESP_OK;
}

static esp_err_t guard_operation(dc_portal_operation_t operation, void *ctx,
                                 char *message, size_t message_size)
{
    (void)ctx;
    return refuse_reboot_if_on(operation == DC_PORTAL_OPERATION_OTA
                                   ? "updating firmware" : "a factory reset",
                               message, message_size);
}

static esp_err_t factory_reset(void *ctx)
{
    (void)ctx;
    esp_err_t token_err = token_store("");
    esp_err_t relay_err = dp_relay_clear();
    return relay_err != ESP_OK ? relay_err : token_err;
}

// -------------------------------------------------------------- /power
// Product-local output control page. The shared dc_ui owns the read-only
// DragonPWR dashboard, while /power owns output commands and authentication.
// The page is static; its POST requests remain token-gated.

extern const char power_html_start[] asm("_binary_power_html_start");

static esp_err_t power_page_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    // EMBED_TXTFILES NUL-terminates the blob.
    return httpd_resp_sendstr(req, power_html_start);
}

// The shared UI uses polling on DragonPWR. Explicitly reject the SSE endpoint
// so it cannot fall through to dc_portal's wildcard HTML dashboard handler.
static esp_err_t unsupported_events_get(httpd_req_t *req)
{
    return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND,
                               "event streaming is not supported");
}

// ------------------------------------------------------ maintenance routes
// The routes dc_ui's Maintenance card calls. They are DragonBreath's contract;
// DragonPWR served none of them, so its Restart, Factory reset and Boot
// inactive slot buttons all failed with "Refused: error".

static bool require_auth(httpd_req_t *req)
{
    if (authorize(req, NULL)) {
        return true;
    }
    send_error(req, "403 Forbidden", "authorization required");
    return false;
}

// Answers, lets the response leave, then reboots. Runs on the httpd task, the
// same way dc_portal's own reset does.
static esp_err_t reply_and_restart(httpd_req_t *req, const char *event)
{
    dc_evlog_add("%s", event);
    cJSON *reply = cJSON_CreateObject();
    cJSON_AddBoolToObject(reply, "ok", true);
    cJSON_AddBoolToObject(reply, "rebooting", true);
    send_json(req, reply);
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK; // unreachable
}

static bool maintenance_allowed(httpd_req_t *req, const char *what)
{
    if (!require_auth(req)) {
        return false;
    }
    char message[160];
    if (refuse_reboot_if_on(what, message, sizeof(message)) != ESP_OK) {
        send_error(req, "409 Conflict", message);
        return false;
    }
    return true;
}

static esp_err_t restart_post(httpd_req_t *req)
{
    if (!maintenance_allowed(req, "a restart")) {
        return ESP_OK;
    }
    return reply_and_restart(req, "restart requested");
}

static esp_err_t factory_reset_post(httpd_req_t *req)
{
    if (!require_auth(req)) {
        return ESP_OK;
    }
    // Same guard as dc_portal's /api/v1/system/reset: the query string is
    // what separates a deliberate erase from a stray POST.
    char query[48];
    char value[24];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "confirm", value, sizeof(value)) != ESP_OK ||
        strcmp(value, "factory-reset") != 0) {
        return send_error(req, "400 Bad Request",
                          "factory reset requires confirm=factory-reset");
    }
    char message[160];
    if (refuse_reboot_if_on("a factory reset", message, sizeof(message)) != ESP_OK) {
        return send_error(req, "409 Conflict", message);
    }
    esp_err_t err = factory_reset(NULL);
    if (err == ESP_OK) {
        err = dc_wifi_clear_creds();
    }
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", esp_err_to_name(err));
    }
    return reply_and_restart(req, "factory reset");
}

static esp_err_t boot_inactive_post(httpd_req_t *req)
{
    if (!maintenance_allowed(req, "switching firmware slot")) {
        return ESP_OK;
    }
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t desc;
    if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK) {
        return send_error(req, "409 Conflict",
                          "the other slot holds no firmware to boot");
    }
    // Verifies the whole image before it becomes the boot partition, so a
    // blank or damaged slot is refused here rather than failing at boot.
    //
    // With a rollback-enabled bootloader, the image booted this way has to
    // confirm itself like any OTA. Stock firmware never does, so a switch back
    // to stock lasts until its next reset and then returns to DragonPWR. A
    // permanent return to stock is the serial restore in the README.
    esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK) {
        return send_error(req, "409 Conflict", esp_err_to_name(err));
    }
    char event[DC_EVLOG_TEXT_BYTES];
    snprintf(event, sizeof(event), "booting %s: %s %s", other->label,
             desc.project_name, desc.version);
    return reply_and_restart(req, event);
}

// ---------------------------------------------------- HTTP session diagnostics
// Connection callbacks run in the HTTP server task, as does the diagnostic GET.
// No heap allocation, extra FreeRTOS task, socket-policy change or GPIO access.
#define DP_HTTP_MAX_CLIENTS 4

typedef struct {
    uint32_t opened;
    uint32_t closed;
    uint32_t opened_at_limit;
    uint32_t closed_at_limit;
    uint16_t active;
    uint16_t peak;
} dp_http_session_diag_t;

static dp_http_session_diag_t s_http_sessions;

static esp_err_t http_session_open(httpd_handle_t server, int sockfd)
{
    (void)server;
    ++s_http_sessions.opened;
    ++s_http_sessions.active;
    if (s_http_sessions.active > s_http_sessions.peak) {
        s_http_sessions.peak = s_http_sessions.active;
    }
    if (s_http_sessions.active >= DP_HTTP_MAX_CLIENTS) {
        ++s_http_sessions.opened_at_limit;
    }
    ESP_LOGD(TAG, "HTTP client opened: fd=%d active=%u", sockfd,
             (unsigned)s_http_sessions.active);
    return ESP_OK;
}

static void http_session_close(httpd_handle_t server, int sockfd)
{
    (void)server;
    ++s_http_sessions.closed;
    if (s_http_sessions.active >= DP_HTTP_MAX_CLIENTS) {
        ++s_http_sessions.closed_at_limit;
    }
    if (s_http_sessions.active > 0) {
        --s_http_sessions.active;
    }
    ESP_LOGD(TAG, "HTTP client closed: fd=%d active=%u", sockfd,
             (unsigned)s_http_sessions.active);
    // A custom close_fn replaces the ESP-IDF default socket close. Closing the
    // descriptor here is mandatory, including for already-invalid descriptors.
    (void)close(sockfd);
}

// Read-only and auth-gated. Counters measure session pressure, not the reason
// for each close: closed_at_limit alone does NOT establish an LRU eviction.
static esp_err_t http_diag_get(httpd_req_t *req)
{
    if (!authorize(req, NULL)) {
        return send_error(req, "403 Forbidden", "authorization required");
    }
    char json[384];
    int n = snprintf(json, sizeof(json),
        "{\"sessions\":{\"active\":%u,\"peak\":%u,\"opened\":%" PRIu32
        ",\"closed\":%" PRIu32 ",\"opened_at_limit\":%" PRIu32
        ",\"closed_at_limit\":%" PRIu32 ",\"limit\":%u,\"lru_enabled\":true},"
        "\"heap\":{\"free\":%u,\"min_free\":%u,\"largest_block\":%u}}",
        (unsigned)s_http_sessions.active, (unsigned)s_http_sessions.peak,
        s_http_sessions.opened, s_http_sessions.closed,
        s_http_sessions.opened_at_limit, s_http_sessions.closed_at_limit,
        (unsigned)DP_HTTP_MAX_CLIENTS,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (n < 0 || (size_t)n >= sizeof(json)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "HTTP diagnostic response overflow");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, json);
}

// Meter diagnostics are a bounded RAM snapshot, never a hardware transaction.
static esp_err_t meter_diag_get(httpd_req_t *req)
{
#if defined(CONFIG_IDF_TARGET_ESP32C2)
    dp_meter_diag_t d = dp_meter_diagnostics();
    const dp_meter_tx_diag_t *t = &d.last_failure;
    const char *names[] = {"ok", "argument", "flush", "send", "rx_error",
        "timeout", "length", "guard_error", "trailing", "checksum"};
    cJSON *root = cJSON_CreateObject();
    if (!root) goto fail;
#define NUM(obj, key, value) do { if (!cJSON_AddNumberToObject(obj, key, value)) goto fail; } while (0)
    if (!cJSON_AddStringToObject(root, "experiment", "stock_transport_full_sweep_resync")) goto fail;
    NUM(root, "burst_positions", 15);
    NUM(root, "resync_attempts", d.resync_attempts);
    NUM(root, "resync_discarded_bytes", d.resync_discarded_bytes);
    NUM(root, "resync_deferred", d.resync_deferred);
    NUM(root, "now_us", d.now_us);
    if (!cJSON_AddBoolToObject(root, "frame_monitor_enabled", d.frame_monitor_enabled)) goto fail;
    NUM(root, "uart_data_events", d.uart_data_events);
    NUM(root, "uart_data_bytes", d.uart_data_bytes);
    NUM(root, "uart_break", d.uart_break);
    cJSON *positions = cJSON_AddArrayToObject(root, "positions");
    if (!positions) goto fail;
    for (unsigned i = 0; i < 15; ++i) {
        cJSON *p = cJSON_CreateObject();
        if (!p || !cJSON_AddItemToArray(positions, p)) { cJSON_Delete(p); goto fail; }
        NUM(p, "index", i+1);
        NUM(p, "attempts", d.position_attempts[i]);
        NUM(p, "timeouts", d.position_timeouts[i]);
    }
    NUM(root, "sweeps", d.sweeps);
    NUM(root, "successful_sweeps", d.successful_sweeps);
    NUM(root, "config_mismatches", d.config_mismatches);
    NUM(root, "attempt_us", d.attempt_us);
    NUM(root, "completed_us", d.completed_us);
    NUM(root, "success_us", d.success_us);
    NUM(root, "failure_us", d.failure_us);
    NUM(root, "stack_high_water", d.stack_high_water);
    NUM(root, "preflush_bytes", d.preflush_bytes);
    NUM(root, "preflush_query_errors", d.preflush_query_errors);
    NUM(root, "uart_parity_observed", d.uart_parity);
    NUM(root, "uart_frame_observed", d.uart_frame);
    NUM(root, "uart_fifo_overflow_observed", d.uart_fifo_overflow);
    NUM(root, "uart_buffer_full_observed", d.uart_buffer_full);
    cJSON *counts = cJSON_AddObjectToObject(root, "transactions");
    if (!counts) goto fail;
    for (unsigned i = 0; i < DP_METER_TX_COUNT; ++i) NUM(counts, names[i], d.transaction_counts[i]);
    NUM(root, "valid_mask", d.sweep.valid_mask);
    cJSON *f = cJSON_AddObjectToObject(root, "last_failure");
    if (!f) goto fail;
    NUM(f, "read_index", d.failed_read_index);
    NUM(f, "valid_mask", d.failure_sweep.valid_mask);
    NUM(f, "mismatch_mask", d.failure_sweep.mismatch_mask);
    const char *reason = !d.failure_us ? "none" :
        d.failure_sweep.mismatch_mask ? "config_mismatch" : names[t->result];
    if (!cJSON_AddStringToObject(f, "reason", reason)) goto fail;
    NUM(f, "register", t->reg);
    NUM(f, "width", t->width);
    if (d.failed_read_index) {
        NUM(f, "send_return_us", d.last_send_us);
        NUM(f, "rx_return_us", d.last_rx_us);
        NUM(f, "guard_end_us", d.last_guard_us);
        NUM(f, "prior_success_us", d.prior_success_us);
    }
    if (d.failed_read_index && t->result == DP_METER_TX_TIMEOUT) {
        NUM(f, "fifo_count", d.timeout_fifo_count);
        NUM(f, "raw_irq", d.timeout_raw_irq);
        NUM(f, "enabled_irq", d.timeout_enabled_irq);
        if (d.timeout_ring_valid) NUM(f, "ring_bytes", d.timeout_ring_bytes);
    }
    if (t->receive_attempted) NUM(f, "received", t->received);
    if (t->guard_attempted) {
        NUM(f, "guard_result", t->guard_result);
        if (t->guard_result == 1) NUM(f, "guard_byte", t->guard_byte);
    }
    if (t->checksum_available) NUM(f, "expected_checksum", t->expected_checksum);
    cJSON *bytes = cJSON_AddArrayToObject(f, "reply");
    if (!bytes) goto fail;
    for (int i = 0; t->receive_attempted && i < t->received && i < 5; ++i) {
        cJSON *byte = cJSON_CreateNumber(t->reply[i]);
        if (!byte || !cJSON_AddItemToArray(bytes, byte)) { cJSON_Delete(byte); goto fail; }
    }
    const uint32_t initial[] = {d.failed_partial.syscon, d.failed_partial.emucon,
        d.failed_partial.hfconst, d.failed_partial.emucon2};
    const char *keys[] = {"syscon", "emucon", "hfconst", "emucon2"};
    cJSON *before = cJSON_AddObjectToObject(f, "config_before");
    cJSON *after = cJSON_AddObjectToObject(f, "config_after");
    if (!before || !after) goto fail;
    for (unsigned i = 0; i < 4; ++i) {
        if (d.failure_sweep.valid_mask & (1u << i)) NUM(before, keys[i], initial[i]);
        if (d.failure_sweep.valid_mask & (1u << (11+i))) NUM(after, keys[i], d.failure_sweep.reread[i]);
    }
#undef NUM
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return send_json(req, root);
fail:
    cJSON_Delete(root);
    return send_error(req, "500 Internal Server Error", "meter diagnostics serialization failed");
#else
    return send_error(req, "404 Not Found", "meter unavailable");
#endif
}

// ------------------------------------------------------------------ routes

static const httpd_uri_t ROUTES[] = {
    { .uri = "/power",             .method = HTTP_GET,  .handler = power_page_get },
    { .uri = "/api/v2/info",       .method = HTTP_GET,  .handler = info_get },
    { .uri = "/api/v2/state",      .method = HTTP_GET,  .handler = state_get },
    { .uri = "/api/v2/logs",       .method = HTTP_GET,  .handler = logs_get },
    { .uri = "/api/v2/diag/http",  .method = HTTP_GET,  .handler = http_diag_get },
    { .uri = "/api/v2/diag/meter", .method = HTTP_GET,  .handler = meter_diag_get },
    { .uri = "/api/v2/events",     .method = HTTP_GET,  .handler = unsupported_events_get },
    { .uri = "/api/v2/command",    .method = HTTP_POST, .handler = command_post },
#if defined(CONFIG_IDF_TARGET_ESP32C3) && defined(CONFIG_DP_V2_GPIO7_EXPERIMENT)
    { .uri = "/api/v2/experimental/gpio7", .method = HTTP_POST, .handler = experimental_gpio7_post },
    { .uri = "/api/v2/experimental/power", .method = HTTP_POST, .handler = experimental_power_post },
#endif
    { .uri = "/api/v2/token",      .method = HTTP_POST, .handler = token_post },
    { .uri = "/api/v2/restart",       .method = HTTP_POST, .handler = restart_post },
    { .uri = "/api/v2/factory-reset", .method = HTTP_POST, .handler = factory_reset_post },
    { .uri = "/api/v2/boot-inactive", .method = HTTP_POST, .handler = boot_inactive_post },
    // Stock compatibility.
    { .uri = "/set",               .method = HTTP_POST, .handler = stock_set_post },
    { .uri = "/update_ele_data",   .method = HTTP_GET,  .handler = stock_state_get },
};

esp_err_t dp_portal_start(void)
{
    uint8_t mac[6] = {0};
    esp_efuse_mac_get_default(mac);
    snprintf(s_device_id, sizeof(s_device_id), "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    // Wi-Fi is already up (app_main starts it first), so esp_random() is
    // drawing on the RF noise source here, not the boot-time fallback.
    snprintf(s_boot_id, sizeof(s_boot_id), "%08" PRIx32, esp_random());

    // RAM: every open socket holds TCP send/receive buffers, and a browser
    // loading the UI opens up to six at once. Cap at four and let the server
    // recycle the least recently used one instead of refusing a fifth.
    // dc_portal still applies its stack floor on top of this.
    httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    http.max_open_sockets = DP_HTTP_MAX_CLIENTS;
    http.lru_purge_enable = true;
    http.open_fn = http_session_open;
    http.close_fn = http_session_close;
    memset(&s_http_sessions, 0, sizeof(s_http_sessions));

    const dc_portal_config_t config = {
        .product             = DP_PRODUCT,
        .display_name        = DP_DISPLAY_NAME,
        .product_routes      = ROUTES,
        .product_route_count = sizeof(ROUTES) / sizeof(ROUTES[0]),
        .describe_product    = describe_product,
        .apply_product       = apply_product,
        .authorize           = authorize,
        .guard_operation     = guard_operation,
        .factory_reset       = factory_reset,
        .httpd_config        = &http,
    };
    esp_err_t err = dc_portal_start(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "dc_portal_start failed: %s", esp_err_to_name(err));
        return err;
    }
    dc_evlog_add("portal up");
    return ESP_OK;
}
