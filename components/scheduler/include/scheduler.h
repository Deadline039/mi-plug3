#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCHEDULER_MAX_RULES 8

typedef enum {
    UNSYNCED_ACT_SKIP = 0, /* 未对时跳过定时任务 */
    UNSYNCED_ACT_ON   = 1, /* 未对时默认打开继电器 */
    UNSYNCED_ACT_OFF  = 2, /* 未对时默认关闭继电器 */
} unsynced_action_t;

typedef struct {
    bool enabled;
    bool action_on;   /* true=ON, false=OFF */
    char cron[32];    /* 5-field cron: "min hour dom mon dow" */
    char name[24];
} sched_rule_t;

typedef struct {
    unsynced_action_t unsynced_action;
    bool auto_ntp;
    char ntp_server[48];
    uint8_t rule_count;
    sched_rule_t rules[SCHEDULER_MAX_RULES];
} sched_cfg_t;

/**
 * @brief 初始化 NTP 对时（UTC+8 北京时间）与 Cron 定时调度任务
 */
esp_err_t scheduler_init(void);

/**
 * @brief 获取/保存定时配置（持久化到 NVS）
 */
void scheduler_get_cfg(sched_cfg_t *out_cfg);
esp_err_t scheduler_set_cfg(const sched_cfg_t *cfg);

/**
 * @brief 手动触发一次 NTP 联网对时
 */
esp_err_t scheduler_sync_ntp_now(void);

/**
 * @brief 手动设置系统 Unix 时间戳（秒）
 */
esp_err_t scheduler_set_unix_time(int64_t epoch_sec);

/**
 * @brief 获取当前系统 Unix 时间戳（秒）
 */
int64_t scheduler_get_unix_time(void);

/**
 * @brief 当前系统时钟是否已通过 NTP 同步
 */
bool scheduler_is_time_synced(void);

/**
 * @brief 获取格式化后的本地时间字符串（未对时返回空或占位符）
 */
void scheduler_get_time_str(char *out_buf, size_t buf_sz);

/**
 * @brief 校验 5 段 Cron 表达式格式是否正确
 */
bool scheduler_validate_cron(const char *cron);

#ifdef __cplusplus
}
#endif
