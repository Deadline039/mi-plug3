#include "wifi_portal.h"
#include "board_io.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "nvs.h"

static const char *TAG = "wifi_portal";

#define NVS_NS_WIFI     "wifi_cfg"
#define NVS_KEY_SSID    "ssid"
#define NVS_KEY_PASS    "pass"

#ifndef CONFIG_MIPLUG_AP_SSID_PREFIX
#define CONFIG_MIPLUG_AP_SSID_PREFIX "MiPlug3"
#endif

static wifi_portal_state_t s_state = WIFI_PORTAL_STATE_INIT;
static bool s_ap_active = false;
static bool s_has_creds = false;
static bool s_dns_running = false;
static char s_saved_ssid[33] = {0};
static char s_saved_pass[65] = {0};
static char s_sta_ip[16] = {0};
static char s_ap_ssid[33] = {0};

static esp_netif_t *s_netif_sta = NULL;
static esp_netif_t *s_netif_ap = NULL;
static esp_timer_handle_t s_fallback_timer = NULL;
static esp_timer_handle_t s_retry_timer = NULL;
static int s_dns_sock = -1;
static SemaphoreHandle_t s_mutex = NULL;

static void load_credentials(void)
{
    nvs_handle_t h;
    s_saved_ssid[0] = '\0';
    s_saved_pass[0] = '\0';
    s_has_creds = false;

    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t s_len = sizeof(s_saved_ssid);
        size_t p_len = sizeof(s_saved_pass);
        if (nvs_get_str(h, NVS_KEY_SSID, s_saved_ssid, &s_len) == ESP_OK && s_saved_ssid[0] != '\0') {
            nvs_get_str(h, NVS_KEY_PASS, s_saved_pass, &p_len);
            s_has_creds = true;
        }
        nvs_close(h);
    }
}

