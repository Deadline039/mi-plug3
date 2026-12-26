#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化并启动 Apple HomeKit 智能插座配件（Outlet Service）
 */
esp_err_t homekit_bridge_init(void);

/**
 * @brief 向 HomeKit 同步本地开关状态及负载使用状态（OutletInUse）
 */
esp_err_t homekit_bridge_notify_state(bool on, bool outlet_in_use);

/**
 * @brief 清除 HomeKit 配对信息（重新允许在“家庭”App 扫码/输入配对码添加）
 */
esp_err_t homekit_bridge_reset_pairing(void);

#ifdef __cplusplus
}
#endif
