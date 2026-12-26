#include "bl0942.h"
#include "board_io.h"

#include <math.h>
#include <string.h>
#include "driver/uart.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "bl0942";

#ifndef CONFIG_MIPLUG_BL0942_UART_NUM
#define CONFIG_MIPLUG_BL0942_UART_NUM 1
#endif
#ifndef CONFIG_MIPLUG_BL0942_TX_GPIO
#define CONFIG_MIPLUG_BL0942_TX_GPIO 7
#endif
#ifndef CONFIG_MIPLUG_BL0942_RX_GPIO
#define CONFIG_MIPLUG_BL0942_RX_GPIO 6
#endif
#ifndef CONFIG_MIPLUG_BL0942_BAUD_RATE
#define CONFIG_MIPLUG_BL0942_BAUD_RATE 9600
#endif

/* Exact factory IEEE-754 double scaling factors extracted from cuco.plug.v3 firmware */
#define BL0942_V_COEFF   0.000031393f     /* V = V_RMS_REG * 3.1393e-5 */
#define BL0942_I_DIV     251213.46f       /* I = I_RMS_REG / 251213.46 (1mR shunt) */
#define BL0942_P_COEFF   0.00079985f      /* P = WATT_REG  * 7.9985e-4 */
#define BL0942_CF_WH     0.0931896        /* 1 CF pulse = 0.0931896 Wh */

#define NVS_NS_BL        "bl0942_cfg"
#define NVS_KEY_ENERGY   "energy_wh"
#define NVS_KEY_CFG      "cfg_blob"
#define NVS_KEY_HIST     "hist_blob"

#define HIST_1H_LEN      60  /* 60 x 1 min */
#define HIST_1D_LEN      24  /* 24 x 1 hour */
#define HIST_7D_LEN      28  /* 28 x 6 hours */
#define HIST_30D_LEN     30  /* 30 x 1 day */

typedef struct {
    bl0942_hist_point_t h1[HIST_1H_LEN];
    bl0942_hist_point_t d1[HIST_1D_LEN];
    bl0942_hist_point_t d7[HIST_7D_LEN];
    bl0942_hist_point_t d30[HIST_30D_LEN];
    uint16_t h1_head;
    uint16_t h1_cnt;
    uint16_t d1_head;
    uint16_t d1_cnt;
    uint16_t d7_head;
    uint16_t d7_cnt;
    uint16_t d30_head;
    uint16_t d30_cnt;
} bl0942_hist_store_t;

typedef struct {
    double sum_w;
    double sum_wh;
    uint32_t samples;
} bucket_acc_t;

static SemaphoreHandle_t s_mutex = NULL;
static bl0942_metrics_t s_metrics = {0};
static bl0942_config_t s_cfg = {
    .v_scale = 1.0f,
    .i_scale = 1.0f,
    .p_scale = 1.0f,
    .ovp_enable = true,
    .max_power_w = 2500.0f,
    .otp_enable = true,
    .max_temp_c = 75.0f,
    .low_p_enable = false,
    .low_p_w = 2.0f,
    .low_p_delay_s = 60,
};
static bl0942_hist_store_t s_hist = {0};
static bucket_acc_t s_acc_1m = {0};
static bucket_acc_t s_acc_1h = {0};
static bucket_acc_t s_acc_6h = {0};
static bucket_acc_t s_acc_1d = {0};
static int64_t s_last_1m_us = 0;
static uint32_t s_min_counter = 0;

static bl0942_fault_cb_t s_fault_cb = NULL;
static bl0942_auto_off_cb_t s_auto_off_cb = NULL;
static adc_oneshot_unit_handle_t s_adc_handle = NULL;

static uint32_t s_last_cf_cnt = 0;
static bool s_cf_inited = false;
static double s_last_saved_kwh = 0.0;
static int64_t s_last_save_us = 0;

static uint32_t read_u24_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static int32_t read_s24_le(const uint8_t *p)
{
    uint32_t u = read_u24_le(p);
    if (u & 0x800000U) {
        u |= 0xFF000000U;
    }
    return (int32_t)u;
}

