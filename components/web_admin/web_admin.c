#include "web_admin.h"
#include "bl0942.h"
#include "board_io.h"
#include "homekit_bridge.h"
#include "mqtt_bridge.h"
#include "scheduler.h"
#include "wifi_portal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "web_admin";

#define NVS_NS_WEB      "web_cfg"
#define NVS_KEY_AUTH_EN "auth_en"
#define NVS_KEY_USER    "auth_user"
#define NVS_KEY_PASS    "auth_pass"

#ifndef CONFIG_MIPLUG_HAP_SETUP_CODE
#define CONFIG_MIPLUG_HAP_SETUP_CODE "111-22-333"
#endif

/* Embedded gzipped web assets generated at build time */
extern const uint8_t index_html_gz_start[] asm("_binary_index_html_gz_start");
extern const uint8_t index_html_gz_end[]   asm("_binary_index_html_gz_end");
extern const uint8_t style_css_gz_start[]  asm("_binary_style_css_gz_start");
extern const uint8_t style_css_gz_end[]    asm("_binary_style_css_gz_end");
extern const uint8_t app_js_gz_start[]     asm("_binary_app_js_gz_start");
extern const uint8_t app_js_gz_end[]       asm("_binary_app_js_gz_end");

static httpd_handle_t s_server = NULL;
static bool s_auth_enable = false;
static char s_auth_user[32] = "admin";
static char s_auth_pass[32] = "admin";

/* Minimal zero-dependency JSON helpers */
static void json_escape(const char *in, char *out, size_t out_sz)
{
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 2 < out_sz; i++) {
        char c = in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = c;
        } else if ((unsigned char)c >= 0x20) {
            out[j++] = c;
        }
    }
    out[j] = '\0';
}

static const char *json_find_val(const char *json, const char *key)
{
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

static bool json_get_str(const char *json, const char *key, char *out, size_t out_sz)
{
    const char *p = json_find_val(json, key);
    if (!p || *p != '"') return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < out_sz) {
        if (*p == '\\' && *(p + 1)) p++;
        out[j++] = *p++;
    }
    out[j] = '\0';
    return true;
}

static bool json_get_bool(const char *json, const char *key, bool *out)
{
    const char *p = json_find_val(json, key);
    if (!p) return false;
    if (strncmp(p, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool json_get_double(const char *json, const char *key, double *out)
{
    const char *p = json_find_val(json, key);
    if (!p) return false;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return false;
    *out = v;
    return true;
}

static void load_auth_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WEB, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 0;
        if (nvs_get_u8(h, NVS_KEY_AUTH_EN, &en) == ESP_OK) {
            s_auth_enable = (en != 0);
        }
        size_t ul = sizeof(s_auth_user);
        nvs_get_str(h, NVS_KEY_USER, s_auth_user, &ul);
        size_t pl = sizeof(s_auth_pass);
        nvs_get_str(h, NVS_KEY_PASS, s_auth_pass, &pl);
        nvs_close(h);
    }
}

static void save_auth_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WEB, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY_AUTH_EN, s_auth_enable ? 1 : 0);
        nvs_set_str(h, NVS_KEY_USER, s_auth_user);
        nvs_set_str(h, NVS_KEY_PASS, s_auth_pass);
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool check_auth(httpd_req_t *req)
{
    if (!s_auth_enable || wifi_portal_get_state() == WIFI_PORTAL_STATE_AP_PORTAL_ACTIVE) {
        return true;
    }

    char auth_hdr[160] = {0};
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth_hdr, sizeof(auth_hdr)) == ESP_OK &&
        strncmp(auth_hdr, "Basic ", 6) == 0) {
        char expected_raw[72];
        snprintf(expected_raw, sizeof(expected_raw), "%s:%s", s_auth_user, s_auth_pass);
        unsigned char expected_b64[128] = {0};
        size_t out_len = 0;
        if (mbedtls_base64_encode(expected_b64, sizeof(expected_b64) - 1, &out_len,
                                  (const unsigned char *)expected_raw, strlen(expected_raw)) == 0) {
            if (strcmp(auth_hdr + 6, (const char *)expected_b64) == 0) {
                return true;
            }
        }
    }

    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"MiPlug3\"");
    httpd_resp_send(req, "Unauthorized", HTTPD_RESP_USE_STRLEN);
    return false;
}

