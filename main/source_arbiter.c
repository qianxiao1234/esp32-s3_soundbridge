#include "source_arbiter.h"
#include "esp_log.h"
#include "esp_err.h"
#include "miplay.h"
#include "audio_pipe.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "arbiter";

typedef enum { IDLE, CAST, USB, DLNA } owner_t;
static owner_t s_owner;
static bool s_open;
static TickType_t s_last_pcm;
static SemaphoreHandle_t s_lock;
static miplay_cfg_t s_cfg;
static bool s_cfg_ready;

void arbiter_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(s_lock ? ESP_OK : ESP_ERR_NO_MEM);
}

void arbiter_set_cfg(const miplay_cfg_t *cfg)
{
    if (!cfg) return;
    s_cfg = *cfg;
    s_cfg_ready = true;
}

bool arbiter_dlna_visible(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool visible = (s_owner == IDLE || s_owner == DLNA) && !ap_ext_active();
    xSemaphoreGive(s_lock);
    return visible;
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
    xSemaphoreTake(s_lock, portMAX_DELAY);
    // OPEN permits frames, but does not reserve the output.
    s_open = active && (s_owner == IDLE || s_owner == CAST);
    if (!active && s_owner == CAST) {
        ap_ext_stop();
        s_owner = IDLE;
    }
    xSemaphoreGive(s_lock);
}

bool arbiter_miplay_playing(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool playing = s_owner == CAST;
    xSemaphoreGive(s_lock);
    return playing;
}

bool arbiter_miplay_pcm(const uint8_t *pcm, size_t bytes, uint32_t hz, int bits)
{
    if (!pcm || !bytes || bytes % (bits > 16 ? 8u : 4u)) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_open || (s_owner != IDLE && s_owner != CAST)) {
        xSemaphoreGive(s_lock);
        return false;
    }
    bool first = s_owner != CAST;
    s_owner = CAST;
    s_last_pcm = xTaskGetTickCount();
    ap_ext_set_format(hz, bits, false);
    if (first) ap_ext_start();
    xSemaphoreGive(s_lock);
    if (first) ESP_LOGI(TAG, "妙播首帧，暂停 DLNA 发现");
    // Backpressure must not hold up USB takeover or the discovery task.
    return ap_ext_feed(pcm, bytes, false);
}

void arbiter_poll(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_owner == CAST && xTaskGetTickCount() - s_last_pcm >= pdMS_TO_TICKS(5000)) {
        // Keep OPEN valid: the same stream can resume unless DLNA or USB took over.
        ap_ext_stop();
        s_owner = IDLE;
        ESP_LOGI(TAG, "妙播 5 秒无有效音频，释放输出，保留控制连接");
    }
    xSemaphoreGive(s_lock);
}

void arbiter_usb(bool active)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (active == (s_owner == USB)) {
        xSemaphoreGive(s_lock);
        return;
    }
    bool stop_dlna = s_owner == DLNA;
    s_open = false;
    s_owner = active ? USB : IDLE;
    xSemaphoreGive(s_lock);
    if (active) {
        if (stop_dlna) ap_stop();
        miplay_down();
        ESP_LOGI(TAG, "USB 接管（最高优先级），妙播与 DLNA 下线");
    } else {
        miplay_up();
        ESP_LOGI(TAG, "USB 结束，妙播恢复");
    }
}

bool arbiter_dlna_playing(bool active)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_owner == USB || s_owner == CAST || (active && ap_ext_active())) {
        xSemaphoreGive(s_lock);
        return false;
    }
    if (active == (s_owner == DLNA)) {
        xSemaphoreGive(s_lock);
        return true;
    }
    s_owner = active ? DLNA : IDLE;
    s_open = false;
    xSemaphoreGive(s_lock);
    if (active) {
        miplay_down();          /* DLNA 播放中：妙播不可见 */
        ESP_LOGI(TAG, "DLNA 接管，妙播下线");
    } else {
        miplay_up();
        ESP_LOGI(TAG, "DLNA 结束，妙播恢复");
    }
    return true;
}