static void push_hist_point(bl0942_hist_point_t *arr, uint16_t len, uint16_t *head, uint16_t *cnt,
                            const bucket_acc_t *acc)
{
    bl0942_hist_point_t pt = {
        .avg_w = (acc->samples > 0) ? (float)(acc->sum_w / (double)acc->samples) : 0.0f,
        .wh = (float)acc->sum_wh,
    };
    arr[*head] = pt;
    *head = (uint16_t)((*head + 1) % len);
    if (*cnt < len) {
        (*cnt)++;
    }
}

static void load_nvs_state(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_BL, NVS_READONLY, &h) == ESP_OK) {
        uint64_t wh_u64 = 0;
        if (nvs_get_u64(h, NVS_KEY_ENERGY, &wh_u64) == ESP_OK) {
            double wh = 0.0;
            memcpy(&wh, &wh_u64, sizeof(wh));
            if (isfinite(wh) && wh >= 0.0) {
                s_metrics.energy_total_kwh = wh / 1000.0;
                s_last_saved_kwh = s_metrics.energy_total_kwh;
            }
        }
        size_t sz = sizeof(s_cfg);
        bl0942_config_t tmp = s_cfg;
        if (nvs_get_blob(h, NVS_KEY_CFG, &tmp, &sz) == ESP_OK && sz >= 24) {
            if (tmp.v_scale > 0.1f && tmp.v_scale < 10.0f &&
                tmp.i_scale > 0.1f && tmp.i_scale < 10.0f &&
                tmp.p_scale > 0.1f && tmp.p_scale < 10.0f) {
                s_cfg = tmp;
                if (s_cfg.low_p_delay_s == 0) s_cfg.low_p_delay_s = 60;
            }
        }
        size_t hsz = sizeof(s_hist);
        if (nvs_get_blob(h, NVS_KEY_HIST, &s_hist, &hsz) != ESP_OK ||
            hsz != sizeof(s_hist) ||
            s_hist.h1_head >= HIST_1H_LEN || s_hist.d1_head >= HIST_1D_LEN ||
            s_hist.d7_head >= HIST_7D_LEN || s_hist.d30_head >= HIST_30D_LEN) {
            memset(&s_hist, 0, sizeof(s_hist));
        }
        nvs_close(h);
    }
}

static void save_history_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_BL, NVS_READWRITE, &h) == ESP_OK) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        bl0942_hist_store_t snap = s_hist;
        xSemaphoreGive(s_mutex);
        nvs_set_blob(h, NVS_KEY_HIST, &snap, sizeof(snap));
        nvs_commit(h);
        nvs_close(h);
    }
}

void bl0942_flush_energy(void)
{
    double kwh = 0.0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    kwh = s_metrics.energy_total_kwh;
    bl0942_hist_store_t snap = s_hist;
    xSemaphoreGive(s_mutex);

    double wh = kwh * 1000.0;
    uint64_t wh_u64 = 0;
    memcpy(&wh_u64, &wh, sizeof(wh));

    nvs_handle_t h;
    if (nvs_open(NVS_NS_BL, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u64(h, NVS_KEY_ENERGY, wh_u64);
        nvs_set_blob(h, NVS_KEY_HIST, &snap, sizeof(snap));
        nvs_commit(h);
        nvs_close(h);
        s_last_saved_kwh = kwh;
        s_last_save_us = esp_timer_get_time();
    }
}

static float read_ntc_temp_c(void)
{
    if (!s_adc_handle) {
        return 0.0f;
    }
    int sum = 0;
    for (int i = 0; i < 8; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_4, &raw) == ESP_OK) {
            sum += raw;
        }
    }
    float avg_mv = ((float)sum / 8.0f) * 3300.0f / 4095.0f;
    float temp = 25.0f + (689.0f - avg_mv) / 20.0f;
    if (temp < -40.0f) temp = -40.0f;
    if (temp > 150.0f) temp = 150.0f;
    return temp;
}

static void bl0942_hw_init(void)
{
    const uint8_t unlock_cmd[6] = {0xA8, 0x1D, 0x55, 0x00, 0x00, 0xE5};
    const uint8_t creep_cmd[6]  = {0xA8, 0x14, 0x99, 0x00, 0x00, 0xAA};
    uart_write_bytes(CONFIG_MIPLUG_BL0942_UART_NUM, unlock_cmd, sizeof(unlock_cmd));
    vTaskDelay(pdMS_TO_TICKS(15));
    uart_write_bytes(CONFIG_MIPLUG_BL0942_UART_NUM, creep_cmd, sizeof(creep_cmd));
    vTaskDelay(pdMS_TO_TICKS(15));
}