static esp_err_t send_gz_asset(httpd_req_t *req, const char *content_type,
                               const uint8_t *start, const uint8_t *end, bool cache)
{
    httpd_resp_set_type(req, content_type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", cache ? "max-age=86400" : "no-cache");
    return httpd_resp_send(req, (const char *)start, (ssize_t)(end - start));
}

static esp_err_t send_json_str(httpd_req_t *req, const char *json)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static char *read_req_body(httpd_req_t *req, size_t max_len)
{
    if (req->content_len <= 0 || (size_t)req->content_len > max_len) {
        return NULL;
    }
    char *buf = calloc(1, req->content_len + 1);
    if (!buf) {
        return NULL;
    }
    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, buf + received, req->content_len - received);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        received += r;
    }
    buf[received] = '\0';
    return buf;
}

static esp_err_t handle_index(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    return send_gz_asset(req, "text/html; charset=utf-8",
                         index_html_gz_start, index_html_gz_end, false);
}

static esp_err_t handle_style(httpd_req_t *req)
{
    return send_gz_asset(req, "text/css; charset=utf-8",
                         style_css_gz_start, style_css_gz_end, false);
}

static esp_err_t handle_js(httpd_req_t *req)
{
    return send_gz_asset(req, "application/javascript; charset=utf-8",
                         app_js_gz_start, app_js_gz_end, false);
}

static esp_err_t handle_status(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    bl0942_metrics_t m = {0};
    bl0942_get_metrics(&m);
    wifi_portal_info_t wi = {0};
    wifi_portal_get_info(&wi);
    const esp_app_desc_t *app = esp_app_get_description();

    const char *wstate = "connecting";
    if (wi.state == WIFI_PORTAL_STATE_STA_CONNECTED) {
        wstate = "connected";
    } else if (wi.state == WIFI_PORTAL_STATE_AP_PORTAL_ACTIVE) {
        wstate = "ap";
    }

    char esc_ssid[72], esc_ap[72], esc_fault[96];
    json_escape(wi.sta_ssid, esc_ssid, sizeof(esc_ssid));
    json_escape(wi.ap_ssid, esc_ap, sizeof(esc_ap));
    json_escape(board_io_get_fault_reason(), esc_fault, sizeof(esc_fault));

    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"relay\":%s,\"voltage\":%.2f,\"current\":%.3f,\"power\":%.2f,"
             "\"freq\":%.2f,\"energy\":%.4f,\"temp\":%.1f,\"bl_valid\":%s,"
             "\"uptime\":%llu,\"wifi_state\":\"%s\",\"ap_active\":%s,"
             "\"sta_ssid\":\"%s\",\"sta_ip\":\"%s\",\"ap_ssid\":\"%s\",\"rssi\":%d,"
             "\"fw_ver\":\"%s\",\"build_time\":\"%s %s\",\"fault\":\"%s\","
             "\"hk_code\":\"%s\",\"hk_paired\":false,\"mqtt_ok\":%s,"
             "\"time_synced\":%s,\"time_ts\":%lld}",
             board_io_get_relay() ? "true" : "false",
             m.voltage_rms_v, m.current_rms_a, m.active_power_w,
             m.line_freq_hz, m.energy_total_kwh, m.temp_c, m.valid ? "true" : "false",
             (unsigned long long)(esp_timer_get_time() / 1000000ULL),
             wstate, wi.ap_active ? "true" : "false",
             esc_ssid, wi.sta_ip, esc_ap, wi.rssi,
             app ? app->version : "1.0.0",
             app ? app->date : __DATE__,
             app ? app->time : __TIME__,
             esc_fault, CONFIG_MIPLUG_HAP_SETUP_CODE,
             mqtt_bridge_is_connected() ? "true" : "false",
             scheduler_is_time_synced() ? "true" : "false",
             (long long)scheduler_get_unix_time());
    return send_json_str(req, buf);
}

