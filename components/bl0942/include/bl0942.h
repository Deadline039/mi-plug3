#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief BL0942 实时计量数据结构（含 NTC 板载温度）
 */
typedef struct {
    float voltage_rms_v;     /* 有效电压 (V) */
    float current_rms_a;     /* 有效电流 (A) */
    float active_power_w;    /* 有功功率 (W) */
    float line_freq_hz;      /* 电网频率 (Hz) */
    float temp_c;            /* 板载 NTC 温度 (°C) */
    double energy_total_kwh; /* 累计用电量 (kWh) */
    bool valid;              /* 是否已收到有效校验帧 */
} bl0942_metrics_t;

/**
 * @brief BL0942 校准系数与保护阈值配置
 */
typedef struct {
    float v_scale;           /* 电压微调倍率（默认 1.0） */
    float i_scale;           /* 电流微调倍率（默认 1.0） */
    float p_scale;           /* 功率微调倍率（默认 1.0） */
    bool ovp_enable;         /* 过功率保护使能 */
    float max_power_w;       /* 过功率阈值 (W)，默认 2500.0 */
    bool otp_enable;         /* 过温保护使能 */
    float max_temp_c;        /* 过温阈值 (°C)，默认 75.0 */
    bool low_p_enable;       /* 低功率自动断电使能 */
    float low_p_w;           /* 低功率下限阈值 (W)，默认 2.0 */
    uint16_t low_p_delay_s;  /* 持续低于下限多少秒后断电，默认 60 */
} bl0942_config_t;

typedef void (*bl0942_fault_cb_t)(const char *reason);
typedef void (*bl0942_auto_off_cb_t)(void);

/**
 * @brief 初始化 BL0942 驱动 (UART1 TX=7 / RX=6 @ 9600)、NTC ADC (GPIO4) 与周期采样任务
 */
esp_err_t bl0942_init(bl0942_fault_cb_t on_fault, bl0942_auto_off_cb_t on_auto_off);

typedef enum {
    BL0942_HIST_1H  = 0, /* 60 buckets x 1 min */
    BL0942_HIST_1D  = 1, /* 24 buckets x 1 hour */
    BL0942_HIST_7D  = 2, /* 28 buckets x 6 hours */
    BL0942_HIST_30D = 3, /* 30 buckets x 1 day */
} bl0942_hist_range_t;

typedef struct {
    float avg_w;
    float wh;
} bl0942_hist_point_t;

/**
 * @brief 获取指定时间范围的历史功率与耗电曲线（从旧到新排列）
 * @return 返回实际填充的数据点数
 */
int bl0942_get_history(bl0942_hist_range_t range, bl0942_hist_point_t *out_pts, int max_pts);

/**
 * @brief 清空所有历史曲线数据并同步更新 NVS
 */
esp_err_t bl0942_clear_history(void);

/**
 * @brief 读取最近一次有效的电量计量结果
 */
esp_err_t bl0942_get_metrics(bl0942_metrics_t *out_metrics);

/**
 * @brief 清零累计电量统计（并同步更新 NVS）
 */
esp_err_t bl0942_reset_energy(void);

/**
 * @brief 立即将累计电量写入 NVS（如关断继电器或重启/OTA 前）
 */
void bl0942_flush_energy(void);

/**
 * @brief 获取/更新校准与保护配置（持久化到 NVS）
 */
void bl0942_get_config(bl0942_config_t *out_cfg);
esp_err_t bl0942_set_config(const bl0942_config_t *cfg);

#ifdef __cplusplus
}
#endif
