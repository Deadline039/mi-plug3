#include "scheduler.h"
#include "board_io.h"
#include "wifi_portal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include "esp_log.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "scheduler";

#define NVS_NS_SCHED  "sched_cfg"
#define NVS_KEY_BLOB  "cfg_blob"

static SemaphoreHandle_t s_mutex = NULL;
static sched_cfg_t s_cfg = {
    .unsynced_action = UNSYNCED_ACT_SKIP,
    .auto_ntp = true,
    .ntp_server = "ntp.aliyun.com",
    .rule_count = 0,
};
static volatile bool s_time_synced = false;
static bool s_unsynced_applied = false;
/* Must be static/global: lwIP sntp_setservername() stores the pointer, NOT a copy! */
static char s_ntp_srv[48] = "ntp.aliyun.com";
static bool s_sntp_started_on_wifi = false;

static void apply_sntp_config(bool start_now);

static void load_cfg(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SCHED, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_cfg);
        sched_cfg_t tmp;
        if (nvs_get_blob(h, NVS_KEY_BLOB, &tmp, &sz) == ESP_OK && sz == sizeof(tmp)) {
            if (tmp.rule_count <= SCHEDULER_MAX_RULES && tmp.unsynced_action <= UNSYNCED_ACT_OFF) {
                s_cfg = tmp;
            }
        }
        nvs_close(h);
    }
}

static esp_err_t save_cfg(const sched_cfg_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_SCHED, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY_BLOB, cfg, sizeof(*cfg));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
}