static void record_history_sample(float p_w, double delta_wh, int64_t now_us)
{
    bool save_hist = false;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_acc_1m.sum_w += p_w;
    s_acc_1m.sum_wh += delta_wh;
    s_acc_1m.samples++;

    s_acc_1h.sum_w += p_w;
    s_acc_1h.sum_wh += delta_wh;
    s_acc_1h.samples++;

    s_acc_6h.sum_w += p_w;
    s_acc_6h.sum_wh += delta_wh;
    s_acc_6h.samples++;

    s_acc_1d.sum_w += p_w;
    s_acc_1d.sum_wh += delta_wh;
    s_acc_1d.samples++;

    if ((now_us - s_last_1m_us) >= 60LL * 1000000) {
        s_last_1m_us += 60LL * 1000000;
        if ((now_us - s_last_1m_us) >= 60LL * 1000000) {
            s_last_1m_us = now_us;
        }
        push_hist_point(s_hist.h1, HIST_1H_LEN, &s_hist.h1_head, &s_hist.h1_cnt, &s_acc_1m);
        memset(&s_acc_1m, 0, sizeof(s_acc_1m));
        s_min_counter++;

        if ((s_min_counter % 60) == 0) {
            push_hist_point(s_hist.d1, HIST_1D_LEN, &s_hist.d1_head, &s_hist.d1_cnt, &s_acc_1h);
            memset(&s_acc_1h, 0, sizeof(s_acc_1h));
            save_hist = true;
        }
        if ((s_min_counter % 360) == 0) {
            push_hist_point(s_hist.d7, HIST_7D_LEN, &s_hist.d7_head, &s_hist.d7_cnt, &s_acc_6h);
            memset(&s_acc_6h, 0, sizeof(s_acc_6h));
            save_hist = true;
        }
        if ((s_min_counter % 1440) == 0) {
            push_hist_point(s_hist.d30, HIST_30D_LEN, &s_hist.d30_head, &s_hist.d30_cnt, &s_acc_1d);
            memset(&s_acc_1d, 0, sizeof(s_acc_1d));
            save_hist = true;
        }
    }
    xSemaphoreGive(s_mutex);

    if (save_hist) {
        save_history_nvs();
    }
}

