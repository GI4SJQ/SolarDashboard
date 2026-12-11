#include <stdbool.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "display.h"
#include "lwip/sockets.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#define FORM_BODY_MAX 1024
#define DTU_RESPONSE_MAX 8192
#define WIFI_CONNECTED_BIT BIT0
#define TELEMETRY_POLL_INTERVAL_MS 15000
#define CHART_SAMPLE_INTERVAL_US (5LL * 60LL * 1000000LL)
#define DISPLAY_LOOP_INTERVAL_MS 100
#define PAGE_ROTATE_INTERVAL_US (12LL * 1000000LL)
#define PORTAL_ACTIVE_TIME_US (10LL * 60LL * 1000000LL)

static const char *TAG = "solar_dashboard";

typedef struct {
    char wifi_ssid[33];
    char wifi_password[64];
    char dtu_ip[16];
    char dtu_username[65];
    char dtu_password[65];
    char hoymiles_serial[33];
} app_config_t;

typedef struct {
    char body[DTU_RESPONSE_MAX];
    size_t length;
    bool overflow;
} http_response_buffer_t;

static app_config_t s_app_config;
static EventGroupHandle_t s_wifi_events;
static http_response_buffer_t s_http_response;
static esp_netif_t *s_ap_netif;
static esp_netif_t *s_sta_netif;
static bool s_portal_active;
static bool s_wifi_joined;
static int64_t s_portal_expires_us;

static const char setup_page[] =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Solar Dashboard Setup</title><style>"
    "body{font:16px system-ui,sans-serif;max-width:560px;margin:2rem auto;"
    "padding:0 1rem;color:#17212b;background:#f3f6f8}"
    "main{background:white;padding:1.5rem;border-radius:12px;box-shadow:"
    "0 2px 14px #18304418}h1{font-size:1.5rem;margin-top:0}"
    "label{display:block;font-weight:600;margin-top:1rem}"
    "input{box-sizing:border-box;width:100%;padding:.7rem;margin-top:.35rem;"
    "border:1px solid #aebbc5;border-radius:6px;font:inherit}"
    "button{margin-top:1.4rem;padding:.8rem 1rem;background:#087f5b;"
    "color:white;border:0;border-radius:6px;font:inherit;font-weight:700}"
    "p{line-height:1.5;color:#46545f}.note{font-size:.9rem}</style></head>"
    "<body><main><h1>Solar Dashboard setup</h1>"
    "<p>Connect this device to your WPA2 Wi-Fi and enter the OpenDTU-onBattery "
    "connection details. Settings are stored on this device.</p>"
    "<form method=\"post\" action=\"/save\">"
    "<label>Wi-Fi network name (SSID)<input name=\"ssid\" maxlength=\"32\" "
    "autocomplete=\"username\" required></label>"
    "<label>Wi-Fi password<input name=\"wifi_password\" type=\"password\" "
    "maxlength=\"63\" autocomplete=\"new-password\" required></label>"
    "<label>OpenDTU IP address<input name=\"dtu_ip\" type=\"text\" "
    "inputmode=\"decimal\" placeholder=\"192.168.1.50\" required></label>"
    "<label>OpenDTU username<input name=\"dtu_username\" maxlength=\"64\" "
    "autocomplete=\"username\" required></label>"
    "<label>OpenDTU password<input name=\"dtu_password\" type=\"password\" "
    "maxlength=\"64\" autocomplete=\"new-password\" required></label>"
    "<label>Hoymiles inverter serial number<input name=\"serial\" "
    "maxlength=\"32\" required></label>"
    "<button type=\"submit\">Save and connect</button></form>"
    "<p class=\"note\">Setup access point: <strong>SolarDashboard-Setup</strong>"
    " (open network). Open <strong>http://192.168.4.1</strong> while connected "
    "to it. Use this setup network locally.</p></main></body></html>";

static bool copy_value(char *destination, size_t capacity, const char *value)
{
    size_t length = strlen(value);
    if (length == 0 || length >= capacity) {
        return false;
    }
    memcpy(destination, value, length + 1);
    return true;
}