static esp_err_t handle_relay(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    char query[64] = {0};
    char val[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "state", val, sizeof(val)) == ESP_OK) {
        if (strcmp(val, "1") == 0 || strcasecmp(val, "on") == 0 || strcasecmp(val, "true") == 0) {
            board_io_set_relay(true, RELAY_SOURCE_WEB);
        } else if (strcmp(val, "0") == 0 || strcasecmp(val, "off") == 0 || strcasecmp(val, "false") == 0) {
            board_io_set_relay(false, RELAY_SOURCE_WEB);
        } else if (strcasecmp(val, "toggle") == 0) {
            board_io_toggle_relay(RELAY_SOURCE_WEB);
        }
    } else {
        board_io_toggle_relay(RELAY_SOURCE_WEB);
    }

    char buf[32];
    snprintf(buf, sizeof(buf), "{\"relay\":%s}", board_io_get_relay() ? "true" : "false");
    return send_json_str(req, buf);
}

static esp_err_t handle_fault_clear(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    board_io_clear_fault(NULL);
    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_wifi_scan(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    wifi_scan_item_t items[20];
    int n = wifi_portal_scan(items, 20);

    char *buf = calloc(1, 2048);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    size_t pos = 0;
    buf[pos++] = '[';
    for (int i = 0; i < n && pos < 1900; i++) {
        char esc[72];
        json_escape(items[i].ssid, esc, sizeof(esc));
        pos += snprintf(buf + pos, 2048 - pos,
                        "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":%s}",
                        i > 0 ? "," : "", esc, items[i].rssi,
                        items[i].authmode != 0 ? "true" : "false");
    }
    buf[pos++] = ']';
    buf[pos] = '\0';

    esp_err_t ret = send_json_str(req, buf);
    free(buf);
    return ret;
}

static esp_err_t handle_wifi_connect(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    char *body = read_req_body(req, 512);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }

    char s_buf[33] = {0};
    char p_buf[65] = {0};
    bool ok = json_get_str(body, "ssid", s_buf, sizeof(s_buf)) && s_buf[0] != '\0';
    json_get_str(body, "password", p_buf, sizeof(p_buf));
    free(body);

    if (!ok) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing ssid");
        return ESP_FAIL;
    }

    esp_err_t ret = send_json_str(req, "{\"ok\":true}");
    wifi_portal_connect_sta(s_buf, p_buf);
    return ret;
}

static esp_err_t handle_wifi_reset(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    esp_err_t ret = send_json_str(req, "{\"ok\":true}");
    wifi_portal_reset_credentials();
    return ret;
}

static esp_err_t handle_settings_get(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    bl0942_config_t bl = {0};
    bl0942_get_config(&bl);
    mqtt_bridge_cfg_t mq = {0};
    mqtt_bridge_get_cfg(&mq);

    char esc_user[72], esc_mq_host[96], esc_mq_user[72], esc_mq_prefix[72];
    json_escape(s_auth_user, esc_user, sizeof(esc_user));
    json_escape(mq.host, esc_mq_host, sizeof(esc_mq_host));
    json_escape(mq.user, esc_mq_user, sizeof(esc_mq_user));
    json_escape(mq.prefix, esc_mq_prefix, sizeof(esc_mq_prefix));

    char buf[768];
    snprintf(buf, sizeof(buf),
             "{\"pwr_mode\":%d,\"led_muted\":%s,\"ovp_enable\":%s,\"max_power_w\":%.1f,"
             "\"otp_enable\":%s,\"max_temp_c\":%.1f,\"low_p_enable\":%s,\"low_p_w\":%.1f,\"low_p_delay_s\":%u,"
             "\"v_scale\":%.4f,\"i_scale\":%.4f,\"p_scale\":%.4f,\"auth_enable\":%s,\"auth_user\":\"%s\","
             "\"mqtt_enable\":%s,\"mqtt_host\":\"%s\",\"mqtt_port\":%u,"
             "\"mqtt_user\":\"%s\",\"mqtt_prefix\":\"%s\",\"mqtt_ok\":%s}",
             (int)board_io_get_power_on_mode(),
             board_io_get_led_muted() ? "true" : "false",
             bl.ovp_enable ? "true" : "false", bl.max_power_w,
             bl.otp_enable ? "true" : "false", bl.max_temp_c,
             bl.low_p_enable ? "true" : "false", bl.low_p_w, (unsigned)bl.low_p_delay_s,
             bl.v_scale, bl.i_scale, bl.p_scale,
             s_auth_enable ? "true" : "false", esc_user,
             mq.enabled ? "true" : "false", esc_mq_host, mq.port,
             esc_mq_user, esc_mq_prefix, mqtt_bridge_is_connected() ? "true" : "false");
    return send_json_str(req, buf);
}