static esp_err_t save_credentials(const char *ssid, const char *password)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(h, NVS_KEY_SSID, ssid ? ssid : "");
    if (err == ESP_OK) {
        err = nvs_set_str(h, NVS_KEY_PASS, password ? password : "");
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* Minimal UDP 53 DNS server that replies 192.168.4.1 to every A query (Captive Portal) */
static void dns_server_task(void *arg)
{
    (void)arg;
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_sock < 0) {
        ESP_LOGE(TAG, "Failed to create DNS socket");
        s_dns_running = false;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(s_dns_sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(s_dns_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind DNS port 53");
        close(s_dns_sock);
        s_dns_sock = -1;
        s_dns_running = false;
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive Portal DNS server started on UDP/53 -> 192.168.4.1");

    uint8_t rx[256];
    uint8_t tx[300];
    while (s_dns_running) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int n = recvfrom(s_dns_sock, rx, sizeof(rx), 0, (struct sockaddr *)&client, &clen);
        if (n < 12) {
            if (!s_dns_running) {
                break;
            }
            continue;
        }

        /* Skip header (12B) + question name + QTYPE (2B) + QCLASS (2B) */
        int pos = 12;
        while (pos < n && rx[pos] != 0) {
            if ((rx[pos] & 0xC0) == 0xC0) {
                pos += 2;
                goto qname_done;
            }
            pos += rx[pos] + 1;
        }
        pos++; /* null terminator */
qname_done:
        if (pos + 4 > n) {
            continue;
        }
        int qend = pos + 4;
        memcpy(tx, rx, qend);
        tx[2] = 0x81; /* QR=1, RD=1 */
        tx[3] = 0x80; /* RA=1, RCODE=0 */
        tx[4] = 0x00; tx[5] = 0x01; /* QDCOUNT=1 */
        tx[6] = 0x00; tx[7] = 0x01; /* ANCOUNT=1 */
        tx[8] = 0x00; tx[9] = 0x00;
        tx[10] = 0x00; tx[11] = 0x00;

        /* Answer: pointer to name (0xC00C), TYPE=A(1), CLASS=IN(1), TTL=60, RDLEN=4, IP=192.168.4.1 */
        const uint8_t ans[16] = {
            0xC0, 0x0C,
            0x00, 0x01,
            0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C,
            0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(tx + qend, ans, sizeof(ans));
        sendto(s_dns_sock, tx, qend + sizeof(ans), 0, (struct sockaddr *)&client, clen);
    }

    if (s_dns_sock >= 0) {
        close(s_dns_sock);
        s_dns_sock = -1;
    }
    vTaskDelete(NULL);
}

static void start_dns_server(void)
{
    if (!s_dns_running) {
        s_dns_running = true;
        xTaskCreate(dns_server_task, "dns_srv", 3072, NULL, 4, NULL);
    }
}

static void stop_dns_server(void)
{
    if (s_dns_running) {
        s_dns_running = false;
        if (s_dns_sock >= 0) {
            close(s_dns_sock);
            s_dns_sock = -1;
        }
    }
}

static void start_ap_portal(void)
{
    if (s_ap_active) {
        return;
    }
    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = strlen(s_ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    s_ap_active = true;
    s_state = WIFI_PORTAL_STATE_AP_PORTAL_ACTIVE;

    start_dns_server();
    if (board_io_get_led_state() != SYS_LED_STATE_FAULT &&
        board_io_get_led_state() != SYS_LED_STATE_OTA_UPDATING) {
        board_io_set_led_state(SYS_LED_STATE_AP_PORTAL);
    }
    ESP_LOGW(TAG, "SoftAP Captive Portal active: SSID='%s' (Open, 192.168.4.1)", s_ap_ssid);

    /* Background silent retry every 60s if saved credentials exist */
    if (s_has_creds && s_retry_timer) {
        esp_timer_stop(s_retry_timer);
        esp_timer_start_periodic(s_retry_timer, 60ULL * 1000 * 1000);
    }
}

static void stop_ap_portal(void)
{
    if (!s_ap_active) {
        return;
    }
    stop_dns_server();
    if (s_retry_timer) {
        esp_timer_stop(s_retry_timer);
    }
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_active = false;
    ESP_LOGI(TAG, "SoftAP Captive Portal stopped (STA connected)");
}

static void fallback_timer_cb(void *arg)
{
    (void)arg;
    if (s_state != WIFI_PORTAL_STATE_STA_CONNECTED) {
        ESP_LOGW(TAG, "STA connect timeout (30s) -> activating AP Captive Portal");
        start_ap_portal();
    }
}

static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s_has_creds && s_state != WIFI_PORTAL_STATE_STA_CONNECTED) {
        ESP_LOGI(TAG, "Background STA reconnect attempt to '%s'...", s_saved_ssid);
        esp_wifi_connect();
    }
}

static void apply_sta_config_and_connect(const char *ssid, const char *pass)
{
    wifi_config_t sta_cfg = {0};
    strncpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char *)sta_cfg.sta.password, pass ? pass : "", sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = (pass && pass[0] != '\0') ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    s_state = WIFI_PORTAL_STATE_STA_CONNECTING;
    if (board_io_get_led_state() != SYS_LED_STATE_FAULT &&
        board_io_get_led_state() != SYS_LED_STATE_OTA_UPDATING) {
        board_io_set_led_state(SYS_LED_STATE_WIFI_CONNECTING);
    }
    esp_wifi_disconnect();
    esp_wifi_connect();

    if (s_fallback_timer) {
        esp_timer_stop(s_fallback_timer);
        esp_timer_start_once(s_fallback_timer, 30ULL * 1000 * 1000);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_START) {
            if (s_has_creds) {
                s_state = WIFI_PORTAL_STATE_STA_CONNECTING;
                esp_wifi_connect();
                if (s_fallback_timer) {
                    esp_timer_stop(s_fallback_timer);
                    esp_timer_start_once(s_fallback_timer, 30ULL * 1000 * 1000);
                }
            } else {
                start_ap_portal();
            }
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            s_sta_ip[0] = '\0';
            if (s_has_creds && !s_ap_active) {
                s_state = WIFI_PORTAL_STATE_STA_CONNECTING;
                if (board_io_get_led_state() != SYS_LED_STATE_FAULT &&
                    board_io_get_led_state() != SYS_LED_STATE_OTA_UPDATING) {
                    board_io_set_led_state(SYS_LED_STATE_WIFI_CONNECTING);
                }
                esp_wifi_connect();
                if (s_fallback_timer && !esp_timer_is_active(s_fallback_timer)) {
                    esp_timer_start_once(s_fallback_timer, 30ULL * 1000 * 1000);
                }
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_state = WIFI_PORTAL_STATE_STA_CONNECTED;
        if (s_fallback_timer) {
            esp_timer_stop(s_fallback_timer);
        }
        stop_ap_portal();
        if (board_io_get_led_state() != SYS_LED_STATE_FAULT &&
            board_io_get_led_state() != SYS_LED_STATE_OTA_UPDATING) {
            board_io_set_led_state(SYS_LED_STATE_NORMAL);
        }
        ESP_LOGI(TAG, "STA connected! IP: %s (SSID: %s)", s_sta_ip, s_saved_ssid);
    }
}

esp_err_t wifi_portal_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    load_credentials();

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s-%02X%02X",
             CONFIG_MIPLUG_AP_SSID_PREFIX, mac[4], mac[5]);

    s_netif_sta = esp_netif_create_default_wifi_sta();
    s_netif_ap = esp_netif_create_default_wifi_ap();
    (void)s_netif_sta;
    (void)s_netif_ap;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    const esp_timer_create_args_t fb_args = {
        .callback = fallback_timer_cb,
        .name = "wifi_fb",
    };
    ESP_ERROR_CHECK(esp_timer_create(&fb_args, &s_fallback_timer));

    const esp_timer_create_args_t rt_args = {
        .callback = retry_timer_cb,
        .name = "wifi_rt",
    };
    ESP_ERROR_CHECK(esp_timer_create(&rt_args, &s_retry_timer));

    if (s_has_creds) {
        wifi_config_t sta_cfg = {0};
        strncpy((char *)sta_cfg.sta.ssid, s_saved_ssid, sizeof(sta_cfg.sta.ssid) - 1);
        strncpy((char *)sta_cfg.sta.password, s_saved_pass, sizeof(sta_cfg.sta.password) - 1);
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
        ESP_LOGI(TAG, "Starting STA connection to saved SSID: '%s'", s_saved_ssid);
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        ESP_LOGW(TAG, "No Wi-Fi credentials found -> starting AP Captive Portal '%s'", s_ap_ssid);
    }

    ESP_ERROR_CHECK(esp_wifi_start());
    return ESP_OK;
}