/* Match a single cron field token (supports *, star/n, a, a-b, a-b/n) */
static bool match_token(const char *tok, int val, int min_v, int max_v, bool is_dow)
{
    if (is_dow && val == 0) {
        /* accept both 0 and 7 for Sunday */
    }
    int step = 1;
    char buf[24];
    strncpy(buf, tok, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *slash = strchr(buf, '/');
    if (slash) {
        *slash = '\0';
        step = atoi(slash + 1);
        if (step <= 0) return false;
    }

    int lo = min_v, hi = max_v;
    if (strcmp(buf, "*") == 0) {
        lo = min_v;
        hi = max_v;
    } else {
        char *dash = strchr(buf, '-');
        if (dash) {
            *dash = '\0';
            lo = atoi(buf);
            hi = atoi(dash + 1);
        } else {
            lo = atoi(buf);
            hi = slash ? max_v : lo;
        }
    }

    if (is_dow && val == 0) {
        if ((lo <= 7 && hi >= 7 && ((7 - lo) % step == 0))) {
            return true;
        }
    }
    if (val < lo || val > hi) {
        return false;
    }
    return ((val - lo) % step) == 0;
}

static bool match_field(const char *field, int val, int min_v, int max_v, bool is_dow)
{
    char buf[32];
    strncpy(buf, field, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *saveptr = NULL;
    char *tok = strtok_r(buf, ",", &saveptr);
    while (tok) {
        if (match_token(tok, val, min_v, max_v, is_dow)) {
            return true;
        }
        tok = strtok_r(NULL, ",", &saveptr);
    }
    return false;
}

bool scheduler_validate_cron(const char *cron)
{
    if (!cron || cron[0] == '\0') return false;
    char buf[40];
    strncpy(buf, cron, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    int count = 0;
    char *saveptr = NULL;
    char *f = strtok_r(buf, " \t", &saveptr);
    while (f) {
        count++;
        for (const char *p = f; *p; p++) {
            if (!isdigit((unsigned char)*p) && *p != '*' && *p != '/' && *p != '-' && *p != ',') {
                return false;
            }
        }
        f = strtok_r(NULL, " \t", &saveptr);
    }
    return count == 5;
}

static bool match_cron(const char *cron, const struct tm *tm_now)
{
    char buf[40];
    strncpy(buf, cron, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *fields[5] = {0};
    char *saveptr = NULL;
    int idx = 0;
    char *f = strtok_r(buf, " \t", &saveptr);
    while (f && idx < 5) {
        fields[idx++] = f;
        f = strtok_r(NULL, " \t", &saveptr);
    }
    if (idx != 5) return false;

    return match_field(fields[0], tm_now->tm_min, 0, 59, false) &&
           match_field(fields[1], tm_now->tm_hour, 0, 23, false) &&
           match_field(fields[2], tm_now->tm_mday, 1, 31, false) &&
           match_field(fields[3], tm_now->tm_mon + 1, 1, 12, false) &&
           match_field(fields[4], tm_now->tm_wday, 0, 7, true);
}

static void time_sync_cb(struct timeval *tv)
{
    (void)tv;
    s_time_synced = true;
    char buf[32];
    scheduler_get_time_str(buf, sizeof(buf));
    ESP_LOGI(TAG, "NTP time synchronized: %s", buf);
}

static void sched_task(void *arg)
{
    (void)arg;
    int last_min_key = -1;

    /* Give system a short window at boot before applying unsynced fallback action */
    vTaskDelay(pdMS_TO_TICKS(8000));

    while (1) {
        time_t now = 0;
        time(&now);
        struct tm tm_now = {0};
        localtime_r(&now, &tm_now);

        bool synced = s_time_synced || (tm_now.tm_year + 1900 >= 2024);
        s_time_synced = synced;

        bool wifi_ok = (wifi_portal_get_state() == WIFI_PORTAL_STATE_STA_CONNECTED);
        if (wifi_ok && !s_sntp_started_on_wifi) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            bool auto_en = s_cfg.auto_ntp;
            xSemaphoreGive(s_mutex);
            if (auto_en) {
                apply_sntp_config(true);
            }
        } else if (!wifi_ok) {
            s_sntp_started_on_wifi = false;
        }

        if (!synced) {
            if (!s_unsynced_applied) {
                s_unsynced_applied = true;
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                unsynced_action_t act = s_cfg.unsynced_action;
                xSemaphoreGive(s_mutex);
                if (act == UNSYNCED_ACT_ON) {
                    ESP_LOGW(TAG, "Time not synced -> applying unsynced policy: ON");
                    board_io_set_relay(true, RELAY_SOURCE_WEB);
                } else if (act == UNSYNCED_ACT_OFF) {
                    ESP_LOGW(TAG, "Time not synced -> applying unsynced policy: OFF");
                    board_io_set_relay(false, RELAY_SOURCE_WEB);
                }
            }
        } else {
            int min_key = tm_now.tm_yday * 1440 + tm_now.tm_hour * 60 + tm_now.tm_min;
            if (min_key != last_min_key) {
                last_min_key = min_key;
                sched_cfg_t snap;
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                snap = s_cfg;
                xSemaphoreGive(s_mutex);

                for (int i = 0; i < snap.rule_count; i++) {
                    if (snap.rules[i].enabled && match_cron(snap.rules[i].cron, &tm_now)) {
                        ESP_LOGI(TAG, "Cron rule #%d '%s' (%s) triggered -> %s",
                                 i, snap.rules[i].name, snap.rules[i].cron,
                                 snap.rules[i].action_on ? "ON" : "OFF");
                        board_io_set_relay(snap.rules[i].action_on, RELAY_SOURCE_WEB);
                    }
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void apply_sntp_config(bool start_now)
{
    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool auto_en = s_cfg.auto_ntp;
    strncpy(s_ntp_srv, s_cfg.ntp_server[0] ? s_cfg.ntp_server : "ntp.aliyun.com", sizeof(s_ntp_srv) - 1);
    s_ntp_srv[sizeof(s_ntp_srv) - 1] = '\0';
    xSemaphoreGive(s_mutex);

    if (auto_en || start_now) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, s_ntp_srv);
#if CONFIG_LWIP_SNTP_MAX_SERVERS > 1
        esp_sntp_setservername(1, "cn.pool.ntp.org");
#endif
#if CONFIG_LWIP_SNTP_MAX_SERVERS > 2
        esp_sntp_setservername(2, "pool.ntp.org");
#endif
        sntp_set_time_sync_notification_cb(time_sync_cb);
        esp_sntp_init();
        s_sntp_started_on_wifi = (wifi_portal_get_state() == WIFI_PORTAL_STATE_STA_CONNECTED);
        ESP_LOGI(TAG, "SNTP started (server=%s, wifi_ok=%d)", s_ntp_srv, s_sntp_started_on_wifi);
    }
}

esp_err_t scheduler_init(void)
{
    s_mutex = xSemaphoreCreateMutex();
    load_cfg();
    if (s_cfg.ntp_server[0] == '\0') {
        strcpy(s_cfg.ntp_server, "ntp.aliyun.com");
    }

    /* Set timezone to China Standard Time (UTC+8) */
    setenv("TZ", "CST-8", 1);
    tzset();

    apply_sntp_config(false);

    xTaskCreate(sched_task, "sched_task", 3072, NULL, 4, NULL);
    ESP_LOGI(TAG, "scheduler ready (rules=%u, auto_ntp=%d, unsynced_act=%d, TZ=CST-8)",
             s_cfg.rule_count, s_cfg.auto_ntp, (int)s_cfg.unsynced_action);
    return ESP_OK;
}

esp_err_t scheduler_sync_ntp_now(void)
{
    apply_sntp_config(true);
    return ESP_OK;
}

esp_err_t scheduler_set_unix_time(int64_t epoch_sec)
{
    if (epoch_sec < 1704067200LL) { /* 2024-01-01 */
        return ESP_ERR_INVALID_ARG;
    }
    struct timeval tv = {.tv_sec = (time_t)epoch_sec, .tv_usec = 0};
    settimeofday(&tv, NULL);
    s_time_synced = true;
    char buf[32];
    scheduler_get_time_str(buf, sizeof(buf));
    ESP_LOGI(TAG, "System time manually set to: %s", buf);
    return ESP_OK;
}

int64_t scheduler_get_unix_time(void)
{
    time_t now = 0;
    time(&now);
    return (int64_t)now;
}

void scheduler_get_cfg(sched_cfg_t *out_cfg)
{
    if (!out_cfg) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_cfg = s_cfg;
    xSemaphoreGive(s_mutex);
}

esp_err_t scheduler_set_cfg(const sched_cfg_t *cfg)
{
    if (!cfg || cfg->rule_count > SCHEDULER_MAX_RULES) {
        return ESP_ERR_INVALID_ARG;
    }
    for (int i = 0; i < cfg->rule_count; i++) {
        if (!scheduler_validate_cron(cfg->rules[i].cron)) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    if (s_cfg.ntp_server[0] == '\0') {
        strcpy(s_cfg.ntp_server, "ntp.aliyun.com");
    }
    xSemaphoreGive(s_mutex);
    s_unsynced_applied = false;
    apply_sntp_config(false);
    return save_cfg(&s_cfg);
}

bool scheduler_is_time_synced(void)
{
    return s_time_synced;
}

void scheduler_get_time_str(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    if (!s_time_synced) {
        snprintf(out_buf, buf_sz, "未对时");
        return;
    }
    time_t now = 0;
    time(&now);
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    snprintf(out_buf, buf_sz, "%04d-%02d-%02d %02d:%02d:%02d",
             tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
}