static esp_err_t handle_settings_post(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    char *body = read_req_body(req, 1024);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }

    double dv = 0;
    bool bv = false;
    char sv[32] = {0};

    if (json_get_double(body, "pwr_mode", &dv)) board_io_set_power_on_mode((power_on_mode_t)(int)dv);
    if (json_get_bool(body, "led_muted", &bv)) board_io_set_led_muted(bv);

    bl0942_config_t bl = {0};
    bl0942_get_config(&bl);
    if (json_get_bool(body, "ovp_enable", &bv)) bl.ovp_enable = bv;
    if (json_get_double(body, "max_power_w", &dv)) bl.max_power_w = (float)dv;
    if (json_get_bool(body, "otp_enable", &bv)) bl.otp_enable = bv;
    if (json_get_double(body, "max_temp_c", &dv)) bl.max_temp_c = (float)dv;
    if (json_get_bool(body, "low_p_enable", &bv)) bl.low_p_enable = bv;
    if (json_get_double(body, "low_p_w", &dv) && dv >= 0.0 && dv <= 2500.0) bl.low_p_w = (float)dv;
    if (json_get_double(body, "low_p_delay_s", &dv) && dv >= 5.0 && dv <= 86400.0) bl.low_p_delay_s = (uint16_t)dv;
    if (json_get_double(body, "v_scale", &dv) && dv > 0.1 && dv < 10.0) bl.v_scale = (float)dv;
    if (json_get_double(body, "i_scale", &dv) && dv > 0.1 && dv < 10.0) bl.i_scale = (float)dv;
    if (json_get_double(body, "p_scale", &dv) && dv > 0.1 && dv < 10.0) bl.p_scale = (float)dv;
    bl0942_set_config(&bl);

    if (json_get_bool(body, "auth_enable", &bv)) s_auth_enable = bv;
    if (json_get_str(body, "auth_user", sv, sizeof(sv)) && sv[0]) {
        strncpy(s_auth_user, sv, sizeof(s_auth_user) - 1);
    }
    sv[0] = '\0';
    if (json_get_str(body, "auth_pass", sv, sizeof(sv)) && sv[0]) {
        strncpy(s_auth_pass, sv, sizeof(s_auth_pass) - 1);
    }
    save_auth_cfg();

    mqtt_bridge_cfg_t mq = {0};
    mqtt_bridge_get_cfg(&mq);
    if (json_get_bool(body, "mqtt_enable", &bv)) mq.enabled = bv;
    if (json_get_str(body, "mqtt_host", mq.host, sizeof(mq.host))) {}
    if (json_get_double(body, "mqtt_port", &dv) && dv > 0 && dv < 65536) mq.port = (uint16_t)dv;
    if (json_get_str(body, "mqtt_user", mq.user, sizeof(mq.user))) {}
    if (json_get_str(body, "mqtt_prefix", mq.prefix, sizeof(mq.prefix)) && mq.prefix[0]) {}
    sv[0] = '\0';
    if (json_get_str(body, "mqtt_pass", sv, sizeof(sv)) && sv[0]) {
        strncpy(mq.pass, sv, sizeof(mq.pass) - 1);
    }
    mqtt_bridge_set_cfg(&mq);

    free(body);

    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_history(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    char query[64] = {0};
    char range_str[8] = "1h";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "range", range_str, sizeof(range_str));
    }

    bl0942_hist_range_t range = BL0942_HIST_1H;
    int step_sec = 60;
    if (strcmp(range_str, "1d") == 0) {
        range = BL0942_HIST_1D;
        step_sec = 3600;
    } else if (strcmp(range_str, "7d") == 0) {
        range = BL0942_HIST_7D;
        step_sec = 21600;
    } else if (strcmp(range_str, "30d") == 0) {
        range = BL0942_HIST_30D;
        step_sec = 86400;
    } else {
        strcpy(range_str, "1h");
    }

    bl0942_hist_point_t pts[60];
    int n = bl0942_get_history(range, pts, 60);

    float total_wh = 0.0f;
    float peak_w = 0.0f;
    float sum_w = 0.0f;
    for (int i = 0; i < n; i++) {
        total_wh += pts[i].wh;
        sum_w += pts[i].avg_w;
        if (pts[i].avg_w > peak_w) {
            peak_w = pts[i].avg_w;
        }
    }
    float avg_w = (n > 0) ? (sum_w / (float)n) : 0.0f;

    char *buf = calloc(1, 2048);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    size_t pos = 0;
    pos += snprintf(buf + pos, 2048 - pos,
                    "{\"range\":\"%s\",\"step_sec\":%d,\"total_wh\":%.3f,\"peak_w\":%.1f,\"avg_w\":%.1f,\"power\":[",
                    range_str, step_sec, total_wh, peak_w, avg_w);
    for (int i = 0; i < n && pos < 1900; i++) {
        pos += snprintf(buf + pos, 2048 - pos, "%s%.1f", i > 0 ? "," : "", pts[i].avg_w);
    }
    pos += snprintf(buf + pos, 2048 - pos, "],\"energy\":[");
    for (int i = 0; i < n && pos < 2030; i++) {
        pos += snprintf(buf + pos, 2048 - pos, "%s%.2f", i > 0 ? "," : "", pts[i].wh);
    }
    pos += snprintf(buf + pos, 2048 - pos, "]}");

    esp_err_t ret = send_json_str(req, buf);
    free(buf);
    return ret;
}

