/* ESP32-S3 UAC2 声卡：48kHz 多档 16/24/32bit 立体声，数据送入 audio_pipe 的 PCM ring。 */
#include <stdint.h>
#include <stddef.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#include "usb_device_uac.h"

#include "audio_pipe.h"
#include "source_arbiter.h"
#include "upnp_srv.h"

#if CONFIG_UAC_SAMPLE_RATE != 48000
#error "usb_audio.c requires CONFIG_UAC_SAMPLE_RATE=48000"
#endif
#if CONFIG_UAC_SPEAKER_CHANNEL_NUM != 2
#error "usb_audio.c requires CONFIG_UAC_SPEAKER_CHANNEL_NUM=2"
#endif
#if CONFIG_UAC_BIT_RESOLUTION != 24
#error "usb_audio.c requires CONFIG_UAC_BIT_RESOLUTION_24_IN_32"
#endif

static const char *TAG = "usb_audio";
static volatile bool s_streaming;
static volatile bool s_usb_active;   /* 主机已选 USB 声卡格式（含静音），USB 占用中 */
static TaskHandle_t s_monitor_task;

static esp_err_t uac_output_cb(uint8_t *buf, size_t len, void *arg)
{
    (void)arg;
    if (!buf || len == 0) {
        return ESP_OK;
    }

    if (!s_streaming) {
        s_streaming = true;
        ESP_LOGI(TAG, "UAC output cb 首次到达 len=%u", (unsigned)len);
        arbiter_usb(true);
    }

    return ap_ext_feed(buf, len, true) ? ESP_OK : ESP_FAIL;
}

static void uac_set_mute_cb(uint32_t mute, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "UAC mute -> %u", (unsigned)mute);
    ap_set_mute(mute != 0);
    upnp_mark_rc_changed();
}

static void uac_set_volume_cb(uint32_t volume, void *arg)
{
    (void)arg;
    if (volume > 100) {
        volume = 100;
    }
    ESP_LOGI(TAG, "UAC volume -> %u", (unsigned)volume);
    ap_set_volume_no_save((int)volume);   /* USB 音量由主机保存，板子不写 NVS */
    upnp_mark_rc_changed();
}

static void uac_set_format_cb(uint32_t sample_rate, uint8_t bits, void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "UAC format -> %lu Hz / %u bit",
             (unsigned long)sample_rate, (unsigned)bits);
    /* 主机选了 USB 声卡格式 = USB 已连接：最高优先级接管，停 DLNA/妙播。
     * 即使此刻还没音频数据（主机静音），USB 也应保持占用。 */
    if (!s_usb_active) {
        s_usb_active = true;
        arbiter_usb(true);
    }
    ap_ext_set_format(sample_rate, bits, true);
}

bool usb_audio_connected(void)
{
    return usb_device_uac_connected();   /* 真正拔线才 false */
}

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && !CONFIG_FREERTOS_SMP
static void report_load(void)
{
    static configRUN_TIME_COUNTER_TYPE prev, idle[2];
    configRUN_TIME_COUNTER_TYPE now = portGET_RUN_TIME_COUNTER_VALUE();
    configRUN_TIME_COUNTER_TYPE span = now - prev;
    unsigned busy[2];
    for (int i = 0; i < 2; ++i) {
        configRUN_TIME_COUNTER_TYPE total = ulTaskGetIdleRunTimeCounterForCore(i);
        configRUN_TIME_COUNTER_TYPE delta = total - idle[i];
        idle[i] = total;
        busy[i] = delta >= span ? 0 : (unsigned)(100ULL * (span - delta) / span);
    }
    if (prev) {
        ESP_LOGI(TAG, "CPU0=%u%% CPU1=%u%% free: SRAM=%uKiB PSRAM=%uKiB", busy[0], busy[1],
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
                 (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    }
    prev = now;
}
#endif

static void monitor_task(void *arg)
{
    (void)arg;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && !CONFIG_FREERTOS_SMP
    TickType_t last = xTaskGetTickCount();
    report_load();
#endif
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        arbiter_poll();
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && !CONFIG_FREERTOS_SMP
        TickType_t now = xTaskGetTickCount();
        if (now - last >= pdMS_TO_TICKS(5000)) {
            last = now;
            report_load();
        }
#endif
        /* USB 是最高优先级：只要主机还连着（tud_mounted）就一直占用，
         * DLNA/妙播在 USB 连接期间不能恢复。只有真正拔线才释放。
         * 主机静音（短暂无数据）不再释放，避免 USB 高亮/占用来回抖动。 */
        if (s_usb_active && !usb_device_uac_connected()) {
            /* 真拔线：无论是否在播放都释放 */
            s_usb_active = false;
            s_streaming = false;
            ap_ext_stop();
            arbiter_usb(false);
            ESP_LOGI(TAG, "USB 已拔线，释放音频管道");
        }
    }
}

bool usb_audio_volume_button(int delta)
{
    if (!s_usb_active) {
        return false;  /* 非 USB 模式，交回本地按键逻辑 */
    }

    int v = ap_volume() + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;

    /* 先更新板子实际音量，保证 I2S 输出立即生效；
     * 再发 UAC notification，让主机音量条读到同一值并同步。
     * USB 音量由主机保存，板子不写 NVS。 */
    ap_set_volume_no_save(v);
    esp_err_t err = uac_notify_volume((uint32_t)v);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "UAC volume notify failed: %s", esp_err_to_name(err));
    }
    upnp_mark_rc_changed();
    ESP_LOGI(TAG, "USB VOL button -> %d%% (notify %s)", v,
             err == ESP_OK ? "sent" : "skipped");
    return true;
}

esp_err_t usb_audio_start(void)
{
    uac_device_config_t cfg = {
        .skip_tinyusb_init = false,
        .output_cb = uac_output_cb,
        .input_cb = NULL,
        .set_mute_cb = uac_set_mute_cb,
        .set_volume_cb = uac_set_volume_cb,
        .set_format_cb = uac_set_format_cb,
        .cb_ctx = NULL,
    };

    BaseType_t err = xTaskCreatePinnedToCore(monitor_task, "usb_mon", 3072,
                                             NULL, 3, &s_monitor_task, 0);
    if (err != pdPASS) {
        ESP_LOGE(TAG, "monitor task create failed");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = uac_device_init(&cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "UAC init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "USB UAC2 ready: 48000 Hz / 16-24-32 bit / 2 ch");
    return ESP_OK;
}
