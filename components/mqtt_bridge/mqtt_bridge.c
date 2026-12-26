#include "mqtt_bridge.h"
#include "bl0942.h"
#include "board_io.h"
#include "wifi_portal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "mqtt_bridge";

#define NVS_NS_MQTT     "mqtt_cfg"
#define NVS_KEY_BLOB    "cfg_blob"

static SemaphoreHandle_t s_mutex = NULL;
static mqtt_bridge_cfg_t s_cfg = {
    .enabled = false,
    .host = "",
    .port = 1883,
    .user = "",
    .pass = "",
    .prefix = "miplug3",
};

static volatile bool s_connected = false;
static volatile bool s_reconnect_req = false;
static volatile bool s_publish_req = false;
static int s_sock = -1;
static char s_client_id[32] = "miplug3";

static void load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_MQTT, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_cfg);
        mqtt_bridge_cfg_t tmp;
        if (nvs_get_blob(h, NVS_KEY_BLOB, &tmp, &sz) == ESP_OK && sz == sizeof(tmp)) {
            s_cfg = tmp;
            if (s_cfg.port == 0) s_cfg.port = 1883;
            if (s_cfg.prefix[0] == '\0') strcpy(s_cfg.prefix, "miplug3");
        }
        nvs_close(h);
    }
}

static esp_err_t save_cfg(const mqtt_bridge_cfg_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_MQTT, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY_BLOB, cfg, sizeof(*cfg));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
}

/* ---- Minimal MQTT 3.1.1 Packet Helpers ---- */
static size_t enc_rem_len(uint8_t *buf, size_t len)
{
    size_t i = 0;
    do {
        uint8_t b = (uint8_t)(len % 128);
        len /= 128;
        if (len > 0) b |= 0x80;
        buf[i++] = b;
    } while (len > 0 && i < 4);
    return i;
}

static size_t enc_str(uint8_t *buf, const char *s)
{
    uint16_t l = (uint16_t)(s ? strlen(s) : 0);
    buf[0] = (uint8_t)(l >> 8);
    buf[1] = (uint8_t)(l & 0xFF);
    if (l > 0) {
        memcpy(buf + 2, s, l);
    }
    return 2 + l;
}

