#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SYS_LED_STATE_BOOTING = 0,
    SYS_LED_STATE_AP_PORTAL,       /* 未配网 / AP 热点开启提示（红灯慢闪 1Hz） */
    SYS_LED_STATE_WIFI_CONNECTING, /* 正在连接路由器（蓝灯快闪 4Hz） */
    SYS_LED_STATE_NORMAL,          /* 正常运行（蓝灯跟随开关状态，受夜间模式控制） */
    SYS_LED_STATE_OTA_UPDATING,    /* OTA 升级中（红蓝交替快闪） */
    SYS_LED_STATE_FAULT,           /* 过载/过温故障告警（红灯快闪 4Hz） */
} sys_led_state_t;

typedef enum {
    POWER_ON_OFF = 0,              /* 上电默认关闭 */
    POWER_ON_ON = 1,               /* 上电默认开启 */
    POWER_ON_RESTORE = 2,          /* 恢复断电前状态 */
} power_on_mode_t;

typedef enum {
    RELAY_SOURCE_BUTTON = 0,
    RELAY_SOURCE_WEB,
    RELAY_SOURCE_HOMEKIT,
    RELAY_SOURCE_BOOT_RESTORE,
    RELAY_SOURCE_PROTECTION,
    RELAY_SOURCE_OTA_SUSPEND,      /* OTA 期间临时断电，不覆盖 NVS 中保存的状态 */
    RELAY_SOURCE_AUTO_OFF,         /* 低功率自动断电（正常关闭，不触发故障红灯） */
} relay_change_source_t;

typedef void (*relay_state_cb_t)(bool on, relay_change_source_t source);
typedef void (*button_long_press_cb_t)(uint32_t held_sec);

/**
 * @brief 初始化继电器 (GPIO10)、按键 (GPIO19)、红灯 (GPIO18) 和蓝灯 (GPIO5)
 */
esp_err_t board_io_init(relay_state_cb_t on_relay_change, button_long_press_cb_t on_long_press);

/**
 * @brief 设置继电器开关状态（同步刷新蓝灯、NVS 与回调）
 */
esp_err_t board_io_set_relay(bool on, relay_change_source_t source);

/**
 * @brief 获取当前继电器开关状态
 */
bool board_io_get_relay(void);

/**
 * @brief 翻转继电器开关状态
 */
esp_err_t board_io_toggle_relay(relay_change_source_t source);

/**
 * @brief 更新系统状态指示灯模式
 */
void board_io_set_led_state(sys_led_state_t state);

/**
 * @brief 获取当前系统状态指示灯模式
 */
sys_led_state_t board_io_get_led_state(void);

/**
 * @brief 设置是否关闭蓝色开关指示灯（夜间防光污染模式）
 */
void board_io_set_led_muted(bool muted);
bool board_io_get_led_muted(void);

/**
 * @brief 读取/设置上电恢复策略
 */
void board_io_set_power_on_mode(power_on_mode_t mode);
power_on_mode_t board_io_get_power_on_mode(void);

/**
 * @brief 清除故障告警状态（恢复为正常灯效）
 */
void board_io_clear_fault(const char *reason);
const char *board_io_get_fault_reason(void);
void board_io_set_fault(const char *reason);

#ifdef __cplusplus
}
#endif