static esp_err_t decode_component(const char *source, size_t length,
                                  char *destination, size_t capacity)
{
    size_t written = 0;
    for (size_t i = 0; i < length; ++i) {
        unsigned char value = (unsigned char)source[i];
        if (value == '+') {
            value = ' ';
        } else if (value == '%') {
            if (i + 2 >= length) {
                return ESP_ERR_INVALID_ARG;
            }
            char hex[3] = {source[i + 1], source[i + 2], '\0'};
            char *end = NULL;
            unsigned long decoded = strtoul(hex, &end, 16);
            if (end != hex + 2 || decoded == 0 || decoded > 0xff) {
                return ESP_ERR_INVALID_ARG;
            }
            value = (unsigned char)decoded;
            i += 2;
        }
        if (written + 1 >= capacity) {
            return ESP_ERR_INVALID_SIZE;
        }
        destination[written++] = (char)value;
    }
    destination[written] = '\0';
    return ESP_OK;
}

static esp_err_t assign_form_value(app_config_t *config, const char *key,
                                   const char *value)
{
    if (strcmp(key, "ssid") == 0) {
        return copy_value(config->wifi_ssid, sizeof(config->wifi_ssid), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strcmp(key, "wifi_password") == 0) {
        return copy_value(config->wifi_password, sizeof(config->wifi_password), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strcmp(key, "dtu_ip") == 0) {
        return copy_value(config->dtu_ip, sizeof(config->dtu_ip), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strcmp(key, "dtu_username") == 0) {
        return copy_value(config->dtu_username, sizeof(config->dtu_username), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strcmp(key, "dtu_password") == 0) {
        return copy_value(config->dtu_password, sizeof(config->dtu_password), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    if (strcmp(key, "serial") == 0) {
        return copy_value(config->hoymiles_serial,
                          sizeof(config->hoymiles_serial), value)
                   ? ESP_OK : ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static esp_err_t parse_form(const char *body, size_t body_length,
                            app_config_t *config)
{
    size_t offset = 0;
    while (offset < body_length) {
        size_t end = offset;
        while (end < body_length && body[end] != '&') {
            ++end;
        }
        size_t equals = offset;
        while (equals < end && body[equals] != '=') {
            ++equals;
        }

        char key[32];
        char value[128];
        esp_err_t err = decode_component(body + offset, equals - offset,
                                         key, sizeof(key));
        if (err != ESP_OK) {
            return err;
        }
        size_t value_start = equals < end ? equals + 1 : end;
        err = decode_component(body + value_start, end - value_start,
                               value, sizeof(value));
        if (err != ESP_OK) {
            return err;
        }
        err = assign_form_value(config, key, value);
        if (err != ESP_OK) {
            return err;
        }
        offset = end + 1;
    }
    return ESP_OK;
}

static esp_err_t save_config(const app_config_t *config)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("solar", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, "ssid", config->wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(handle, "wifi_pass", config->wifi_password);
    if (err == ESP_OK) err = nvs_set_str(handle, "dtu_ip", config->dtu_ip);
    if (err == ESP_OK) err = nvs_set_str(handle, "dtu_user", config->dtu_username);
    if (err == ESP_OK) err = nvs_set_str(handle, "dtu_pass", config->dtu_password);
    if (err == ESP_OK) err = nvs_set_str(handle, "hm_serial", config->hoymiles_serial);
    if (err == ESP_OK) err = nvs_commit(handle);

    nvs_close(handle);
    return err;
}

static esp_err_t load_string(nvs_handle_t handle, const char *key,
                             char *destination, size_t capacity)
{
    size_t length = capacity;
    esp_err_t err = nvs_get_str(handle, key, destination, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        destination[0] = '\0';
        return ESP_OK;
    }
    return err;
}

static esp_err_t load_config(app_config_t *config)
{
    memset(config, 0, sizeof(*config));
    nvs_handle_t handle;
    esp_err_t err = nvs_open("solar", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    err = load_string(handle, "ssid", config->wifi_ssid, sizeof(config->wifi_ssid));
    if (err == ESP_OK) err = load_string(handle, "wifi_pass", config->wifi_password, sizeof(config->wifi_password));
    if (err == ESP_OK) err = load_string(handle, "dtu_ip", config->dtu_ip, sizeof(config->dtu_ip));
    if (err == ESP_OK) err = load_string(handle, "dtu_user", config->dtu_username, sizeof(config->dtu_username));
    if (err == ESP_OK) err = load_string(handle, "dtu_pass", config->dtu_password, sizeof(config->dtu_password));
    if (err == ESP_OK) err = load_string(handle, "hm_serial", config->hoymiles_serial, sizeof(config->hoymiles_serial));
    nvs_close(handle);
    return err;
}

static bool has_complete_config(const app_config_t *config)
{
    return config->wifi_ssid[0] && config->wifi_password[0] &&
           config->dtu_ip[0] && config->dtu_username[0] &&
           config->dtu_password[0] && config->hoymiles_serial[0];
}

static esp_err_t http_response_event_handler(esp_http_client_event_t *event)
{
    http_response_buffer_t *response = event->user_data;
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) {
        return ESP_OK;
    }

    size_t chunk_length = (size_t)event->data_len;
    if (chunk_length >= sizeof(response->body) - response->length) {
        response->overflow = true;
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(response->body + response->length, event->data, chunk_length);
    response->length += chunk_length;
    response->body[response->length] = '\0';
    return ESP_OK;
}

static bool json_read_item_number(const cJSON *item, float *value)
{
    if (cJSON_IsNumber(item)) {
        *value = (float)item->valuedouble;
        return true;
    }
    if (!cJSON_IsObject(item)) {
        return false;
    }

    const char *number_names[] = {"v", "value", "power", "Power",
                                  "activePower", "ActivePower",
                                  "watts", "Watts", "W"};
    for (size_t i = 0; i < sizeof(number_names) / sizeof(number_names[0]); ++i) {
        cJSON *number = cJSON_GetObjectItemCaseSensitive(item, number_names[i]);
        if (cJSON_IsNumber(number)) {
            *value = (float)number->valuedouble;
            return true;
        }
    }
    return false;
}

static bool json_read_number(const cJSON *object, const char *name, float *value)
{
    return json_read_item_number(
        cJSON_GetObjectItemCaseSensitive(object, name), value);
}

static void parse_inverter_strings(cJSON *inverter,
                                   solar_display_data_t *data)
{
    cJSON *dc_channels = cJSON_GetObjectItemCaseSensitive(inverter, "DC");
    if (!cJSON_IsArray(dc_channels) && !cJSON_IsObject(dc_channels)) {
        return;
    }

    size_t index = 0;
    cJSON *channel = NULL;
    cJSON_ArrayForEach(channel, dc_channels) {
        if (index >= SOLAR_INVERTER_STRING_COUNT) {
            break;
        }
        if (!cJSON_IsObject(channel)) {
            continue;
        }

        solar_inverter_string_data_t *string = &data->strings[index++];
        string->has_power =
            json_read_number(channel, "Power", &string->power_w) &&
            isfinite(string->power_w);
        string->has_yield_day =
            json_read_number(channel, "YieldDay", &string->yield_day_wh) &&
            isfinite(string->yield_day_wh);
        string->has_yield_total =
            json_read_number(channel, "YieldTotal", &string->yield_total_kwh) &&
            isfinite(string->yield_total_kwh);
    }
}

static void normalize_json_key(const char *key, char *normalized, size_t capacity)
{
    size_t written = 0;
    while (*key != '\0' && written + 1 < capacity) {
        char character = *key++;
        if (character >= 'A' && character <= 'Z') {
            character = (char)(character - 'A' + 'a');
        }
        if ((character >= 'a' && character <= 'z') ||
            (character >= '0' && character <= '9')) {
            normalized[written++] = character;
        }
    }
    normalized[written] = '\0';
}

static bool is_grid_metric_key(const char *key)
{
    return strcmp(key, "gridpower") == 0 ||
           strcmp(key, "meterpower") == 0 ||
           strcmp(key, "powergrid") == 0 ||
           strcmp(key, "powermeter") == 0 ||
           strcmp(key, "gridactivepower") == 0 ||
           strcmp(key, "meteractivepower") == 0 ||
           strcmp(key, "activegridpower") == 0 ||
           strcmp(key, "activemeterpower") == 0;
}

static bool is_grid_container_key(const char *key)
{
    return strcmp(key, "grid") == 0 || strcmp(key, "meter") == 0 ||
           strcmp(key, "gridmeter") == 0 ||
           strcmp(key, "powermeter") == 0;
}

static bool is_power_value_key(const char *key)
{
    return strcmp(key, "power") == 0 ||
           strcmp(key, "activepower") == 0 ||
           strcmp(key, "watts") == 0 || strcmp(key, "w") == 0;
}

static bool find_grid_power_recursive(const cJSON *object, bool in_grid,
                                      unsigned depth, float *value)
{
    if (depth > 12) {
        return false;
    }

    if (cJSON_IsArray(object)) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, object) {
            if (find_grid_power_recursive(item, in_grid, depth + 1, value)) {
                return true;
            }
        }
        return false;
    }
    if (!cJSON_IsObject(object)) {
        return false;
    }

    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, object) {
        char key[40];
        normalize_json_key(item->string ? item->string : "", key, sizeof(key));
        bool item_in_grid = in_grid || is_grid_container_key(key);

        if ((is_grid_metric_key(key) || (in_grid && is_power_value_key(key))) &&
            json_read_item_number(item, value)) {
            return true;
        }
        if (find_grid_power_recursive(item, item_in_grid, depth + 1, value)) {
            return true;
        }
    }
    return false;
}

static esp_err_t fetch_dtu_status(const app_config_t *config,
                                  solar_display_data_t *data)
{
    char url[128];
    int url_length = snprintf(url, sizeof(url),
                              "http://%s/api/livedata/status?inv=%s",
                              config->dtu_ip, config->hoymiles_serial);
    if (url_length < 0 || (size_t)url_length >= sizeof(url)) {
        return ESP_ERR_INVALID_SIZE;
    }

    memset(&s_http_response, 0, sizeof(s_http_response));
    const esp_http_client_config_t http_config = {
        .url = url,
        .username = config->dtu_username,
        .password = config->dtu_password,
        .auth_type = HTTP_AUTH_TYPE_BASIC,
        .timeout_ms = 5000,
        .buffer_size = 1024,
        .event_handler = http_response_event_handler,
        .user_data = &s_http_response,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err != ESP_OK) {
        return s_http_response.overflow ? ESP_ERR_INVALID_SIZE : err;
    }
    if (status_code != 200) {
        ESP_LOGW(TAG, "OpenDTU returned HTTP %d", status_code);
        return ESP_FAIL;
    }
    if (s_http_response.length == 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *root = cJSON_ParseWithLength(s_http_response.body,
                                        s_http_response.length);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *totals = cJSON_GetObjectItemCaseSensitive(root, "total");
    cJSON *inverters = cJSON_GetObjectItemCaseSensitive(root, "inverters");
    cJSON *selected_inverter = NULL;
    if (cJSON_IsArray(inverters)) {
        cJSON *inverter = NULL;
        cJSON_ArrayForEach(inverter, inverters) {
            cJSON *serial = cJSON_GetObjectItemCaseSensitive(inverter, "serial");
            if (cJSON_IsString(serial) &&
                strcmp(serial->valuestring, config->hoymiles_serial) == 0) {
                selected_inverter = inverter;
                break;
            }
        }
    }

    float yield_total_kwh = 0.0f;
    float yield_day_wh = 0.0f;
    float inverter_power_w = 0.0f;
    bool readings_found =
        selected_inverter != NULL &&
        json_read_number(totals, "YieldTotal", &yield_total_kwh) &&
        json_read_number(totals, "YieldDay", &yield_day_wh) &&
        json_read_number(totals, "Power", &inverter_power_w) &&
        isfinite(yield_total_kwh) && isfinite(yield_day_wh) &&
        isfinite(inverter_power_w);

    data->dtu_online = true;
    data->has_readings = readings_found;
    data->yield_total_kwh = yield_total_kwh;
    data->yield_day_wh = yield_day_wh;
    data->inverter_power_w = inverter_power_w;
    if (selected_inverter != NULL) {
        parse_inverter_strings(selected_inverter, data);
    }
    data->has_grid_power =
        find_grid_power_recursive(root, false, 0, &data->grid_power_w) &&
        isfinite(data->grid_power_w);
    if (!data->has_grid_power) {
        ESP_LOGW(TAG, "OpenDTU status contains no recognized grid/meter power field");
    }
    cJSON_Delete(root);
    return readings_found ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static void restart_task(void *argument)
{
    (void)argument;
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

static esp_err_t root_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");

    if (s_wifi_joined && has_complete_config(&s_app_config)) {
        char ip_text[16] = "N/A";
        char ssid_text[33] = "N/A";
        if (s_sta_netif != NULL) {
            esp_netif_ip_info_t ip_info;
            if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK) {
                snprintf(ip_text, sizeof(ip_text), IPSTR,
                         IP2STR(&ip_info.ip));
            }
        }
        wifi_config_t wifi_config;
        memset(&wifi_config, 0, sizeof(wifi_config));
        if (esp_wifi_get_config(WIFI_IF_STA, &wifi_config) == ESP_OK) {
            memcpy(ssid_text, wifi_config.sta.ssid,
                   sizeof(wifi_config.sta.ssid));
            ssid_text[sizeof(ssid_text) - 1] = '\0';
        }

        char page[2200];
        int length = snprintf(
            page, sizeof(page),
            "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
            "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>Solar Dashboard Configuration</title><style>"
            "body{font:16px system-ui,sans-serif;max-width:560px;margin:2rem auto;"
            "padding:0 1rem;color:#17212b;background:#f3f6f8}"
            "main{background:white;padding:1.5rem;border-radius:12px;"
            "box-shadow:0 2px 14px #18304418}"
            "h1{font-size:1.5rem;margin-top:0}dl{display:grid;"
            "grid-template-columns:auto 1fr;gap:.6rem 1rem}"
            "dt{font-weight:700}dd{margin:0}label{display:block;"
            "font-weight:600;margin-top:1.2rem}"
            "input{box-sizing:border-box;width:100%%;padding:.7rem;"
            "margin-top:.35rem;border:1px solid #aebbc5;"
            "border-radius:6px;font:inherit}"
            "button{margin-top:1.2rem;padding:.8rem 1rem;background:#087f5b;"
            "color:white;border:0;border-radius:6px;font:inherit;"
            "font-weight:700}p{line-height:1.5;color:#46545f}</style></head>"
            "<body><main><h1>Solar Dashboard configuration</h1>"
            "<dl><dt>Wi-Fi SSID</dt><dd>%s</dd>"
            "<dt>IP address</dt><dd>%s</dd></dl>"
            "<form method=\"post\" action=\"/enable-setup\">"
            "<label>Hoymiles serial number (password)"
            "<input name=\"password\" type=\"password\" maxlength=\"32\" "
            "autocomplete=\"current-password\" required></label>"
            "<button type=\"submit\">Enable setup for 10 minutes</button>"
            "</form><p>The setup page is disabled while this device remains "
            "connected to Wi-Fi.</p></main></body></html>",
            ssid_text, ip_text);
        if (length < 0 || (size_t)length >= sizeof(page)) {
            return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                       "Could not build configuration page");
        }
        return httpd_resp_send(request, page, HTTPD_RESP_USE_STRLEN);
    }

    if (s_portal_active) {
        return httpd_resp_send(request, setup_page, HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN,
                               "Configuration is disabled");
}

static esp_err_t setup_page_handler(httpd_req_t *request)
{
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (!s_portal_active) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN,
                                   "Configuration window has expired");
    }
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_send(request, setup_page, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t activate_setup_portal(void)
{
    s_portal_active = true;
    s_portal_expires_us = esp_timer_get_time() + PORTAL_ACTIVE_TIME_US;

    wifi_config_t ap_config = {0};
    memcpy(ap_config.ap.ssid, "SolarDashboard-Setup",
           sizeof("SolarDashboard-Setup") - 1);
    ap_config.ap.ssid_len = sizeof("SolarDashboard-Setup") - 1;
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_OPEN;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_config);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Setup portal enabled for 10 minutes");
    }
    return err;
}

static esp_err_t enable_setup_handler(httpd_req_t *request)
{
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (request->content_len <= 0 || request->content_len > 256) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid form size");
    }

    char body[257];
    int received = httpd_req_recv(request, body, request->content_len);
    if (received != (int)request->content_len) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Could not read form");
    }
    body[received] = '\0';

    char key[32] = {0};
    char password[33] = {0};
    char *separator = strchr(body, '=');
    if (separator == NULL) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid form");
    }
    size_t key_length = (size_t)(separator - body);
    esp_err_t err = decode_component(body, key_length, key, sizeof(key));
    if (err != ESP_OK ||
        decode_component(separator + 1,
                          strlen(separator + 1), password,
                          sizeof(password)) != ESP_OK ||
        strcmp(key, "password") != 0 ||
        s_app_config.hoymiles_serial[0] == '\0' ||
        strcmp(password, s_app_config.hoymiles_serial) != 0) {
        httpd_resp_set_status(request, "401 Unauthorized");
        httpd_resp_set_type(request, "text/plain");
        return httpd_resp_sendstr(request,
                                  "Incorrect Hoymiles serial number");
    }

    err = activate_setup_portal();
    if (err != ESP_OK) {
        s_portal_active = false;
        s_portal_expires_us = 0;
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Could not enable setup portal");
    }

    httpd_resp_set_status(request, "303 See Other");
    httpd_resp_set_hdr(request, "Location", "/setup");
    httpd_resp_set_type(request, "text/plain");
    return httpd_resp_sendstr(request,
                              "Setup enabled for 10 minutes");
}

static void disable_setup_portal(void)
{
    if (!s_portal_active) {
        return;
    }
    s_portal_active = false;
    s_portal_expires_us = 0;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_LOGI(TAG, "Configuration portal disabled");
}

static void portal_expiry_task(void *argument)
{
    (void)argument;
    while (true) {
        if (s_portal_active && s_portal_expires_us != 0 &&
            esp_timer_get_time() >= s_portal_expires_us) {
            disable_setup_portal();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static esp_err_t save_handler(httpd_req_t *request)
{
    if (!s_portal_active) {
        return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN,
                                   "Configuration window is closed");
    }
    if (request->content_len == 0 || request->content_len > FORM_BODY_MAX) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                   "Invalid form size");
    }

    char body[FORM_BODY_MAX + 1];
    size_t received = 0;
    while (received < request->content_len) {
        int count = httpd_req_recv(request, body + received,
                                   request->content_len - received);
        if (count <= 0) {
            return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST,
                                       "Could not read form");
        }
        received += (size_t)count;
    }
    body[received] = '\0';

    app_config_t config = {0};
    esp_err_t err = parse_form(body, received, &config);
    struct in_addr address;
    if (err != ESP_OK || !has_complete_config(&config) ||
        strlen(config.wifi_password) < 8 ||
        strlen(config.wifi_password) > 63 ||
        inet_pton(AF_INET, config.dtu_ip, &address) != 1) {
        return httpd_resp_send_err(
            request, HTTPD_400_BAD_REQUEST,
            "Check all fields, use a WPA2 password of 8-63 characters, and enter a valid IPv4 address");
    }

    err = save_config(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Could not save configuration: %s", esp_err_to_name(err));
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "Could not save settings");
    }

    httpd_resp_set_type(request, "text/html; charset=utf-8");
    err = httpd_resp_sendstr(
        request,
        "<!doctype html><html><meta charset=\"utf-8\"><meta "
        "name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>Settings saved</title><body style=\"font:16px system-ui;"
        "max-width:34rem;margin:3rem auto;padding:0 1rem\"><h1>Settings "
        "saved</h1><p>The device is restarting and will connect to your "
        "Wi-Fi network. The setup page will be disabled after joining.</p>"
        "</body></html>");
    if (err == ESP_OK) {
        BaseType_t created = xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
        if (created != pdPASS) {
            ESP_LOGE(TAG, "Could not create restart task");
            return ESP_FAIL;
        }
    }
    return err;
}

