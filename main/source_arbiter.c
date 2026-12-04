#include "source_arbiter.h"
#include "esp_log.h"
#include "miplay.h"
#include "audio_pipe.h"

static const char *TAG = "arbiter";

static bool s_miplay;
static bool s_usb;
static bool s_dlna;
static miplay_cfg_t s_cfg;
static bool s_cfg_ready;

void arbiter_init(void) { }

void arbiter_set_cfg(const miplay_cfg_t *cfg)
{
    if (!cfg) return;
    s_cfg = *cfg;
    s_cfg_ready = true;
}

bool arbiter_dlna_visible(void)
{
    /* 妙播会话或 USB 接管时，DLNA 不应答（既不可发现也不可连接） */
    return !s_miplay && !s_usb;
}

static void miplay_up(void)
{
    if (s_cfg_ready && !miplay_is_running()) {
        if (miplay_start(&s_cfg) == ESP_OK) ESP_LOGI(TAG, "妙播已上线");
    }
}

static void miplay_down(void)
{
    if (miplay_is_running()) {
        miplay_stop();
        ESP_LOGI(TAG, "妙播已下线");
    }
}

void arbiter_miplay_session(bool active)
{
    s_miplay = active;
    if (active) {
        /* 妙播接管：停掉 DLNA 播放 */
        if (s_dlna) { ap_stop(); s_dlna = false; }
        ESP_LOGI(TAG, "妙播接管，DLNA 下线");
    } else if (!s_dlna && !s_usb) {
        /* 妙播播放时借用了 USB 的外部 PCM 管道(ap_ext_start)；session 结束时
         * 必须释放，否则 s_ext_active 残留 true，LCD 会把空闲状态误判成 USB。
         * 妙播与真 USB 互斥（arbiter_usb(true) 会先 miplay_down），此处可安全释放。 */
        ap_ext_stop();
        ESP_LOGI(TAG, "妙播结束，释放外部音频管道，DLNA 恢复");
    }
}

void arbiter_usb(bool active)
{
    s_usb = active;
    if (active) {
        if (s_dlna) { ap_stop(); s_dlna = false; }
        miplay_down();
        ESP_LOGI(TAG, "USB 接管（最高优先级），妙播与 DLNA 下线");
    } else if (!s_miplay) {
        miplay_up();
        ESP_LOGI(TAG, "USB 结束，妙播恢复");
    }
}

void arbiter_dlna_playing(bool active)
{
    s_dlna = active;
    if (active) {
        miplay_down();          /* DLNA 播放中：妙播不可见 */
        ESP_LOGI(TAG, "DLNA 接管，妙播下线");
    } else if (!s_miplay && !s_usb) {
        miplay_up();
        ESP_LOGI(TAG, "DLNA 结束，妙播恢复");
    }
}
