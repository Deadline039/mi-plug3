#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动 HTTP 服务（包含 Captive Portal 认证探测路由、网页后台仪表盘、REST API 与 HTTP OTA）
 */
esp_err_t web_admin_start(void);

/**
 * @brief 停止 HTTP 服务
 */
esp_err_t web_admin_stop(void);

#ifdef __cplusplus
}
#endif
