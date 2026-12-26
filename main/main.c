#include <stdio.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "bl0942.h"
#include "board_io.h"
#include "homekit_bridge.h"
#include "mqtt_bridge.h"
#include "scheduler.h"
#include "web_admin.h"
#include "wifi_portal.h"

static const char *TAG = "mi_plug3";

static void on_relay_state_changed(bool on, relay_change_source_t source)
{
    if (!on) {
        bl0942_flush_energy();
    }

    bl0942_metrics_t metrics = {0};
    bl0942_get_metrics(&metrics);
    bool in_use = on && (metrics.active_power_w > 1.0f);

    if (source != RELAY_SOURCE_HOMEKIT) {
        homekit_bridge_notify_state(on, in_use);
    }
    mqtt_bridge_publish_now();
}

static void on_button_long_press(uint32_t held_sec)
{
    if (held_sec >= 10) {
        ESP_LOGW(TAG, "Button held 10s -> Factory reset (Wi-Fi + HomeKit)");
        homekit_bridge_reset_pairing();
        wifi_portal_reset_credentials();
    } else {
        ESP_LOGW(TAG, "Button held 5s -> Resetting Wi-Fi to AP Captive Portal");
        wifi_portal_reset_credentials();
    }
}

static void on_protection_fault(const char *reason)
{
    ESP_LOGE(TAG, "Safety protection triggered: %s -> cutting off relay", reason);
    board_io_set_relay(false, RELAY_SOURCE_PROTECTION);
    board_io_set_fault(reason);
}

static void on_low_power_auto_off(void)
{
    board_io_set_relay(false, RELAY_SOURCE_AUTO_OFF);
}

static void init_nvs(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting Xiaomi Smart Plug 3 Custom Firmware (ESP32-C3)");

    init_nvs();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* 1. 硬件外设：继电器(GPIO10)、按键(GPIO19)、蓝灯(GPIO5)、红灯(GPIO18) */
    ESP_ERROR_CHECK(board_io_init(on_relay_state_changed, on_button_long_press));

    /* 2. BL0942 电量计量 (UART1 TX=7/RX=6 @ 9600, 1mR) + NTC 过温保护 (GPIO4) */
    ESP_ERROR_CHECK(bl0942_init(on_protection_fault, on_low_power_auto_off));

    /* 3. Wi-Fi 连接管理与未配网自动热点 + DNS Captive Portal */
    ESP_ERROR_CHECK(wifi_portal_init());

    /* 4. Web 后台管理 (gzip 前端资源)、Captive Portal 跳转、REST API 与 HTTP OTA */
    ESP_ERROR_CHECK(web_admin_start());

    /* 5. Apple HomeKit 配件服务 (预留) */
    ESP_ERROR_CHECK(homekit_bridge_init());

    /* 6. 轻量 MQTT 3.1.1 客户端 (用于 Homebridge / Home Assistant 集成) */
    ESP_ERROR_CHECK(mqtt_bridge_init());

    /* 7. NTP 联网对时与 Cron 定时开关调度器 */
    ESP_ERROR_CHECK(scheduler_init());

    /* OTA 自检通过，标记当前固件有效以防回滚 */
    esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "All subsystems initialized.");
}