static void bl0942_task(void *arg)
{
    (void)arg;
    const uint8_t req[2] = {0x58, 0xAA};
    uint8_t rx[32];
    int ovp_streak = 0;
    int otp_streak = 0;
    int64_t low_p_start_us = 0;

    bl0942_hw_init();
    s_last_save_us = esp_timer_get_time();
    s_last_1m_us = s_last_save_us;

    while (1) {
        uart_flush_input(CONFIG_MIPLUG_BL0942_UART_NUM);
        uart_write_bytes(CONFIG_MIPLUG_BL0942_UART_NUM, req, sizeof(req));
        int len = uart_read_bytes(CONFIG_MIPLUG_BL0942_UART_NUM, rx, 23, pdMS_TO_TICKS(200));

        float temp_c = read_ntc_temp_c();
        int64_t now_us = esp_timer_get_time();

        if (len == 23 && rx[0] == 0x55) {
            uint32_t sum = 0x58;
            for (int i = 0; i < 22; i++) {
                sum += rx[i];
            }
            uint8_t cs = (uint8_t)(~(sum & 0xFF));
            if (cs == rx[22]) {
                uint32_t i_raw = read_u24_le(&rx[1]);
                uint32_t v_raw = read_u24_le(&rx[4]);
                int32_t p_raw  = read_s24_le(&rx[10]);
                uint32_t cf    = read_u24_le(&rx[13]);
                uint32_t f_raw = read_u24_le(&rx[16]);

                float v = (float)v_raw * BL0942_V_COEFF * s_cfg.v_scale;
                float i_a = ((float)i_raw / BL0942_I_DIV) * s_cfg.i_scale;
                float p_w = fabsf((float)p_raw * BL0942_P_COEFF * s_cfg.p_scale);
                float freq = (f_raw > 0) ? (1000000.0f / (float)f_raw) : 0.0f;

                if (v < 30.0f) {
                    v = 0.0f;
                    i_a = 0.0f;
                    p_w = 0.0f;
                } else if (p_w < 0.3f) {
                    p_w = 0.0f;
                    if (i_a < 0.01f) {
                        i_a = 0.0f;
                    }
                }

                double delta_wh = 0.0;
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                s_metrics.voltage_rms_v = v;
                s_metrics.current_rms_a = i_a;
                s_metrics.active_power_w = p_w;
                s_metrics.line_freq_hz = freq;
                s_metrics.temp_c = temp_c;
                s_metrics.valid = true;

                if (!s_cf_inited) {
                    s_last_cf_cnt = cf;
                    s_cf_inited = true;
                } else {
                    uint32_t delta = (cf - s_last_cf_cnt) & 0xFFFFFFU;
                    s_last_cf_cnt = cf;
                    if (delta > 0 && delta < 50000) {
                        delta_wh = (double)delta * BL0942_CF_WH * s_cfg.p_scale;
                        s_metrics.energy_total_kwh += delta_wh / 1000.0;
                    }
                }
                double cur_kwh = s_metrics.energy_total_kwh;
                bool ovp_en = s_cfg.ovp_enable;
                float max_p = s_cfg.max_power_w;
                bool otp_en = s_cfg.otp_enable;
                float max_t = s_cfg.max_temp_c;
                bool low_p_en = s_cfg.low_p_enable;
                float low_p_w = s_cfg.low_p_w;
                uint16_t low_p_delay = s_cfg.low_p_delay_s;
                xSemaphoreGive(s_mutex);

                record_history_sample(p_w, delta_wh, now_us);

                if ((cur_kwh - s_last_saved_kwh >= 0.01) ||
                    (cur_kwh > s_last_saved_kwh && (now_us - s_last_save_us) > 30LL * 60 * 1000000)) {
                    bl0942_flush_energy();
                }

                if (low_p_en && board_io_get_relay() && p_w < low_p_w) {
                    if (low_p_start_us == 0) {
                        low_p_start_us = now_us;
                    } else if ((now_us - low_p_start_us) >= (int64_t)low_p_delay * 1000000LL) {
                        low_p_start_us = 0;
                        ESP_LOGI(TAG, "Low power (%.1fW < %.1fW for %us) -> auto cutoff",
                                 p_w, low_p_w, low_p_delay);
                        if (s_auto_off_cb) {
                            s_auto_off_cb();
                        }
                    }
                } else {
                    low_p_start_us = 0;
                }

                if (ovp_en && p_w > max_p) {
                    ovp_streak++;
                    if (ovp_streak >= 3 && s_fault_cb) {
                        ovp_streak = 0;
                        s_fault_cb("over_power");
                    }
                } else {
                    ovp_streak = 0;
                }

                if (otp_en && temp_c > max_t) {
                    otp_streak++;
                    if (otp_streak >= 3 && s_fault_cb) {
                        otp_streak = 0;
                        s_fault_cb("over_temp");
                    }
                } else {
                    otp_streak = 0;
                }
            }
        } else {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            s_metrics.temp_c = temp_c;
            xSemaphoreGive(s_mutex);
            record_history_sample(0.0f, 0.0, now_us);
        }

        vTaskDelay(pdMS_TO_TICKS(800));
    }
}