static bool sock_send_all(int sock, const uint8_t *data, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int n = send(sock, data + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool mqtt_send_packet(int sock, uint8_t hdr, const uint8_t *payload, size_t plen)
{
    uint8_t head[5];
    head[0] = hdr;
    size_t hlen = 1 + enc_rem_len(head + 1, plen);
    return sock_send_all(sock, head, hlen) && (plen == 0 || sock_send_all(sock, payload, plen));
}

static bool mqtt_publish(int sock, const char *topic, const char *msg, bool retain)
{
    uint8_t buf[384];
    size_t tlen = strlen(topic);
    size_t mlen = strlen(msg);
    if (2 + tlen + mlen > sizeof(buf)) {
        return false;
    }
    size_t pos = enc_str(buf, topic);
    memcpy(buf + pos, msg, mlen);
    pos += mlen;
    uint8_t hdr = (uint8_t)(0x30 | (retain ? 0x01 : 0x00)); /* PUBLISH QoS 0 */
    return mqtt_send_packet(sock, hdr, buf, pos);
}

static bool mqtt_subscribe(int sock, const char *topic, uint16_t pkt_id)
{
    uint8_t buf[128];
    size_t pos = 0;
    buf[pos++] = (uint8_t)(pkt_id >> 8);
    buf[pos++] = (uint8_t)(pkt_id & 0xFF);
    pos += enc_str(buf + pos, topic);
    buf[pos++] = 0x00; /* QoS 0 */
    return mqtt_send_packet(sock, 0x82, buf, pos); /* SUBSCRIBE */
}

static bool mqtt_connect_broker(int sock, const mqtt_bridge_cfg_t *cfg)
{
    uint8_t buf[320];
    size_t pos = 0;
    char lwt_topic[64];
    snprintf(lwt_topic, sizeof(lwt_topic), "%s/status", cfg->prefix);

    /* Variable header: Protocol Name "MQTT", Level 4 (3.1.1) */
    pos += enc_str(buf + pos, "MQTT");
    buf[pos++] = 0x04;

    uint8_t flags = 0x02 | 0x04 | 0x20; /* Clean Session + Will Flag + Will Retain */
    if (cfg->user[0] != '\0') {
        flags |= 0x80;
        if (cfg->pass[0] != '\0') {
            flags |= 0x40;
        }
    }
    buf[pos++] = flags;
    buf[pos++] = 0x00; buf[pos++] = 30; /* Keep Alive = 30s */

    /* Payload */
    pos += enc_str(buf + pos, s_client_id);
    pos += enc_str(buf + pos, lwt_topic);
    pos += enc_str(buf + pos, "offline");
    if (cfg->user[0] != '\0') {
        pos += enc_str(buf + pos, cfg->user);
        if (cfg->pass[0] != '\0') {
            pos += enc_str(buf + pos, cfg->pass);
        }
    }

    if (!mqtt_send_packet(sock, 0x10, buf, pos)) {
        return false;
    }

    /* Wait for CONNACK (4 bytes: 20 02 SP RC) */
    uint8_t ack[4] = {0};
    struct timeval tv = {.tv_sec = 4, .tv_usec = 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int n = recv(sock, ack, 4, 0);
    if (n == 4 && ack[0] == 0x20 && ack[1] == 0x02 && ack[3] == 0x00) {
        return true;
    }
    ESP_LOGW(TAG, "CONNACK failed (n=%d, rc=0x%02x)", n, ack[3]);
    return false;
}

static void publish_all_state(int sock, const char *prefix)
{
    char topic[64];
    char payload[280];
    bl0942_metrics_t m = {0};
    bl0942_get_metrics(&m);
    wifi_portal_info_t wi = {0};
    wifi_portal_get_info(&wi);

    bool on = board_io_get_relay();
    bool in_use = on && (m.active_power_w > 1.0f);

    snprintf(topic, sizeof(topic), "%s/state", prefix);
    mqtt_publish(sock, topic, on ? "ON" : "OFF", true);

    snprintf(topic, sizeof(topic), "%s/inuse", prefix);
    mqtt_publish(sock, topic, in_use ? "true" : "false", true);

    snprintf(topic, sizeof(topic), "%s/telemetry", prefix);
    snprintf(payload, sizeof(payload),
             "{\"relay\":\"%s\",\"inuse\":%s,\"voltage\":%.1f,\"current\":%.3f,"
             "\"power\":%.1f,\"freq\":%.2f,\"energy\":%.4f,\"temp\":%.1f,\"rssi\":%d,\"fault\":\"%s\"}",
             on ? "ON" : "OFF", in_use ? "true" : "false",
             m.voltage_rms_v, m.current_rms_a, m.active_power_w,
             m.line_freq_hz, m.energy_total_kwh, m.temp_c, wi.rssi,
             board_io_get_fault_reason());
    mqtt_publish(sock, topic, payload, false);
}

static void handle_incoming_publish(const uint8_t *pkt, size_t len, const char *set_topic)
{
    if (len < 4) return;
    uint16_t tlen = ((uint16_t)pkt[0] << 8) | pkt[1];
    if (2 + tlen > len) return;

    char topic[64];
    size_t ct = tlen < sizeof(topic) - 1 ? tlen : sizeof(topic) - 1;
    memcpy(topic, pkt + 2, ct);
    topic[ct] = '\0';

    size_t msg_off = 2 + tlen;
    if (msg_off >= len) return;
    char msg[32];
    size_t cm = (len - msg_off) < sizeof(msg) - 1 ? (len - msg_off) : sizeof(msg) - 1;
    memcpy(msg, pkt + msg_off, cm);
    msg[cm] = '\0';

    if (strcmp(topic, set_topic) == 0) {
        if (strcasecmp(msg, "ON") == 0 || strcmp(msg, "1") == 0 || strcasecmp(msg, "true") == 0) {
            board_io_set_relay(true, RELAY_SOURCE_WEB);
        } else if (strcasecmp(msg, "OFF") == 0 || strcmp(msg, "0") == 0 || strcasecmp(msg, "false") == 0) {
            board_io_set_relay(false, RELAY_SOURCE_WEB);
        } else if (strcasecmp(msg, "TOGGLE") == 0) {
            board_io_toggle_relay(RELAY_SOURCE_WEB);
        }
        s_publish_req = true;
    }
}

static int open_tcp(const char *host, uint16_t port)
{
    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", port);
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }
    int s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s >= 0) {
        struct timeval tv = {.tv_sec = 4, .tv_usec = 0};
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(s, res->ai_addr, res->ai_addrlen) != 0) {
            close(s);
            s = -1;
        }
    }
    freeaddrinfo(res);
    return s;
}

