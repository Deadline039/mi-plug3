#include "board_io.h"

#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "soc/usb_serial_jtag_struct.h"

static const char *TAG = "board_io";

#define NVS_NS_BOARD        "board_cfg"
#define NVS_KEY_RELAY       "relay_on"
#define NVS_KEY_PWR_MODE    "pwr_mode"
#define NVS_KEY_LED_MUTED   "led_muted"

#ifndef CONFIG_MIPLUG_RELAY_GPIO
#define CONFIG_MIPLUG_RELAY_GPIO 10
#endif
#ifndef CONFIG_MIPLUG_BUTTON_GPIO
#define CONFIG_MIPLUG_BUTTON_GPIO 19
#endif
#ifndef CONFIG_MIPLUG_LED_BLUE_GPIO
#define CONFIG_MIPLUG_LED_BLUE_GPIO 5
#endif
#ifndef CONFIG_MIPLUG_LED_RED_GPIO
#define CONFIG_MIPLUG_LED_RED_GPIO 18
#endif

static volatile bool s_relay_on = false;
static volatile bool s_led_muted = false;
static volatile sys_led_state_t s_led_state = SYS_LED_STATE_BOOTING;
static power_on_mode_t s_power_on_mode = POWER_ON_RESTORE;
static char s_fault_reason[48] = {0};

static relay_state_cb_t s_relay_cb = NULL;
static button_long_press_cb_t s_long_press_cb = NULL;

static inline void set_relay_hw(bool on)
{
#ifdef CONFIG_MIPLUG_RELAY_ACTIVE_HIGH
    gpio_set_level(CONFIG_MIPLUG_RELAY_GPIO, on ? 1 : 0);
#else
    gpio_set_level(CONFIG_MIPLUG_RELAY_GPIO, on ? 0 : 1);
#endif
}

static inline void set_led_hw(int pin, bool on)
{
#ifdef CONFIG_MIPLUG_LED_ACTIVE_LOW
    gpio_set_level(pin, on ? 0 : 1);
#else
    gpio_set_level(pin, on ? 1 : 0);
#endif
}

static inline bool read_button_pressed(void)
{
    int lvl = gpio_get_level(CONFIG_MIPLUG_BUTTON_GPIO);
#ifdef CONFIG_MIPLUG_BUTTON_ACTIVE_LOW
    return lvl == 0;
#else
    return lvl != 0;
#endif
}

static void save_u8_nvs(const char *key, uint8_t val)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_BOARD, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, key, val);
        nvs_commit(h);
        nvs_close(h);
    }
}

static uint8_t load_u8_nvs(const char *key, uint8_t def_val)
{
    nvs_handle_t h;
    uint8_t val = def_val;
    if (nvs_open(NVS_NS_BOARD, NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, key, &val);
        nvs_close(h);
    }
    return val;
}