static void factory_reset_timer_cb(void *arg)
{
    (void)arg;
    nvs_flash_erase();
    esp_restart();
}

static esp_err_t handle_factory_reset(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    ESP_LOGW(TAG, "Factory reset requested via Web UI -> erasing NVS & rebooting");
    board_io_set_relay(false, RELAY_SOURCE_PROTECTION);
    homekit_bridge_reset_pairing();

    esp_err_t ret = send_json_str(req, "{\"ok\":true}");
    esp_timer_handle_t rt = NULL;
    const esp_timer_create_args_t args = {.callback = factory_reset_timer_cb, .name = "fac_rst"};
    if (esp_timer_create(&args, &rt) == ESP_OK) {
        esp_timer_start_once(rt, 800 * 1000);
    }
    return ret;
}

static esp_err_t handle_schedule_get(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    sched_cfg_t sc = {0};
    scheduler_get_cfg(&sc);
    char tstr[32] = {0};
    scheduler_get_time_str(tstr, sizeof(tstr));

    char *buf = calloc(1, 2048);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }
    char esc_srv[72];
    json_escape(sc.ntp_server, esc_srv, sizeof(esc_srv));

    size_t pos = 0;
    pos += snprintf(buf + pos, 2048 - pos,
                    "{\"synced\":%s,\"time\":\"%s\",\"time_ts\":%lld,"
                    "\"auto_ntp\":%s,\"ntp_server\":\"%s\",\"unsynced_action\":%d,\"rules\":[",
                    scheduler_is_time_synced() ? "true" : "false",
                    tstr, (long long)scheduler_get_unix_time(),
                    sc.auto_ntp ? "true" : "false", esc_srv, (int)sc.unsynced_action);
    for (int i = 0; i < sc.rule_count && pos < 1900; i++) {
        char esc_name[56], esc_cron[72];
        json_escape(sc.rules[i].name, esc_name, sizeof(esc_name));
        json_escape(sc.rules[i].cron, esc_cron, sizeof(esc_cron));
        pos += snprintf(buf + pos, 2048 - pos,
                        "%s{\"enabled\":%s,\"action_on\":%s,\"cron\":\"%s\",\"name\":\"%s\"}",
                        i > 0 ? "," : "",
                        sc.rules[i].enabled ? "true" : "false",
                        sc.rules[i].action_on ? "true" : "false",
                        esc_cron, esc_name);
    }
    pos += snprintf(buf + pos, 2048 - pos, "]}");
    esp_err_t ret = send_json_str(req, buf);
    free(buf);
    return ret;
}

