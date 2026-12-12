#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "driver/gpio.h"

#include "app_cfg.h"
#include "audio_pipe.h"
#include "net_wifi.h"
#include "ssdp.h"
#include "upnp_srv.h"
#include "usb_audio.h"
#include "miplay.h"
#include "miplay_rtsp.h"
#include "source_arbiter.h"
#include "lcd_ui.h"
void arbiter_set_cfg(const miplay_cfg_t *cfg);
void miplay_audio_sink(const uint8_t *data, size_t len);
#include "sdkconfig.h"

static const char *TAG = "main";

static void on_audio_change(void)
{
    upnp_mark_av_changed();
    ESP_LOGI(TAG, "state -> %d", (int)ap_state());
}

/* 音量单键：GPIO39(PIN_VOL_DOWN) 短按音量减、长按音量加。
 * GPIO40 只做 LCD 的 DC，不再当按键 —— 彻底避开 DC 与按键共用的电气/时序冲突。 */
#define LONG_PRESS_MS 500     /* 按住超过 0.5s 判定为音量加 */

static void button_task(void *arg)
{
    gpio_config_t cfg = {
        .pin_bit_mask = (1ULL << PIN_VOL_DOWN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&cfg);

    int last = gpio_get_level((gpio_num_t)PIN_VOL_DOWN);
    TickType_t press_start = 0;
    bool pressing = false;
    TickType_t last_change = 0;

    for (;;) {
        int cur = gpio_get_level((gpio_num_t)PIN_VOL_DOWN);
        TickType_t now = xTaskGetTickCount();

        /* 按下（下降沿）*/
        if (cur == 0 && last == 1 && (now - last_change) > pdMS_TO_TICKS(180)) {
            pressing = true;
            press_start = now;
        }
        /* 松开（上升沿）：按持续时间决定减/加 */
        else if (cur == 1 && last == 0 && pressing) {
            uint32_t held_ms = (now - press_start) * portTICK_PERIOD_MS;
            pressing = false;
            int delta = (held_ms >= LONG_PRESS_MS) ? +10 : -10;
            if (delta > 0) ESP_LOGI(TAG, "长按 %ums -> VOL+", (unsigned)held_ms);

            if (arbiter_miplay_playing() && miplay_volume_button(delta)) {
                ESP_LOGI(TAG, "音量键 %+d 由妙播接管", delta);
            } else if (!usb_audio_volume_button(delta)) {
                ap_set_volume(ap_volume() + delta);
                upnp_mark_rc_changed();
            }
            ESP_LOGI(TAG, "VOL %+d -> %d%%", delta, ap_volume());
            last_change = now;
        }
        last = cur;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_LOGI(TAG, "启动 %s", DEVICE_NAME);

    arbiter_init();
    ap_init(on_audio_change);

    wifi_start();
    ESP_LOGI(TAG, "网络就绪: %s (%s)", wifi_ip(), wifi_is_ap() ? "AP" : "STA");

    upnp_srv_start();
    ssdp_start();

    esp_err_t usb_err = usb_audio_start();
    if (usb_err != ESP_OK) {
        ESP_LOGW(TAG, "USB 声卡未启动: %s", esp_err_to_name(usb_err));
    }


#if CONFIG_MIPLAY_ENABLE
    static const miplay_cfg_t miplay_cfg = {
        .receiver_name = DEVICE_NAME,
        .device_id     = "esp32-s3-miplay",
        .tcp_port      = MIPLAY_TCP_PORT,
    };
    miplay_rtsp_set_sink(miplay_audio_sink);
    miplay_set_volume_hooks(ap_volume, ap_set_volume);
    miplay_set_session_cb(arbiter_miplay_session);
    arbiter_set_cfg(&miplay_cfg);
    esp_err_t mi_rc = miplay_start(&miplay_cfg);
    if (mi_rc != ESP_OK) {
        ESP_LOGW(TAG, "MiPlay 未启动: %s", esp_err_to_name(mi_rc));
    } else {
        ESP_LOGI(TAG, "MiPlay 接收端已启动（发现 + 控制通道）");
    }
#endif

    /* LCD 显示：三来源高亮 + 歌名歌手 + 音量条。
     * 必须在 button_task 之前初始化：屏幕 DC 与 VOL_UP 共用 GPIO40，
     * 若按键任务先扫描，会把 DC 初始化时的电平翻转误判为按键按下。 */
    lcd_ui_start();

    xTaskCreate(button_task, "buttons", 3072, NULL, 4, NULL);

    ESP_LOGI(TAG, "DLNA 渲染器就绪，设备名: %s", DEVICE_NAME);
}