static httpd_handle_t start_web_server(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 6;
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    const httpd_uri_t root_uri = {
        .uri = "/", .method = HTTP_GET, .handler = root_handler, .user_ctx = NULL
    };
    const httpd_uri_t setup_uri = {
        .uri = "/setup", .method = HTTP_GET, .handler = setup_page_handler, .user_ctx = NULL
    };
    const httpd_uri_t enable_uri = {
        .uri = "/enable-setup", .method = HTTP_POST, .handler = enable_setup_handler, .user_ctx = NULL
    };
    const httpd_uri_t save_uri = {
        .uri = "/save", .method = HTTP_POST, .handler = save_handler, .user_ctx = NULL
    };
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &setup_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &enable_uri));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &save_uri));
    return server;
}

static void wifi_event_handler(void *argument, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)argument;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        s_wifi_joined = false;
        ESP_LOGW(TAG, "Wi-Fi connection lost; retrying");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi connected; device IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_wifi_joined = true;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
        disable_setup_portal();
    }
}

static void start_wifi(const app_config_t *app_config)
{
    s_ap_netif = esp_netif_create_default_wifi_ap();
    s_sta_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                               wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               wifi_event_handler, NULL));

    wifi_config_t ap_config = {0};
    memcpy(ap_config.ap.ssid, "SolarDashboard-Setup",
           sizeof("SolarDashboard-Setup") - 1);
    ap_config.ap.ssid_len = sizeof("SolarDashboard-Setup") - 1;
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_netif_set_hostname(s_sta_netif, "SolarDashboard"));
    if (has_complete_config(app_config)) {
        wifi_config_t sta_config = {0};
        memcpy(sta_config.sta.ssid, app_config->wifi_ssid,
               strlen(app_config->wifi_ssid));
        memcpy(sta_config.sta.password, app_config->wifi_password,
               strlen(app_config->wifi_password));
        sta_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    }
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Setup portal ready at http://192.168.4.1 (Wi-Fi: SolarDashboard-Setup)");
    if (has_complete_config(app_config)) {
        ESP_ERROR_CHECK(esp_wifi_connect());
    }
}