esp_err_t bl0942_init(bl0942_fault_cb_t on_fault, bl0942_auto_off_cb_t on_auto_off)
{
    s_fault_cb = on_fault;
    s_auto_off_cb = on_auto_off;
    s_mutex = xSemaphoreCreateMutex();
    load_nvs_state();

    uart_config_t cfg = {
        .baud_rate = CONFIG_MIPLUG_BL0942_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(CONFIG_MIPLUG_BL0942_UART_NUM, 256, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(CONFIG_MIPLUG_BL0942_UART_NUM, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(CONFIG_MIPLUG_BL0942_UART_NUM,
                                 CONFIG_MIPLUG_BL0942_TX_GPIO,
                                 CONFIG_MIPLUG_BL0942_RX_GPIO,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    adc_oneshot_unit_init_cfg_t unit_cfg = {.unit_id = ADC_UNIT_1};
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc_handle) == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_4, &chan_cfg);
    }

    xTaskCreate(bl0942_task, "bl0942_task", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "BL0942 initialized: UART%d TX=IO%d RX=IO%d @ %d bps (energy=%.3f kWh)",
             CONFIG_MIPLUG_BL0942_UART_NUM, CONFIG_MIPLUG_BL0942_TX_GPIO,
             CONFIG_MIPLUG_BL0942_RX_GPIO, CONFIG_MIPLUG_BL0942_BAUD_RATE,
             s_metrics.energy_total_kwh);
    return ESP_OK;
}

int bl0942_get_history(bl0942_hist_range_t range, bl0942_hist_point_t *out_pts, int max_pts)
{
    if (!out_pts || max_pts <= 0) {
        return 0;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const bl0942_hist_point_t *arr = NULL;
    uint16_t len = 0, head = 0, cnt = 0;
    const bucket_acc_t *cur_acc = NULL;

    if (range == BL0942_HIST_1H) {
        arr = s_hist.h1; len = HIST_1H_LEN; head = s_hist.h1_head; cnt = s_hist.h1_cnt; cur_acc = &s_acc_1m;
    } else if (range == BL0942_HIST_1D) {
        arr = s_hist.d1; len = HIST_1D_LEN; head = s_hist.d1_head; cnt = s_hist.d1_cnt; cur_acc = &s_acc_1h;
    } else if (range == BL0942_HIST_7D) {
        arr = s_hist.d7; len = HIST_7D_LEN; head = s_hist.d7_head; cnt = s_hist.d7_cnt; cur_acc = &s_acc_6h;
    } else {
        arr = s_hist.d30; len = HIST_30D_LEN; head = s_hist.d30_head; cnt = s_hist.d30_cnt; cur_acc = &s_acc_1d;
    }

    /* Include current in-progress bucket as the newest point so charts are live immediately */
    int want = len;
    if (want > max_pts) want = max_pts;
    int hist_take = (cnt < (uint16_t)(want - 1)) ? cnt : (want - 1);
    int pad = want - 1 - hist_take;

    int out_idx = 0;
    for (int i = 0; i < pad; i++) {
        out_pts[out_idx].avg_w = 0.0f;
        out_pts[out_idx].wh = 0.0f;
        out_idx++;
    }
    int start = (head + len - hist_take) % len;
    for (int i = 0; i < hist_take; i++) {
        out_pts[out_idx++] = arr[(start + i) % len];
    }
    out_pts[out_idx].avg_w = (cur_acc->samples > 0) ? (float)(cur_acc->sum_w / (double)cur_acc->samples) : 0.0f;
    out_pts[out_idx].wh = (float)cur_acc->sum_wh;
    out_idx++;

    xSemaphoreGive(s_mutex);
    return out_idx;
}

esp_err_t bl0942_clear_history(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(&s_hist, 0, sizeof(s_hist));
    memset(&s_acc_1m, 0, sizeof(s_acc_1m));
    memset(&s_acc_1h, 0, sizeof(s_acc_1h));
    memset(&s_acc_6h, 0, sizeof(s_acc_6h));
    memset(&s_acc_1d, 0, sizeof(s_acc_1d));
    s_min_counter = 0;
    xSemaphoreGive(s_mutex);
    save_history_nvs();
    return ESP_OK;
}

esp_err_t bl0942_get_metrics(bl0942_metrics_t *out_metrics)
{
    if (!out_metrics) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_metrics = s_metrics;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bl0942_reset_energy(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_metrics.energy_total_kwh = 0.0;
    s_last_saved_kwh = 0.0;
    xSemaphoreGive(s_mutex);
    bl0942_flush_energy();
    ESP_LOGI(TAG, "Accumulated energy reset to 0");
    return ESP_OK;
}

void bl0942_get_config(bl0942_config_t *out_cfg)
{
    if (!out_cfg) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out_cfg = s_cfg;
    xSemaphoreGive(s_mutex);
}

esp_err_t bl0942_set_config(const bl0942_config_t *cfg)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    xSemaphoreGive(s_mutex);

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_BL, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, NVS_KEY_CFG, cfg, sizeof(*cfg));
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    return err;
}
