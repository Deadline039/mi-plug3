#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool enabled;
    char host[64];
    uint16_t port;
    char user[32];
    char pass[32];
    char prefix[32];
} mqtt_bridge_cfg_t;

/**
 * @brief 初始化轻量 MQTT 3.1.1 客户端（断线自动重连、LWT、状态上报与命令订阅）
 */
esp_err_t mqtt_bridge_init(void);

/**
 * @brief 获取/更新 MQTT 配置并保存到 NVS（自动触发重连）
 */
void mqtt_bridge_get_cfg(mqtt_bridge_cfg_t *out_cfg);
esp_err_t mqtt_bridge_set_cfg(const mqtt_bridge_cfg_t *cfg);

/**
 * @brief 当前是否已连接至 MQTT Broker
 */
bool mqtt_bridge_is_connected(void);

/**
 * @brief 立即上报一次开关状态与遥测 JSON（如按键/网页切换继电器后调用）
 */
void mqtt_bridge_publish_now(void);

#ifdef __cplusplus
}
#endif