static void record_chart_sample(int32_t *samples, size_t *sample_count,
                                size_t *oldest_sample, float power_w)
{
    int32_t sample = power_w >= (float)INT32_MAX
                         ? INT32_MAX
                         : (power_w <= 0.0f ? 0 : (int32_t)lroundf(power_w));
    size_t index;
    if (*sample_count < SOLAR_CHART_SAMPLE_COUNT) {
        index = (*oldest_sample + *sample_count) % SOLAR_CHART_SAMPLE_COUNT;
        ++*sample_count;
    } else {
        index = *oldest_sample;
        *oldest_sample = (*oldest_sample + 1) % SOLAR_CHART_SAMPLE_COUNT;
    }
    samples[index] = sample;
}

static void solar_display_task(void *argument)
{
    (void)argument;
    solar_display_data_t display_data = {0};
    int32_t samples[SOLAR_CHART_SAMPLE_COUNT];
    size_t sample_count = 0;
    size_t oldest_sample = 0;
    int64_t last_sample_time_us = 0;
    int64_t next_telemetry_time_us = 0;
    int64_t next_network_refresh_us = 0;
    int64_t next_page_change_us =
        esp_timer_get_time() + PAGE_ROTATE_INTERVAL_US;
    solar_display_page_t page = SOLAR_DISPLAY_PAGE_OVERVIEW;
    bool screen_dirty = true;

    while (true) {
        int64_t now_us = esp_timer_get_time();
        if (now_us >= next_network_refresh_us) {
            display_data.ip_address[0] = '\0';
            display_data.wifi_ssid[0] = '\0';
            if (s_sta_netif != NULL) {
                esp_netif_ip_info_t ip_info;
                if (esp_netif_get_ip_info(s_sta_netif, &ip_info) == ESP_OK &&
                    ip_info.ip.addr != 0) {
                    snprintf(display_data.ip_address,
                             sizeof(display_data.ip_address), IPSTR,
                             IP2STR(&ip_info.ip));
                }
            }
            wifi_config_t wifi_config;
            memset(&wifi_config, 0, sizeof(wifi_config));
            if (esp_wifi_get_config(WIFI_IF_STA, &wifi_config) == ESP_OK) {
                memcpy(display_data.wifi_ssid, wifi_config.sta.ssid,
                       sizeof(wifi_config.sta.ssid));
                display_data.wifi_ssid[sizeof(display_data.wifi_ssid) - 1] = '\0';
            }
            display_data.portal_active = s_portal_active;
            display_data.portal_remaining_seconds = 0;
            if (s_portal_active && s_portal_expires_us > now_us) {
                display_data.portal_remaining_seconds =
                    (int)((s_portal_expires_us - now_us +
                           1000000LL - 1) / 1000000LL);
            }
            next_network_refresh_us = now_us + 1000000LL;
            screen_dirty = true;
        }
        if (solar_display_poll_touch()) {
            if (page == SOLAR_DISPLAY_PAGE_NETWORK) {
                if (!s_portal_active && s_wifi_joined) {
                    esp_err_t err = activate_setup_portal();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "Could not enable setup portal from display");
                    }
                }
            } else if (page == SOLAR_DISPLAY_PAGE_OVERVIEW) {
                page = SOLAR_DISPLAY_PAGE_STRINGS;
            } else {
                page = SOLAR_DISPLAY_PAGE_NETWORK;
            }
            next_page_change_us = now_us + PAGE_ROTATE_INTERVAL_US;
            screen_dirty = true;
        }

        if (now_us >= next_page_change_us) {
            if (page == SOLAR_DISPLAY_PAGE_OVERVIEW) {
                page = SOLAR_DISPLAY_PAGE_STRINGS;
            } else if (page == SOLAR_DISPLAY_PAGE_STRINGS) {
                page = SOLAR_DISPLAY_PAGE_NETWORK;
            } else {
                page = SOLAR_DISPLAY_PAGE_OVERVIEW;
            }
            next_page_change_us = now_us + PAGE_ROTATE_INTERVAL_US;
            screen_dirty = true;
        }

        bool configured = has_complete_config(&s_app_config);
        EventBits_t bits = xEventGroupGetBits(s_wifi_events);
        bool wifi_connected =
            configured && (bits & WIFI_CONNECTED_BIT) != 0;
        if (!wifi_connected) {
            next_telemetry_time_us = 0;
            if (display_data.dtu_online) {
                display_data.dtu_online = false;
                screen_dirty = true;
            }
        } else if (now_us >= next_telemetry_time_us) {
            solar_display_data_t latest = {0};
            esp_err_t err = fetch_dtu_status(&s_app_config, &latest);
            next_telemetry_time_us =
                esp_timer_get_time() +
                (int64_t)TELEMETRY_POLL_INTERVAL_MS * 1000;
            if (err == ESP_OK || err == ESP_ERR_NOT_FOUND) {
                display_data = latest;
                screen_dirty = true;
                if (err == ESP_ERR_NOT_FOUND) {
                    ESP_LOGW(TAG, "No live inverter readings for serial %s",
                             s_app_config.hoymiles_serial);
                }
                if (latest.has_readings) {
                    int64_t sample_time_us = esp_timer_get_time();
                    if (last_sample_time_us == 0 ||
                        sample_time_us - last_sample_time_us >=
                            CHART_SAMPLE_INTERVAL_US) {
                        record_chart_sample(samples, &sample_count,
                                            &oldest_sample,
                                            latest.inverter_power_w);
                        last_sample_time_us = sample_time_us;
                    }
                }
            } else {
                display_data.dtu_online = false;
                screen_dirty = true;
                ESP_LOGW(TAG, "OpenDTU telemetry request failed: %s",
                         esp_err_to_name(err));
            }
        }

        if (screen_dirty) {
            esp_err_t render_err = solar_display_render(
                &display_data, samples, sample_count, oldest_sample, page);
            if (render_err != ESP_OK) {
                ESP_LOGE(TAG, "Could not render dashboard: %s",
                         esp_err_to_name(render_err));
            }
            screen_dirty = false;
        }
        vTaskDelay(pdMS_TO_TICKS(DISPLAY_LOOP_INTERVAL_MS));
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES ||
        err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ESP_ERROR_CHECK(solar_display_init());

    ESP_ERROR_CHECK(load_config(&s_app_config));
    s_portal_active = !has_complete_config(&s_app_config);
    s_wifi_events = xEventGroupCreate();
    if (s_wifi_events == NULL) {
        ESP_ERROR_CHECK(ESP_ERR_NO_MEM);
    }
    start_wifi(&s_app_config);
    (void)start_web_server();

    BaseType_t portal_task_created =
        xTaskCreate(portal_expiry_task, "portal_expiry", 4096, NULL, 3, NULL);
    if (portal_task_created != pdPASS) {
        ESP_ERROR_CHECK(ESP_FAIL);
    }
    BaseType_t created = xTaskCreate(solar_display_task, "solar_display",
                                     8192, NULL, 4, NULL);
    if (created != pdPASS) {
        ESP_ERROR_CHECK(ESP_FAIL);
    }
}