static esp_err_t handle_schedule_post(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    char *body = read_req_body(req, 2048);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }

    sched_cfg_t sc = {.auto_ntp = true, .ntp_server = "ntp.aliyun.com"};
    double dv = 0;
    bool bv = false;
    if (json_get_bool(body, "auto_ntp", &bv)) sc.auto_ntp = bv;
    json_get_str(body, "ntp_server", sc.ntp_server, sizeof(sc.ntp_server));
    if (json_get_double(body, "unsynced_action", &dv)) {
        int ua = (int)dv;
        if (ua >= UNSYNCED_ACT_SKIP && ua <= UNSYNCED_ACT_OFF) {
            sc.unsynced_action = (unsynced_action_t)ua;
        }
    }

    /* Parse JSON array "rules":[{...},...] */
    const char *p = json_find_val(body, "rules");
    if (p && *p == '[') {
        p++;
        while (*p && *p != ']' && sc.rule_count < SCHEDULER_MAX_RULES) {
            const char *obj_start = strchr(p, '{');
            if (!obj_start) break;
            const char *obj_end = strchr(obj_start, '}');
            if (!obj_end) break;
            size_t olen = (size_t)(obj_end - obj_start + 1);
            char o_buf[256];
            if (olen >= sizeof(o_buf)) olen = sizeof(o_buf) - 1;
            memcpy(o_buf, obj_start, olen);
            o_buf[olen] = '\0';

            sched_rule_t r = {.enabled = true, .action_on = true};
            json_get_bool(o_buf, "enabled", &r.enabled);
            json_get_bool(o_buf, "action_on", &r.action_on);
            json_get_str(o_buf, "cron", r.cron, sizeof(r.cron));
            json_get_str(o_buf, "name", r.name, sizeof(r.name));
            if (r.cron[0] != '\0') {
                if (!scheduler_validate_cron(r.cron)) {
                    free(body);
                    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid cron syntax");
                    return ESP_FAIL;
                }
                sc.rules[sc.rule_count++] = r;
            }
            p = obj_end + 1;
        }
    }
    free(body);

    if (scheduler_set_cfg(&sc) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to save schedule");
        return ESP_FAIL;
    }
    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_time_ntp(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    scheduler_sync_ntp_now();
    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_time_set(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    char *body = read_req_body(req, 128);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
        return ESP_FAIL;
    }
    double epoch = 0;
    bool ok = json_get_double(body, "epoch", &epoch);
    free(body);
    if (!ok || scheduler_set_unix_time((int64_t)epoch) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid epoch");
        return ESP_FAIL;
    }
    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_energy_reset(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    bl0942_reset_energy();
    return send_json_str(req, "{\"ok\":true}");
}

static esp_err_t handle_homekit_reset(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;
    homekit_bridge_reset_pairing();
    return send_json_str(req, "{\"ok\":true}");
}

static void reboot_timer_cb(void *arg)
{
    (void)arg;
    esp_restart();
}

static esp_err_t handle_ota(httpd_req_t *req)
{
    if (!check_auth(req)) return ESP_OK;

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }

    esp_ota_handle_t ota_handle = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_handle);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA begin failed");
        return ESP_FAIL;
    }

    board_io_set_led_state(SYS_LED_STATE_OTA_UPDATING);
    board_io_set_relay(false, RELAY_SOURCE_OTA_SUSPEND);
    bl0942_flush_energy();

    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_handle);
        board_io_set_led_state(SYS_LED_STATE_NORMAL);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OOM");
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    bool failed = false;
    while (remaining > 0) {
        int to_read = remaining > 4096 ? 4096 : remaining;
        int n = httpd_req_recv(req, buf, to_read);
        if (n <= 0) {
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            failed = true;
            break;
        }
        if (esp_ota_write(ota_handle, buf, n) != ESP_OK) {
            failed = true;
            break;
        }
        remaining -= n;
    }
    free(buf);

    if (failed || esp_ota_end(ota_handle) != ESP_OK || esp_ota_set_boot_partition(update_part) != ESP_OK) {
        esp_ota_abort(ota_handle);
        board_io_set_led_state(SYS_LED_STATE_NORMAL);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA write/verify failed");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, "OK");
    ESP_LOGI(TAG, "OTA update succeeded! Rebooting in 1s...");

    esp_timer_handle_t rt = NULL;
    const esp_timer_create_args_t args = {.callback = reboot_timer_cb, .name = "ota_rst"};
    if (esp_timer_create(&args, &rt) == ESP_OK) {
        esp_timer_start_once(rt, 1000 * 1000);
    }
    return ESP_OK;
}