static void mqtt_task(void *arg)
{
    (void)arg;
    while (1) {
        mqtt_bridge_cfg_t cfg;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        cfg = s_cfg;
        xSemaphoreGive(s_mutex);

        s_connected = false;
        s_reconnect_req = false;

        if (!cfg.enabled || cfg.host[0] == '\0' ||
            wifi_portal_get_state() != WIFI_PORTAL_STATE_STA_CONNECTED) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        int sock = open_tcp(cfg.host, cfg.port);
        if (sock < 0) {
            ESP_LOGW(TAG, "TCP connect failed -> %s:%u", cfg.host, cfg.port);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        if (!mqtt_connect_broker(sock, &cfg)) {
            close(sock);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        s_sock = sock;
        s_connected = true;

        char status_topic[64], set_topic[64];
        snprintf(status_topic, sizeof(status_topic), "%s/status", cfg.prefix);
        snprintf(set_topic, sizeof(set_topic), "%s/set", cfg.prefix);

        mqtt_publish(sock, status_topic, "online", true);
        mqtt_subscribe(sock, set_topic, 1);
        publish_all_state(sock, cfg.prefix);

        ESP_LOGI(TAG, "Connected to MQTT %s:%u (prefix='%s')", cfg.host, cfg.port, cfg.prefix);

        int64_t last_pub_us = esp_timer_get_time();
        int64_t last_ping_us = last_pub_us;
        uint8_t rx[256];

        while (!s_reconnect_req && wifi_portal_get_state() == WIFI_PORTAL_STATE_STA_CONNECTED) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sock, &rfds);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
            int r = select(sock + 1, &rfds, NULL, NULL, &tv);
            if (r < 0) {
                break;
            }
            if (r > 0 && FD_ISSET(sock, &rfds)) {
                int n = recv(sock, rx, sizeof(rx), 0);
                if (n <= 0) {
                    break;
                }
                int off = 0;
                while (off < n) {
                    uint8_t type = rx[off] & 0xF0;
                    int pos = off + 1;
                    size_t rlen = 0, mult = 1;
                    while (pos < n) {
                        uint8_t b = rx[pos++];
                        rlen += (size_t)(b & 0x7F) * mult;
                        if ((b & 0x80) == 0) break;
                        mult *= 128;
                    }
                    if (pos + (int)rlen > n) break;
                    if (type == 0x30) { /* PUBLISH */
                        handle_incoming_publish(rx + pos, rlen, set_topic);
                    }
                    off = pos + (int)rlen;
                }
            }

            int64_t now = esp_timer_get_time();
            if (s_publish_req || (now - last_pub_us) >= 5LL * 1000000) {
                s_publish_req = false;
                last_pub_us = now;
                publish_all_state(sock, cfg.prefix);
            }
            if ((now - last_ping_us) >= 15LL * 1000000) {
                last_ping_us = now;
                if (!mqtt_send_packet(sock, 0xC0, NULL, 0)) { /* PINGREQ */
                    break;
                }
            }
        }

        close(sock);
        s_sock = -1;
        s_connected = false;
        ESP_LOGW(TAG, "MQTT disconnected, retrying...");
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

esp_err_t mqtt_bridge_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    load_cfg();

    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_client_id, sizeof(s_client_id), "miplug3-%02x%02x%02x", mac[3], mac[4], mac[5]);

    xTaskCreate(mqtt_task, "mqtt_task", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "mqtt_bridge ready (enabled=%d, broker=%s:%u, prefix=%s)",
             s_cfg.enabled, s_cfg.host, s_cfg.port, s_cfg.prefix);
    return ESP_OK;
}

void mqtt_bridge_get_cfg(mqtt_bridge_cfg_t *out_cfg)
{
    if (!out_cfg) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_cfg = s_cfg;
    xSemaphoreGive(s_mutex);
}

esp_err_t mqtt_bridge_set_cfg(const mqtt_bridge_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    if (s_cfg.port == 0) s_cfg.port = 1883;
    if (s_cfg.prefix[0] == '\0') strcpy(s_cfg.prefix, "miplug3");
    xSemaphoreGive(s_mutex);
    s_reconnect_req = true;
    return save_cfg(&s_cfg);
}

bool mqtt_bridge_is_connected(void)
{
    return s_connected;
}

void mqtt_bridge_publish_now(void)
{
    s_publish_req = true;
}
