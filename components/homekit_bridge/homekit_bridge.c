#include "homekit_bridge.h"
#include "esp_log.h"

static const char *TAG = "homekit_bridge";

esp_err_t homekit_bridge_init(void)
{
    ESP_LOGI(TAG, "homekit_bridge skeleton initialized (esp-homekit-sdk Outlet profile pending)");
    return ESP_OK;
}

esp_err_t homekit_bridge_notify_state(bool on, bool outlet_in_use)
{
    ESP_LOGD(TAG, "Sync HomeKit Outlet: on=%d, in_use=%d", on, outlet_in_use);
    return ESP_OK;
}

esp_err_t homekit_bridge_reset_pairing(void)
{
    ESP_LOGW(TAG, "HomeKit pairing reset requested");
    return ESP_OK;
}