static void led_task(void *arg)
{
    (void)arg;
    uint32_t tick = 0;
    while (1) {
        bool blue_on = false;
        bool red_on = false;

        switch (s_led_state) {
        case SYS_LED_STATE_BOOTING:
            blue_on = false;
            red_on = true;
            break;
        case SYS_LED_STATE_AP_PORTAL:
            /* 红灯 1Hz 慢闪提示配网，蓝灯仍跟随继电器开关状态（受夜间模式控制） */
            red_on = ((tick % 10) < 5);
            blue_on = s_relay_on && !s_led_muted;
            break;
        case SYS_LED_STATE_WIFI_CONNECTING:
            /* 蓝灯 4Hz 快闪 */
            blue_on = ((tick % 2) == 0);
            red_on = false;
            break;
        case SYS_LED_STATE_OTA_UPDATING:
            /* 红蓝交替快闪 */
            blue_on = ((tick % 2) == 0);
            red_on = !blue_on;
            break;
        case SYS_LED_STATE_FAULT:
            /* 红灯 4Hz 快闪告警 */
            red_on = ((tick % 2) == 0);
            blue_on = false;
            break;
        case SYS_LED_STATE_NORMAL:
        default:
            /* 正常运行：蓝灯跟随继电器开关（受夜间模式控制），红灯灭 */
            blue_on = s_relay_on && !s_led_muted;
            red_on = false;
            break;
        }

        set_led_hw(CONFIG_MIPLUG_LED_BLUE_GPIO, blue_on);
        set_led_hw(CONFIG_MIPLUG_LED_RED_GPIO, red_on);

        tick++;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void button_task(void *arg)
{
    (void)arg;
    bool stable_pressed = false;
    uint32_t debounce_cnt = 0;
    int64_t press_start_us = 0;
    bool fired_5s = false;
    bool fired_10s = false;

    while (1) {
        bool raw = read_button_pressed();
        if (raw != stable_pressed) {
            debounce_cnt++;
            if (debounce_cnt >= 2) { /* ~40ms debounce */
                debounce_cnt = 0;
                stable_pressed = raw;
                if (stable_pressed) {
                    press_start_us = esp_timer_get_time();
                    fired_5s = false;
                    fired_10s = false;
                } else {
                    int64_t held_ms = (esp_timer_get_time() - press_start_us) / 1000;
                    if (!fired_5s && !fired_10s && held_ms >= 40) {
                        if (s_led_state == SYS_LED_STATE_FAULT) {
                            board_io_clear_fault(NULL);
                        } else {
                            board_io_toggle_relay(RELAY_SOURCE_BUTTON);
                        }
                    }
                }
            }
        } else {
            debounce_cnt = 0;
            if (stable_pressed) {
                int64_t held_ms = (esp_timer_get_time() - press_start_us) / 1000;
                if (!fired_5s && held_ms >= 5000) {
                    fired_5s = true;
                    ESP_LOGW(TAG, "Button held 5s -> Wi-Fi reset callback");
                    if (s_long_press_cb) {
                        s_long_press_cb(5);
                    }
                }
                if (!fired_10s && held_ms >= 10000) {
                    fired_10s = true;
                    ESP_LOGW(TAG, "Button held 10s -> Factory reset callback");
                    if (s_long_press_cb) {
                        s_long_press_cb(10);
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

esp_err_t board_io_init(relay_state_cb_t on_relay_change, button_long_press_cb_t on_long_press)
{
    s_relay_cb = on_relay_change;
    s_long_press_cb = on_long_press;

    /* 彻底释放 ESP32-C3 的 USB-Serial-JTAG 占用，确保 GPIO18 (红灯) 与 GPIO19 (按键) 作为纯 GPIO */
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup = 0;
    USB_SERIAL_JTAG.conf0.dm_pullup = 0;
    gpio_reset_pin(CONFIG_MIPLUG_LED_RED_GPIO);
    gpio_reset_pin(CONFIG_MIPLUG_BUTTON_GPIO);

    /* 读取 NVS 配置 */
    s_power_on_mode = (power_on_mode_t)load_u8_nvs(NVS_KEY_PWR_MODE, POWER_ON_RESTORE);
    s_led_muted = (load_u8_nvs(NVS_KEY_LED_MUTED, 0) != 0);
    bool last_relay = (load_u8_nvs(NVS_KEY_RELAY, 0) != 0);

    bool boot_on = false;
    if (s_power_on_mode == POWER_ON_ON) {
        boot_on = true;
    } else if (s_power_on_mode == POWER_ON_RESTORE) {
        boot_on = last_relay;
    }
    s_relay_on = boot_on;

    /* 输出引脚配置 */
    set_relay_hw(boot_on);
    set_led_hw(CONFIG_MIPLUG_LED_BLUE_GPIO, false);
    set_led_hw(CONFIG_MIPLUG_LED_RED_GPIO, false);

    gpio_config_t out_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_MIPLUG_RELAY_GPIO) |
                        (1ULL << CONFIG_MIPLUG_LED_BLUE_GPIO) |
                        (1ULL << CONFIG_MIPLUG_LED_RED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out_cfg));
    set_relay_hw(boot_on);

    /* 按键输入配置（内部上拉） */
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << CONFIG_MIPLUG_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));

    xTaskCreate(led_task, "led_task", 2048, NULL, 4, NULL);
    xTaskCreate(button_task, "btn_task", 3072, NULL, 6, NULL);

    ESP_LOGI(TAG, "board_io ready: relay=IO%d(%s), btn=IO%d, blue=IO%d, red=IO%d, pwr_mode=%d",
             CONFIG_MIPLUG_RELAY_GPIO, boot_on ? "ON" : "OFF",
             CONFIG_MIPLUG_BUTTON_GPIO, CONFIG_MIPLUG_LED_BLUE_GPIO,
             CONFIG_MIPLUG_LED_RED_GPIO, (int)s_power_on_mode);
    return ESP_OK;
}

esp_err_t board_io_set_relay(bool on, relay_change_source_t source)
{
    if (source == RELAY_SOURCE_PROTECTION || source == RELAY_SOURCE_OTA_SUSPEND) {
        on = false;
    }
    bool changed = (s_relay_on != on);
    s_relay_on = on;
    set_relay_hw(on);

    if (changed) {
        if (source != RELAY_SOURCE_OTA_SUSPEND) {
            save_u8_nvs(NVS_KEY_RELAY, on ? 1 : 0);
        }
        ESP_LOGI(TAG, "Relay -> %s (source=%d)", on ? "ON" : "OFF", (int)source);
        if (s_relay_cb) {
            s_relay_cb(on, source);
        }
    }
    return ESP_OK;
}

bool board_io_get_relay(void)
{
    return s_relay_on;
}

esp_err_t board_io_toggle_relay(relay_change_source_t source)
{
    return board_io_set_relay(!s_relay_on, source);
}

void board_io_set_led_state(sys_led_state_t state)
{
    s_led_state = state;
}

sys_led_state_t board_io_get_led_state(void)
{
    return s_led_state;
}

void board_io_set_led_muted(bool muted)
{
    s_led_muted = muted;
    save_u8_nvs(NVS_KEY_LED_MUTED, muted ? 1 : 0);
}

bool board_io_get_led_muted(void)
{
    return s_led_muted;
}

void board_io_set_power_on_mode(power_on_mode_t mode)
{
    if (mode > POWER_ON_RESTORE) {
        mode = POWER_ON_RESTORE;
    }
    s_power_on_mode = mode;
    save_u8_nvs(NVS_KEY_PWR_MODE, (uint8_t)mode);
}

power_on_mode_t board_io_get_power_on_mode(void)
{
    return s_power_on_mode;
}

void board_io_set_fault(const char *reason)
{
    snprintf(s_fault_reason, sizeof(s_fault_reason), "%s", reason ? reason : "fault");
    s_led_state = SYS_LED_STATE_FAULT;
    ESP_LOGE(TAG, "Protection fault triggered: %s", s_fault_reason);
}

void board_io_clear_fault(const char *reason)
{
    (void)reason;
    s_fault_reason[0] = '\0';
    if (s_led_state == SYS_LED_STATE_FAULT) {
        s_led_state = SYS_LED_STATE_NORMAL;
    }
    ESP_LOGI(TAG, "Fault cleared");
}

const char *board_io_get_fault_reason(void)
{
    return s_fault_reason;
}
