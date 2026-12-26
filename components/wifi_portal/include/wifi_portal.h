#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    WIFI_PORTAL_STATE_INIT = 0,
    WIFI_PORTAL_STATE_STA_CONNECTING,
    WIFI_PORTAL_STATE_STA_CONNECTED,
    WIFI_PORTAL_STATE_AP_PORTAL_ACTIVE,
} wifi_portal_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode;
} wifi_scan_item_t;

typedef struct {
    wifi_portal_state_t state;
    bool ap_active;
    char sta_ssid[33];
    char sta_ip[16];
    char ap_ssid[33];
    int8_t rssi;
} wifi_portal_info_t;

/**
 * @brief 初始化 Wi-Fi 管理模块（无配置或断连 30s 自动开启 SoftAP + DNS Captive Portal）
 */
esp_err_t wifi_portal_init(void);

/**
 * @brief 获取当前网络状态及 IP/RSSI 信息
 */
wifi_portal_state_t wifi_portal_get_state(void);
void wifi_portal_get_info(wifi_portal_info_t *out_info);

/**
 * @brief 扫描周边 2.4G Wi-Fi 热点（去重并按信号强度排序）
 */
int wifi_portal_scan(wifi_scan_item_t *out_items, int max_items);

/**
 * @brief 保存新的 Wi-Fi 凭据并立即连接 STA
 */
esp_err_t wifi_portal_connect_sta(const char *ssid, const char *password);

/**
 * @brief 清除已保存的 Wi-Fi 凭据并立即切入 AP 配网热点模式
 */
esp_err_t wifi_portal_reset_credentials(void);

#ifdef __cplusplus
}
#endif