static esp_err_t handle_captive_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    if (wifi_portal_get_state() == WIFI_PORTAL_STATE_AP_PORTAL_ACTIVE) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_send(req, "Redirecting to MiPlug3 setup...", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not found");
    return ESP_FAIL;
}

esp_err_t web_admin_start(void)
{
    if (s_server) {
        return ESP_OK;
    }
    load_auth_cfg();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 20;
    cfg.stack_size = 8192;
    cfg.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        return err;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",                  .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/style.css",         .method = HTTP_GET,  .handler = handle_style },
        { .uri = "/app.js",            .method = HTTP_GET,  .handler = handle_js },
        { .uri = "/api/status",        .method = HTTP_GET,  .handler = handle_status },
        { .uri = "/api/history",       .method = HTTP_GET,  .handler = handle_history },
        { .uri = "/api/relay",         .method = HTTP_POST, .handler = handle_relay },
        { .uri = "/api/fault/clear",   .method = HTTP_POST, .handler = handle_fault_clear },
        { .uri = "/api/wifi/scan",     .method = HTTP_GET,  .handler = handle_wifi_scan },
        { .uri = "/api/wifi/connect",  .method = HTTP_POST, .handler = handle_wifi_connect },
        { .uri = "/api/wifi/reset",    .method = HTTP_POST, .handler = handle_wifi_reset },
        { .uri = "/api/settings",      .method = HTTP_GET,  .handler = handle_settings_get },
        { .uri = "/api/settings",      .method = HTTP_POST, .handler = handle_settings_post },
        { .uri = "/api/schedule",      .method = HTTP_GET,  .handler = handle_schedule_get },
        { .uri = "/api/schedule",      .method = HTTP_POST, .handler = handle_schedule_post },
        { .uri = "/api/time/ntp",      .method = HTTP_POST, .handler = handle_time_ntp },
        { .uri = "/api/time/set",      .method = HTTP_POST, .handler = handle_time_set },
        { .uri = "/api/energy/reset",  .method = HTTP_POST, .handler = handle_energy_reset },
        { .uri = "/api/homekit/reset", .method = HTTP_POST, .handler = handle_homekit_reset },
        { .uri = "/api/factory_reset", .method = HTTP_POST, .handler = handle_factory_reset },
        { .uri = "/api/ota",           .method = HTTP_POST, .handler = handle_ota },
    };

    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_server, &uris[i]);
    }
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, handle_captive_redirect);

    ESP_LOGI(TAG, "web_admin started on port %d (gzipped web assets: %u+%u+%u bytes, auth=%s)",
             cfg.server_port,
             (unsigned)(index_html_gz_end - index_html_gz_start),
             (unsigned)(style_css_gz_end - style_css_gz_start),
             (unsigned)(app_js_gz_end - app_js_gz_start),
             s_auth_enable ? "ON" : "OFF");
    return ESP_OK;
}

esp_err_t web_admin_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    return ESP_OK;
}