wifi_portal_state_t wifi_portal_get_state(void)
{
    return s_state;
}

void wifi_portal_get_info(wifi_portal_info_t *out_info)
{
    if (!out_info) {
        return;
    }
    memset(out_info, 0, sizeof(*out_info));
    out_info->state = s_state;
    out_info->ap_active = s_ap_active;
    strncpy(out_info->sta_ssid, s_saved_ssid, sizeof(out_info->sta_ssid) - 1);
    strncpy(out_info->sta_ip, s_sta_ip, sizeof(out_info->sta_ip) - 1);
    strncpy(out_info->ap_ssid, s_ap_ssid, sizeof(out_info->ap_ssid) - 1);
    if (s_state == WIFI_PORTAL_STATE_STA_CONNECTED) {
        wifi_ap_record_t ap_info;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            out_info->rssi = ap_info.rssi;
        }
    }
}

static int cmp_scan_rssi(const void *a, const void *b)
{
    return ((const wifi_scan_item_t *)b)->rssi - ((const wifi_scan_item_t *)a)->rssi;
}

int wifi_portal_scan(wifi_scan_item_t *out_items, int max_items)
{
    if (!out_items || max_items <= 0) {
        return 0;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    wifi_scan_config_t sc = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return 0;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        xSemaphoreGive(s_mutex);
        return 0;
    }
    if (ap_num > 32) {
        ap_num = 32;
    }
    wifi_ap_record_t *recs = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (!recs) {
        xSemaphoreGive(s_mutex);
        return 0;
    }
    esp_wifi_scan_get_ap_records(&ap_num, recs);

    int count = 0;
    for (int i = 0; i < ap_num; i++) {
        if (recs[i].ssid[0] == '\0') {
            continue;
        }
        bool dup = false;
        for (int j = 0; j < count; j++) {
            if (strcmp(out_items[j].ssid, (char *)recs[i].ssid) == 0) {
                if (recs[i].rssi > out_items[j].rssi) {
                    out_items[j].rssi = recs[i].rssi;
                }
                dup = true;
                break;
            }
        }
        if (!dup && count < max_items) {
            strncpy(out_items[count].ssid, (char *)recs[i].ssid, 32);
            out_items[count].ssid[32] = '\0';
            out_items[count].rssi = recs[i].rssi;
            out_items[count].authmode = recs[i].authmode;
            count++;
        }
    }
    free(recs);
    qsort(out_items, count, sizeof(wifi_scan_item_t), cmp_scan_rssi);

    xSemaphoreGive(s_mutex);
    return count;
}

esp_err_t wifi_portal_connect_sta(const char *ssid, const char *password)
{
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    strncpy(s_saved_ssid, ssid, sizeof(s_saved_ssid) - 1);
    s_saved_ssid[sizeof(s_saved_ssid) - 1] = '\0';
    strncpy(s_saved_pass, password ? password : "", sizeof(s_saved_pass) - 1);
    s_saved_pass[sizeof(s_saved_pass) - 1] = '\0';
    s_has_creds = true;

    save_credentials(s_saved_ssid, s_saved_pass);
    ESP_LOGI(TAG, "Saved new Wi-Fi credentials for '%s', connecting...", s_saved_ssid);
    apply_sta_config_and_connect(s_saved_ssid, s_saved_pass);
    return ESP_OK;
}

esp_err_t wifi_portal_reset_credentials(void)
{
    s_saved_ssid[0] = '\0';
    s_saved_pass[0] = '\0';
    s_sta_ip[0] = '\0';
    s_has_creds = false;
    save_credentials("", "");
    esp_wifi_disconnect();
    if (s_fallback_timer) {
        esp_timer_stop(s_fallback_timer);
    }
    start_ap_portal();
    ESP_LOGW(TAG, "Wi-Fi credentials cleared, AP Captive Portal active");
    return ESP_OK;
}
