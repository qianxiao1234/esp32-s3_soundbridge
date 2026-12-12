/*
 * 网络音频 → 解码（MP3 / FLAC）→ PCM 环形缓冲 → I2S(PCM5102A)
 *
 *   audio_task  ：命令 + HTTP 读取 + 解码，PCM 写入环形缓冲
 *   writer_task ：取 PCM、施加音量、写 I2S（I2S 由它独占）
 *
 * 支持：MP3（minimp3）、FLAC（dr_flac，回调 + Range 重连实现 seek）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "esp_log.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_http_client.h"
#include "driver/i2s_std.h"
#include "nvs.h"

#include "minimp3.h"
#include "flac_http.h"
#include "minimp4.h"
#include "esp_aac_dec.h"
#include "esp_vorbis_dec.h"

#include "app_cfg.h"
#include "audio_pipe.h"
#include "source_arbiter.h"

static const char *TAG = "audio";

#define MP3_BUF_SZ      (64 * 1024)
#define HTTP_CONNECT_MS 4000
#define HTTP_READ_MS    1500

#define I2S_DMA_DESC    6
#define I2S_DMA_FRAME   256

#define RING_SIZE       (256 * 1024)   /* ≈0.74 s @44.1k/32bit/stereo */
#define RING_PREBUFFER  (64 * 1024)    /* 起播前攒 0.18~0.36 s */
#define USB_PREBUFFER_MS 32u
#define WRITE_CHUNK     4096
#define FLAC_CHUNK      1152
#define DEFAULT_VOLUME  40
#define VOL_SAVE_DELAY_MS 200    /* 设完音量快速落盘，避免重启前未保存；仍合并短时间连续下发 */

typedef enum {
    CMD_SET_URI = 0,
    CMD_PLAY,
    CMD_PAUSE,
    CMD_STOP,
    CMD_SEEK,
    CMD_EXT_START,
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    uint32_t   arg;
    char      *uri;
    char      *meta;
} cmd_t;

static bool post(cmd_type_t type, uint32_t arg, const char *uri, const char *meta);

typedef enum {
    DEC_NONE = 0,
    DEC_MP3,
    DEC_FLAC,
    DEC_WAV,      /* RIFF/WAVE，含 8/16/24/32bit PCM 与 float32 */
    DEC_AAC,      /* MP4(m4a) 容器内的 AAC-LC / HE-AAC */
    DEC_OGG,      /* OGG 容器内的 Vorbis / Opus / FLAC */
} dec_mode_t;

static QueueHandle_t     s_q;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_ring_lock;
static void (*s_on_change)(void);

static i2s_chan_handle_t s_tx;
static esp_http_client_handle_t s_client;
static char              s_url[512];

static volatile ap_state_t s_state = AP_STOPPED;
static volatile bool       s_draining;
static volatile bool       s_ext_active;
static volatile bool       s_ext_drain;
static ap_state_t          s_ext_prev_state = AP_STOPPED;
static uint32_t            s_ext_hz = 48000;
static int                 s_ext_bits = 16;
static volatile uint32_t   s_pos_ms;
static volatile uint32_t   s_dur_ms;

static char   s_uri[512];
static char   s_meta[4096];
static int    s_vol = DEFAULT_VOLUME;
static bool   s_mute;
static TaskHandle_t s_vol_save_task;

/* 解码状态 */
static dec_mode_t s_mode;
static mp3dec_t   s_dec;
static uint8_t   *s_mp3buf;      /* PSRAM，避免吃内部 RAM */
static size_t     s_mp3len;
static drflac    *s_flac;
static uint32_t   s_flac_pos;
static uint8_t    s_flac_prefix[12];
static size_t     s_flac_prefix_len;
static int16_t    s_frame_pcm[FLAC_CHUNK * 2 > MINIMP3_MAX_SAMPLES_PER_FRAME
                              ? FLAC_CHUNK * 2 : MINIMP3_MAX_SAMPLES_PER_FRAME];
static int32_t    s_frame_pcm32[FLAC_CHUNK * 2 > MINIMP3_MAX_SAMPLES_PER_FRAME
                                ? FLAC_CHUNK * 2 : MINIMP3_MAX_SAMPLES_PER_FRAME];
static uint32_t   s_base_ms;
static uint32_t   s_frames;
static uint32_t   s_hz;
static int        s_nch = 2;
static int        s_bitrate_kbps;
static int64_t    s_total_bytes;
static bool       s_stream_open;
static int        s_zero_reads;
static int64_t    s_rx_bytes;

/* PCM 环形缓冲 */
static uint8_t        *s_ring;
static TaskHandle_t s_writer;
static SemaphoreHandle_t s_space_ready;
static bool s_ext_usb;
static bool s_ext_format_valid;
static uint32_t s_ext_epoch;
static uint32_t s_ext_drops;

static void wake_writer(void)
{
    if (s_writer) xTaskNotifyGive(s_writer);
}
static volatile uint32_t s_ring_head;
static volatile uint32_t s_ring_tail;
static bool            s_prebuffered;
static volatile uint32_t s_req_cfg;       /* (采样率 << 8) | 位深，一次原子写，0 = 无请求 */
static volatile bool     s_cfg_pending;   /* 生产者等待 writer 完成 I2S 重配 */
static volatile bool     s_cfg_force;     /* 外部音频接管时强制重建 I2S 通道（即使格式没变） */
static uint32_t          s_last_cfg;      /* 解码任务自己的去重缓存 */
static int               s_bits = 16;     /* 当前 I2S 输出位深：16 / 24 / 32 */

static inline void request_cfg_ex(uint32_t hz, int bits, bool force)
{
    if (bits <= 0) {
        bits = 16;
    } else if (bits <= 16) {
        bits = 16;
    } else if (bits <= 24) {
        bits = 24;
    } else {
        bits = 32;
    }
    if (hz > 0x00FFFFFFu) {
        ESP_LOGE(TAG, "采样率超出配置范围: %u", (unsigned)hz);
        return;
    }
    uint32_t cfg = (hz << 8) | (uint32_t)bits;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    bool changed = cfg != s_last_cfg || force;
    if (changed) {
        s_req_cfg = cfg;
        s_cfg_pending = true;
        s_last_cfg = cfg;
        s_cfg_force |= force;
    }
    xSemaphoreGive(s_ring_lock);
    if (changed) wake_writer();
}

static inline void request_cfg(uint32_t hz, int bits)
{
    request_cfg_ex(hz, bits, false);
}

static uint32_t ring_used(void)
{
    uint32_t used;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    used = s_ring_head - s_ring_tail;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    return used;
}

static uint32_t ring_free(void)
{
    uint32_t free_bytes;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    free_bytes = RING_SIZE - (s_ring_head - s_ring_tail);
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    return free_bytes;
}

static size_t ring_write(const uint8_t *src, size_t n, bool external, uint32_t epoch)
{
    if (!s_ring) return 0;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t free_bytes = RING_SIZE - (s_ring_head - s_ring_tail);
    if (n > free_bytes || s_cfg_pending || external != s_ext_active ||
        (external && (epoch != s_ext_epoch || s_ext_drain || !s_last_cfg))) {
        xSemaphoreGive(s_ring_lock);
        return 0;
    }
    n &= ~(size_t)3;
    uint32_t idx = s_ring_head & (RING_SIZE - 1);
    size_t first = RING_SIZE - idx;
    if (first > n) first = n;
    memcpy(s_ring + idx, src, first);
    if (n > first) memcpy(s_ring, src + first, n - first);
    s_ring_head += (uint32_t)n;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    wake_writer();
    return n;
}

static size_t ring_read(uint8_t *dst, size_t n)
{
    if (!s_ring) return 0;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t used = s_ring_head - s_ring_tail;
    if (n > used) n = used;
    uint32_t idx = s_ring_tail & (RING_SIZE - 1);
    size_t first = RING_SIZE - idx;
    if (first > n) first = n;
    memcpy(dst, s_ring + idx, first);
    if (n > first) memcpy(dst + first, s_ring, n - first);
    s_ring_tail += (uint32_t)n;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    xSemaphoreGive(s_space_ready);
    return n;
}

static void ring_reset(void)
{
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_ring_head = s_ring_tail = 0;
    s_prebuffered = false;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
}

static bool ring_prebuffered(void)
{
    bool ready;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    ready = s_prebuffered;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    return ready;
}

static void ring_set_prebuffered(bool ready)
{
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_prebuffered = ready;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    if (ready) wake_writer();
}

static bool config_pending(void)
{
    bool pending;
    if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    pending = s_cfg_pending;
    if (s_ring_lock) xSemaphoreGive(s_ring_lock);
    return pending;
}

/* 只改内部状态、不发 GENA 事件：SetURI 之后紧接 Play 时用，
 * 否则 App 会先收到 STOPPED 事件，把界面翻回“暂停”。 */
static void set_state_quiet(ap_state_t st)
{
    s_state = st;
    wake_writer();
    if (st != AP_PLAYING) {
        ring_set_prebuffered(false);
    }
}

static void set_state(ap_state_t st)
{
    if (s_state == st) {
        return;
    }
    s_state = st;
    wake_writer();
    if (st == AP_STOPPED && !s_ext_active) {
        arbiter_dlna_playing(false);   /* 只有真正停止才释放；TRANSITIONING/PAUSED 不算 */
    }
    if (st != AP_PLAYING) {
        ring_set_prebuffered(false);
    }
    if (s_on_change) {
        s_on_change();
    }
}

/* ---------------- I2S ---------------- */

static esp_err_t i2s_reinit(uint32_t hz, int bits)
{
    if (s_tx) {
        i2s_channel_disable(s_tx);
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }

    /* 24bit 不用 I2S_DATA_BIT_WIDTH_24BIT：IDF 那个模式是 3 字节紧凑排布，
     * 而 dr_flac/WAV 的 24bit 数据是左对齐的 4 字节。直接用 32bit 时隙承载
     * 左对齐数据，零转换、无错位，DAC 端依然只有 24 位有效。 */
    i2s_data_bit_width_t bw = (bits > 16) ? I2S_DATA_BIT_WIDTH_32BIT
                                          : I2S_DATA_BIT_WIDTH_16BIT;

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num  = I2S_DMA_DESC;
    chan_cfg.dma_frame_num = I2S_DMA_FRAME;
    chan_cfg.auto_clear    = true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "new_channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(bw, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)PIN_I2S_BCLK,
            .ws   = (gpio_num_t)PIN_I2S_LRC,
            .dout = (gpio_num_t)PIN_I2S_DIN,
            .din  = I2S_GPIO_UNUSED,
        },
    };
    esp_err_t err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_tx);
    }
    if (err != ESP_OK) {
        /* 失败时把半初始化的通道删掉，否则 writer 会一直对着未使能的通道写 */
        i2s_del_channel(s_tx);
        s_tx = NULL;
        ESP_LOGE(TAG, "I2S 初始化失败 @ %u Hz / %d bit (%d)", (unsigned)hz, bits, err);
        return err;
    }

    s_hz   = hz;
    s_bits = bits;
    ESP_LOGI(TAG, "I2S @ %u Hz / %d bit", (unsigned)hz, bits);
    return ESP_OK;
}

/* ---------------- 输出任务 ---------------- */

static uint8_t s_outbuf[WRITE_CHUNK];

static void apply_volume(void *buf, int bytes, int bits)
{
    int vol;
    bool mute;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    vol  = s_vol;
    mute = s_mute;
    xSemaphoreGive(s_lock);

    if (mute || vol == 0) {
        memset(buf, 0, (size_t)bytes);
        return;
    }
    if (vol >= 100) {
        return;
    }
    if (bits <= 16) {
        int16_t *pcm = (int16_t *)buf;
        int samples = bytes / 2;
        for (int i = 0; i < samples; i++) {
            pcm[i] = (int16_t)((int32_t)pcm[i] * vol / 100);
        }
    } else {
        int32_t *pcm = (int32_t *)buf;
        int samples = bytes / 4;
        for (int i = 0; i < samples; i++) {
            pcm[i] = (int32_t)(((int64_t)pcm[i] * vol) / 100);
        }
    }
}

static void writer_task(void *arg)
{
    bool starving = false;
    uint32_t stat_tick = xTaskGetTickCount();
    uint32_t stat_bytes = 0;
    uint32_t stat_under = 0;
    TickType_t empty_since = 0;
    bool empty = false;

    for (;;) {
        if (s_state != AP_PLAYING && !s_draining) {
            empty = false;
            starving = false;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        uint32_t cfg = 0;
        if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        cfg = s_req_cfg;
        s_req_cfg = 0;
        bool force = s_cfg_force;
        s_cfg_force = false;
        if (s_ring_lock) xSemaphoreGive(s_ring_lock);
        if (cfg) {
            empty = false;
            /* 若期间来了更新请求，以最新配置为准，避免丢掉末次配置。 */
            for (;;) {
                uint32_t nhz = cfg >> 8;
                int nb = (int)(cfg & 0xFF);
                if (force || !s_tx || nhz != s_hz || nb != s_bits) {
                    ESP_LOGI(TAG, "I2S 重配(force=%d): %u Hz / %d bit",
                             (int)force, (unsigned)nhz, nb);
                    ring_reset();
                    esp_err_t cfg_err = i2s_reinit(nhz, nb);
                    if (cfg_err != ESP_OK) {
                        ESP_LOGE(TAG, "I2S 重配失败，等待后续配置请求");
                        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
                        if (!s_req_cfg) s_last_cfg = 0;
                        xSemaphoreGive(s_ring_lock);
                    }
                }
                if (s_ring_lock) xSemaphoreTake(s_ring_lock, portMAX_DELAY);
                uint32_t next_cfg = s_req_cfg;
                s_req_cfg = 0;
                force = s_cfg_force;
                s_cfg_force = false;
                if (!next_cfg) s_cfg_pending = false;
                if (s_ring_lock) xSemaphoreGive(s_ring_lock);
                if (!next_cfg) break;
                cfg = next_cfg;
            }
            xSemaphoreGive(s_space_ready);
        }
        if (!s_tx) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        uint32_t now = xTaskGetTickCount();
        if (now - stat_tick >= pdMS_TO_TICKS(5000)) {
            uint32_t ms = (now - stat_tick) * portTICK_PERIOD_MS;
            ESP_LOGI(TAG, "stat: %u B/s (期望 %u) ring=%u under=%u hz=%u %dbit ch=%d pos=%lums",
                     (unsigned)(stat_bytes * 1000 / (ms ? ms : 1)),
                     (unsigned)(s_hz * 2 * (uint32_t)(s_bits > 16 ? 4 : 2)),
                     (unsigned)ring_used(),
                     (unsigned)stat_under, (unsigned)s_hz, s_bits, s_nch,
                     (unsigned long)s_pos_ms);
            stat_tick = now;
            stat_bytes = 0;
            stat_under = 0;
        }

        uint32_t used = ring_used();
        if (s_state == AP_PLAYING && !s_ext_active && !s_draining && used == 0) {
            if (!empty) {
                empty = true;
                empty_since = now;
            } else if ((TickType_t)(now - empty_since) >= pdMS_TO_TICKS(5000)) {
                ESP_LOGW(TAG, "5 秒无数据，判定 DLNA 源已断开，停止播放");
                empty = false;
                (void)post(CMD_STOP, 0, NULL, NULL);
            }
        } else {
            empty = false;
        }
        if (s_ext_drain && used == 0) {
            s_ext_drain = false;
            s_draining = false;
            s_ext_active = false;
            ap_state_t prev = s_ext_prev_state;
            ESP_LOGI(TAG, "外部音频结束，恢复 DLNA 状态 %d", (int)prev);
            if (prev == AP_PLAYING) {
                set_state_quiet(AP_PAUSED);
                (void)post(CMD_PLAY, 0, NULL, NULL);
            } else {
                set_state(prev);
            }
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        if (!ring_prebuffered()) {
            uint32_t threshold = RING_PREBUFFER;
            xSemaphoreTake(s_ring_lock, portMAX_DELAY);
            bool usb = s_ext_active && s_ext_usb;
            xSemaphoreGive(s_ring_lock);
            if (usb) {
                threshold = (s_hz * USB_PREBUFFER_MS / 1000u) * (s_bits > 16 ? 8u : 4u);
            }
            if (used < threshold) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
                continue;
            }
            ring_set_prebuffered(true);
        }

        size_t n = (used > WRITE_CHUNK) ? WRITE_CHUNK : used;
        n &= ~(size_t)3;
        if (!n || (n < WRITE_CHUNK / 2 && !s_draining)) {
            if (!starving) {
                starving = true;
                stat_under++;
                ESP_LOGW(TAG, "underrun, ring=%u", (unsigned)used);
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
            continue;
        }
        starving = false;

        n = ring_read(s_outbuf, n);
        apply_volume(s_outbuf, (int)n, s_bits);

        size_t written = 0;
        esp_err_t write_err = i2s_channel_write(s_tx, s_outbuf, n, &written, 1000);
        if (write_err != ESP_OK) {
            ESP_LOGW(TAG, "i2s write failed: %s", esp_err_to_name(write_err));
            if (s_draining) ring_reset();
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        stat_bytes += (uint32_t)written;
    }
}

/* ---------------- HTTP ---------------- */

static void close_client(void)
{
    if (s_client) {
        esp_http_client_close(s_client);
        esp_http_client_cleanup(s_client);
        s_client = NULL;
    }
}

/* 打开（或带 Range 重开）连接。<0 表示失败；>=0 为 Content-Length（未知时为 0）。
 * 注意：header 只在这里 fetch 一次，调用方不要再 fetch（重复 fetch 会让
 * esp_http_client 把 body 反复 realloc 缓存，最终耗光堆）。 */
static int64_t open_http_once(uint32_t offset, bool *retry)
{
    close_client();
    *retry = false;
    TickType_t start = xTaskGetTickCount();

    esp_http_client_config_t cfg = {
        .url                   = s_url,
        .timeout_ms            = HTTP_CONNECT_MS,
        .buffer_size           = 4096,
        .buffer_size_tx        = 1024,
        .disable_auto_redirect = false,
        .keep_alive_enable     = false,
    };
    s_client = esp_http_client_init(&cfg);
    if (!s_client) {
        return -1;
    }
    char range[48];
    snprintf(range, sizeof(range), "bytes=%u-", (unsigned)offset);
    if (offset > 0) {
        esp_http_client_set_header(s_client, "Range", range);
    }
    esp_http_client_set_header(s_client, "User-Agent", "ESP32-DMR/1.0 UPnP/1.0 DLNADOC/1.50");
    esp_http_client_set_header(s_client, "Connection", "close");

    esp_err_t err = esp_http_client_open(s_client, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "open@%u connect failed: %s errno=%d elapsed=%ums", (unsigned)offset,
                 esp_err_to_name(err), esp_http_client_get_errno(s_client),
                 (unsigned)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS));
        *retry = err == ESP_ERR_HTTP_CONNECT || err == ESP_ERR_TIMEOUT;
        close_client();
        return -1;
    }
    int64_t len = esp_http_client_fetch_headers(s_client);
    int status = esp_http_client_get_status_code(s_client);
    if (len < 0) {
        ESP_LOGW(TAG, "open@%u headers failed: %lld status=%d elapsed=%ums", (unsigned)offset,
                 (long long)len, status, (unsigned)((xTaskGetTickCount() - start) * portTICK_PERIOD_MS));
        *retry = status == 0;
        close_client();
        return -1;
    }
    if ((offset == 0 && status != 200 && status != 206) ||
        (offset > 0 && status != 206)) {
        ESP_LOGE(TAG, "open@%u HTTP %d（Range 请求必须返回 206）",
                 (unsigned)offset, status);
        close_client();
        return -1;
    }
    esp_http_client_set_timeout_ms(s_client, HTTP_READ_MS);
    if (offset) {
        ESP_LOGI(TAG, "reopen Range bytes=%u- status=%d len=%lld",
                 (unsigned)offset, status, (long long)len);
    }
    return len;
}

static int64_t reopen_at(uint32_t offset)
{
    bool retry;
    return open_http_once(offset, &retry);
}

/* 仅解码任务访问 HTTP 句柄。新请求成功前保留旧连接和已解码数据。 */
static bool seek_http(uint32_t offset)
{
    esp_http_client_handle_t old = s_client;
    s_client = NULL;
    if (reopen_at(offset) < 0) {
        s_client = old;
        return false;
    }
    if (old) esp_http_client_cleanup(old);
    s_zero_reads = 0;
    return true;
}

static void media_release(void);
static void ogg_close(void);

static void close_stream(void)
{
    close_client();
    media_release();
    ogg_close();
    if (s_flac) {
        drflac_close(s_flac);
        s_flac = NULL;
    }
    s_mode = DEC_NONE;
    s_stream_open = false;
    s_mp3len = 0;
    s_flac_pos = 0;
    s_flac_prefix_len = 0;
}

/* ---------------- FLAC 回调 ---------------- */

static size_t flac_read_cb(void *ud, void *buf, size_t bytes)
{
    if (!s_client || bytes == 0) {
        return 0;
    }
    char *out = (char *)buf;
    size_t done = 0;
    if (s_flac_pos < s_flac_prefix_len) {
        done = s_flac_prefix_len - s_flac_pos;
        if (done > bytes) done = bytes;
        memcpy(out, s_flac_prefix + s_flac_pos, done);
    }
    int zeros = 0;
    while (done < bytes) {
        int n = esp_http_client_read(s_client, out + done, (int)(bytes - done));
        if (n < 0) {
            break;
        }
        if (n == 0) {
            if (esp_http_client_is_complete_data_received(s_client) || ++zeros >= 25) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        zeros = 0;
        done += (size_t)n;
    }
    s_flac_pos += (uint32_t)done;
    s_rx_bytes += (int64_t)done;
    return done;
}

static drflac_bool32 flac_tell_cb(void *ud, drflac_int64 *pCursor)
{
    if (pCursor) {
        *pCursor = (drflac_int64)s_flac_pos;
    }
    return 1;
}

static drflac_bool32 flac_seek_cb(void *ud, int offset, drflac_seek_origin origin)
{
    /* A streaming reader cannot seek past the last byte for a size probe. */
    if (origin == DRFLAC_SEEK_END) return 0;
    int64_t target = (origin == DRFLAC_SEEK_SET)
                     ? offset : (int64_t)s_flac_pos + offset;
    if (target < 0 || target > UINT32_MAX || (s_total_bytes > 0 && target >= s_total_bytes)) {
        return 0;
    }
    if ((uint32_t)target == s_flac_pos) {
        return 1;
    }

    if (target > (int64_t)s_flac_pos && s_flac_pos >= s_flac_prefix_len &&
        (target - (int64_t)s_flac_pos) <= 32768) {
        int64_t left = target - (int64_t)s_flac_pos;
        char tmp[512];
        while (left > 0) {
            int want = (int)((left > (int64_t)sizeof(tmp)) ? sizeof(tmp) : left);
            int n = esp_http_client_read(s_client, tmp, want);
            if (n <= 0) {
                return 0;
            }
            s_flac_pos += (uint32_t)n;
            left -= n;
        }
        return 1;
    }

    if (!seek_http((uint32_t)target)) {
        return 0;
    }
    s_flac_prefix_len = 0;
    s_flac_pos = (uint32_t)target;
    return 1;
}


/* ---------------- 通用 HTTP 辅助 ---------------- */

static void push_pcm(void *pcm, int samples_per_ch, int nch, int rate, int bits);

/* 读一段数据：0 不一定是 EOF，用 is_complete_data_received 判断 */
static int http_read_retry(void *buf, int want)
{
    for (int i = 0; i < 40; i++) {
        int n = esp_http_client_read(s_client, (char *)buf, want);
        if (n > 0) {
            s_rx_bytes += n;
            return n;
        }
        if (n < 0) {
            return n;
        }
        if (esp_http_client_is_complete_data_received(s_client)) {
            return 0;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return 0;
}

static bool http_skip(uint32_t n)
{
    uint8_t tmp[512];
    while (n > 0) {
        int want = (n > sizeof(tmp)) ? (int)sizeof(tmp) : (int)n;
        int got  = http_read_retry(tmp, want);
        if (got <= 0) {
            return false;
        }
        n -= (uint32_t)got;
    }
    return true;
}

/* ---------------- WAV ---------------- */

static int      s_wav_ch;
static int      s_wav_bits;
static bool     s_wav_float;
static uint32_t s_wav_rate;
static uint32_t s_wav_left;        /* data 区剩余字节 */
static uint64_t s_wav_data_off;    /* data 区起始绝对偏移（用于 seek） */
static uint32_t s_wav_total;       /* data 区总字节数 */

/* 已经读过 12 字节 RIFF 头，接着遍历 chunk 直到 data */
static bool wav_parse(void)
{
    uint8_t hdr[8];
    uint64_t pos = 12;

    for (int guard = 0; guard < 64; guard++) {
        if (http_read_retry(hdr, 8) != 8) {
            ESP_LOGE(TAG, "WAV 头读取失败");
            return false;
        }
        pos += 8;
        uint32_t sz = (uint32_t)hdr[4] | ((uint32_t)hdr[5] << 8) |
                      ((uint32_t)hdr[6] << 16) | ((uint32_t)hdr[7] << 24);

        if (!memcmp(hdr, "fmt ", 4)) {
            uint8_t f[40] = { 0 };
            int need = (sz > sizeof(f)) ? (int)sizeof(f) : (int)sz;
            if (http_read_retry(f, need) != need) {
                return false;
            }
            pos += (uint64_t)need;
            uint32_t skip = sz - (uint32_t)need + (sz & 1u);
            if (skip && !http_skip(skip)) {
                return false;
            }
            pos += skip;

            uint16_t tag  = (uint16_t)(f[0] | (f[1] << 8));
            s_wav_ch      = f[2] | (f[3] << 8);
            s_wav_rate    = (uint32_t)f[4] | ((uint32_t)f[5] << 8) |
                            ((uint32_t)f[6] << 16) | ((uint32_t)f[7] << 24);
            s_wav_bits    = f[14] | (f[15] << 8);
            s_wav_float   = (tag == 3);
            if (tag == 0xFFFE && sz >= 40) {          /* WAVE_FORMAT_EXTENSIBLE */
                uint16_t sub = (uint16_t)(f[24] | (f[25] << 8));
                s_wav_float = (sub == 3);
            }
            if (s_wav_ch <= 0 || s_wav_ch > 2 || s_wav_bits == 0) {
                ESP_LOGE(TAG, "WAV 参数不支持 ch=%d bits=%d", s_wav_ch, s_wav_bits);
                return false;
            }
        } else if (!memcmp(hdr, "data", 4)) {
            s_wav_left     = sz;
            s_wav_total    = sz;
            s_wav_data_off = pos;
            ESP_LOGI(TAG, "WAV %u Hz %d ch %d bit%s data=%u 字节",
                     (unsigned)s_wav_rate, s_wav_ch, s_wav_bits,
                     s_wav_float ? " float" : "", (unsigned)sz);
            return true;
        } else {
            uint32_t skip = sz + (sz & 1u);
            if (skip && !http_skip(skip)) {
                return false;
            }
            pos += skip;
        }
    }
    ESP_LOGE(TAG, "WAV 找不到 data 块");
    return false;
}

static bool pump_wav(void)
{
    if (s_wav_left == 0) {
        return false;
    }
    int frame_bytes = s_wav_ch * (s_wav_bits / 8);
    if (frame_bytes <= 0) {
        return false;
    }
    uint8_t tmp[4096];
    size_t pcm_capacity = (s_wav_bits > 16)
        ? sizeof(s_frame_pcm32) / sizeof(s_frame_pcm32[0])
        : sizeof(s_frame_pcm) / sizeof(s_frame_pcm[0]);
    size_t max_samples = (s_wav_ch == 1) ? pcm_capacity / 2 : pcm_capacity;
    size_t max_bytes = max_samples * (size_t)frame_bytes;
    int want = (int)(sizeof(tmp) - sizeof(tmp) % (size_t)frame_bytes);
    if ((size_t)want > max_bytes) {
        want = (int)(max_bytes - max_bytes % (size_t)frame_bytes);
    }
    if ((uint32_t)want > s_wav_left) {
        want = (int)(s_wav_left - s_wav_left % (uint32_t)frame_bytes);
    }
    if (want <= 0) {
        s_wav_left = 0;
        return false;
    }
    int n = http_read_retry(tmp, want);
    if (n <= 0) {
        return false;
    }
    n -= n % frame_bytes;
    s_wav_left -= (uint32_t)n;

    int samples;
    int out_bits = 16;
    if (s_wav_bits == 16) {
        memcpy(s_frame_pcm, tmp, (size_t)n);
        samples = n / 2;
    } else if (s_wav_bits == 8) {
        samples = n;
        for (int i = 0; i < n; i++) {
            s_frame_pcm[i] = (int16_t)(((int)tmp[i] - 128) << 8);
        }
    } else if (s_wav_bits == 24) {
        /* 小端 3 字节，左对齐塞进 32bit 容器，保持完整 24bit 精度 */
        samples = n / 3;
        out_bits = 24;
        for (int i = 0; i < samples; i++) {
            const uint8_t *b = tmp + i * 3;
            s_frame_pcm32[i] = ((int32_t)b[2] << 24) | ((int32_t)b[1] << 16) | ((int32_t)b[0] << 8);
        }
    } else if (s_wav_bits == 32) {
        samples = n / 4;
        out_bits = 32;
        if (s_wav_float) {
            for (int i = 0; i < samples; i++) {
                float f;
                memcpy(&f, tmp + i * 4, 4);
                if (f > 1.0f) f = 1.0f;
                if (f < -1.0f) f = -1.0f;
                s_frame_pcm32[i] = (int32_t)(f * 2147483520.0f);
            }
        } else {
            memcpy(s_frame_pcm32, tmp, (size_t)n);
        }
    } else {
        return false;
    }
    if (samples < s_wav_ch) {
        return true;
    }
    s_nch = s_wav_ch;
    if (out_bits <= 16) {
        push_pcm(s_frame_pcm, samples / s_wav_ch, s_wav_ch, (int)s_wav_rate, 16);
    } else {
        push_pcm(s_frame_pcm32, samples / s_wav_ch, s_wav_ch, (int)s_wav_rate, out_bits);
    }
    return true;
}

/* ---------------- AAC (MP4/m4a) ---------------- */

#define AAC_MAX_BYTES  (12u * 1024 * 1024)
#define AAC_PCM_BYTES  (4096 * 2)

static uint8_t      *s_media;      /* 整个 m4a，放 PSRAM */
static size_t        s_media_len;
static MP4D_demux_t  s_mp4;
static bool          s_mp4_ok;
static int           s_mp4_tr = -1;
static unsigned      s_mp4_sample;
static void         *s_aac;
static int16_t      *s_aac_pcm;
static int           s_aac_ch;
static uint32_t      s_aac_rate;

/* minimp4 的回调约定：返回 0 表示成功，非 0 表示失败（不是返回字节数） */
static int mp4_read_cb(int64_t offset, void *buffer, size_t size, void *token)
{
    if (offset < 0 || (size_t)offset + size > s_media_len) {
        return -1;
    }
    memcpy(buffer, s_media + (size_t)offset, size);
    return 0;
}

/* AudioSpecificConfig: 取采样率与声道数，判断是否 HE-AAC(SBR) */
static void parse_asc(const uint8_t *d, unsigned n, uint32_t *rate, int *ch, bool *he)
{
    static const uint32_t sr[16] = { 96000, 88200, 64000, 48000, 44100, 32000,
                                     24000, 22050, 16000, 12000, 11025, 8000, 7350, 0, 0, 0 };
    *rate = 44100;
    *ch   = 2;
    *he   = false;
    if (n < 2) {
        return;
    }
    int aot = d[0] >> 3;
    int idx = ((d[0] & 0x07) << 1) | (d[1] >> 7);
    int cfg = (d[1] >> 3) & 0x0F;
    if (idx < 16 && sr[idx]) {
        *rate = sr[idx];
    }
    if (cfg >= 1 && cfg <= 7) {
        *ch = cfg;
    }
    *he = (aot == 5 || aot == 29);
}

static bool open_aac(void)
{
    int64_t total = s_total_bytes;
    if (total <= 0 || total > (int64_t)AAC_MAX_BYTES) {
        ESP_LOGE(TAG, "m4a 大小异常 %lld（上限 %u）", (long long)total, (unsigned)AAC_MAX_BYTES);
        return false;
    }
    if (reopen_at(0) < 0) {
        return false;
    }

    s_media = heap_caps_malloc((size_t)total, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_media) {
        s_media = heap_caps_malloc((size_t)total, MALLOC_CAP_8BIT);
    }
    if (!s_media) {
        ESP_LOGE(TAG, "内存不足，无法缓存 m4a（%lld 字节）", (long long)total);
        return false;
    }

    size_t got = 0;
    TickType_t t0 = xTaskGetTickCount();
    while (got < (size_t)total) {
        int n = esp_http_client_read(s_client, (char *)s_media + got,
                                     (int)((size_t)total - got));
        if (n > 0) {
            got += (size_t)n;
            s_rx_bytes += n;
            t0 = xTaskGetTickCount();
            continue;
        }
        if (n < 0 || esp_http_client_is_complete_data_received(s_client)) {
            break;
        }
        if (xTaskGetTickCount() - t0 > pdMS_TO_TICKS(15000)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    close_client();

    if (got < 1024) {
        ESP_LOGE(TAG, "m4a 只读到 %u 字节", (unsigned)got);
        return false;
    }
    s_media_len = got;

    if (!MP4D_open(&s_mp4, mp4_read_cb, NULL, (int64_t)s_media_len)) {
        ESP_LOGE(TAG, "MP4 解析失败");
        return false;
    }
    s_mp4_ok = true;

    s_mp4_tr = -1;
    for (unsigned i = 0; i < s_mp4.track_count; i++) {
        if (s_mp4.track[i].handler_type == MP4D_HANDLER_TYPE_SOUN) {
            s_mp4_tr = (int)i;
            break;
        }
    }
    if (s_mp4_tr < 0) {
        ESP_LOGE(TAG, "MP4 里没有音频轨");
        return false;
    }

    MP4D_track_t *tr = &s_mp4.track[s_mp4_tr];
    bool he = false;
    parse_asc(tr->dsi, tr->dsi_bytes, &s_aac_rate, &s_aac_ch, &he);

    esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    cfg.sample_rate     = s_aac_rate;
    cfg.channel         = (uint8_t)s_aac_ch;
    cfg.bits_per_sample = 16;
    cfg.no_adts_header  = true;          /* m4a 里是裸 AAC 帧 */
    cfg.aac_plus_enable = he;
    if (esp_aac_dec_open(&cfg, sizeof(cfg), &s_aac) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "AAC 解码器打开失败");
        return false;
    }

    s_aac_pcm = heap_caps_malloc(AAC_PCM_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_aac_pcm) {
        s_aac_pcm = heap_caps_malloc(AAC_PCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_aac_pcm) {
        ESP_LOGE(TAG, "AAC PCM 缓冲分配失败");
        return false;
    }

    s_mp4_sample = 1;
    if (s_mp4.timescale) {
        uint64_t dur = ((uint64_t)s_mp4.duration_hi << 32) | s_mp4.duration_lo;
        s_dur_ms = (uint32_t)(dur * 1000 / s_mp4.timescale);
    }
    request_cfg(s_aac_rate, 16);
    s_nch    = s_aac_ch;
    ESP_LOGI(TAG, "AAC %u Hz %d ch%s 时长 %lu ms 帧数 %u",
             (unsigned)s_aac_rate, s_aac_ch, he ? " (HE)" : "",
             (unsigned long)s_dur_ms, (unsigned)tr->sample_count);
    return true;
}

static void media_release(void)
{
    if (s_aac) {
        esp_aac_dec_close(s_aac);
        s_aac = NULL;
    }
    if (s_aac_pcm) {
        free(s_aac_pcm);
        s_aac_pcm = NULL;
    }
    if (s_mp4_ok) {
        MP4D_close(&s_mp4);
        s_mp4_ok = false;
    }
    if (s_media) {
        heap_caps_free(s_media);
        s_media = NULL;
    }
    s_media_len  = 0;
    s_mp4_tr     = -1;
    s_mp4_sample = 0;
}

static bool pump_aac(void)
{
    MP4D_track_t *tr = &s_mp4.track[s_mp4_tr];
    if (s_mp4_sample > tr->sample_count) {
        return false;
    }
    unsigned bytes = 0, dts = 0, pts = 0, dur = 0;
    int sync = 0;
    MP4D_file_offset_t off = MP4D_frame_offset(&s_mp4, (unsigned)s_mp4_tr, s_mp4_sample,
                                               &bytes, &dts, &pts, &dur, &sync);
    if (bytes == 0 || (size_t)off + bytes > s_media_len) {
        s_mp4_sample++;
        return true;
    }

    esp_audio_dec_in_raw_t raw = {
        .buffer = s_media + (size_t)off,
        .len    = bytes,
    };
    esp_audio_dec_out_frame_t out = {
        .buffer = (uint8_t *)s_aac_pcm,
        .len    = AAC_PCM_BYTES,
    };
    esp_audio_dec_info_t info = { 0 };
    esp_audio_err_t err = esp_aac_dec_decode(s_aac, &raw, &out, &info);
    s_mp4_sample++;

    if (err != ESP_AUDIO_ERR_OK || out.decoded_size == 0) {
        return true;                        /* 单帧坏掉就跳过 */
    }
    int nch = info.channel ? info.channel : s_aac_ch;
    if (nch > 2) {
        nch = 2;
    }
    uint32_t rate = info.sample_rate ? info.sample_rate : s_aac_rate;
    int samples = (int)(out.decoded_size / (2 * (uint32_t)nch));
    if (samples <= 0) {
        return true;
    }
    s_nch = nch;
    push_pcm(s_aac_pcm, samples, nch, (int)rate, 16);
    if (s_state != AP_PLAYING || uxQueueMessagesWaiting(s_q) > 0) {
        return true;                        /* 让主循环处理命令 */
    }
    return true;
}

/* ---------------- OGG 容器（Vorbis） ----------------
 * 没有用 esp_audio_simple_dec 的 OGG 通道：它一次调用会把页里多个 packet 的字节
 * 一起算进 consumed，却只解出第一个，实测 45 秒的样本只放出 32 秒。
 * 这里自己按 OGG 页拆包，每个 packet 逐一交给 vorbis 解码器，做到不丢包。
 */

#define OGG_BUF_SZ   (96 * 1024)
#define OGG_PKT_MAX  (48 * 1024)
#define OGG_PCM_SZ   (64 * 1024)

static uint8_t  *s_ogg_buf;          /* 原始字节累积，PSRAM */
static size_t    s_ogg_len;
static uint8_t  *s_ogg_pkt;          /* 正在拼的 packet（可能跨页） */
static size_t    s_ogg_pkt_len;
static int16_t  *s_ogg_pcm;
static void     *s_vorbis;
static uint8_t  *s_ogg_ident;
static uint32_t  s_ogg_ident_len;
static uint8_t  *s_ogg_setup;
static uint32_t  s_ogg_setup_len;
static int       s_ogg_hdr_cnt;      /* 0..3，收满 3 个头才开始解音频 */
static uint32_t  s_ogg_rate;
static int       s_ogg_src_ch = 1;   /* identification header 里声明的源声道数 */
static uint64_t  s_ogg_total_samples;
static uint32_t  s_ogg_in, s_ogg_out, s_ogg_pkts, s_ogg_pages, s_ogg_badpkt;
static bool      s_ogg_logged;
static uint64_t  s_ogg_align_granule;   /* seek 后第一页的 granule，用来校准播放位置 */

/* 读流尾部最后一个 OGG 页，返回 granule position（累计采样数）。
 * 不用解码就能得到精确总时长；服务器不支持 Range 时返回 0。 */
static uint64_t ogg_probe_last_granule(void)
{
    const uint32_t TAIL = 32 * 1024;
    if (s_total_bytes <= 64) {
        return 0;
    }
    uint32_t start = (s_total_bytes > (int64_t)TAIL) ? (uint32_t)(s_total_bytes - TAIL) : 0;
    if (reopen_at(start) < 0) {
        return 0;
    }

    uint8_t *buf = heap_caps_malloc(TAIL, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        buf = heap_caps_malloc(TAIL, MALLOC_CAP_8BIT);
    }
    if (!buf) {
        close_client();
        return 0;
    }

    size_t got = 0;
    TickType_t t0 = xTaskGetTickCount();
    while (got < TAIL) {
        int n = esp_http_client_read(s_client, (char *)buf + got, (int)(TAIL - got));
        if (n > 0) {
            got += (size_t)n;
            t0 = xTaskGetTickCount();
            continue;
        }
        if (n < 0 || esp_http_client_is_complete_data_received(s_client)) {
            break;
        }
        if (xTaskGetTickCount() - t0 > pdMS_TO_TICKS(3000)) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    close_client();

    uint64_t granule = 0;
    size_t i = (got > 32) ? got - 32 : 0;
    while (i-- > 0) {
        if (memcmp(buf + i, "OggS", 4) != 0 || i + 14 > got || buf[i + 4] != 0) {
            continue;
        }
        uint64_t g = 0;
        memcpy(&g, buf + i + 6, 8);         /* 小端 */
        if (g != 0 && g != UINT64_MAX) {
            granule = g;
            break;
        }
    }
    free(buf);
    return granule;
}

static void ogg_close(void)
{
    if (s_vorbis) {
        esp_vorbis_dec_close(s_vorbis);
        s_vorbis = NULL;
    }
    s_ogg_len      = 0;
    s_ogg_pkt_len  = 0;
    s_ogg_hdr_cnt  = 0;
    s_ogg_ident_len = 0;
    s_ogg_setup_len = 0;
}

static bool ogg_open_vorbis(void)
{
    if (s_vorbis) {
        esp_vorbis_dec_close(s_vorbis);
        s_vorbis = NULL;
    }
    esp_vorbis_dec_cfg_t cfg = {
        .info_header  = s_ogg_ident + 7,
        .info_size    = s_ogg_ident_len > 7 ? s_ogg_ident_len - 7 : 0,
        .setup_header = s_ogg_setup + 7,
        .setup_size   = s_ogg_setup_len > 7 ? s_ogg_setup_len - 7 : 0,
    };
    if (esp_vorbis_dec_open(&cfg, sizeof(cfg), &s_vorbis) != ESP_AUDIO_ERR_OK) {
        s_vorbis = NULL;
        ESP_LOGE(TAG, "Vorbis 解码器打开失败");
        return false;
    }
    return true;
}

static void ogg_pkt_append(const uint8_t *p, size_t n)
{
    if (s_ogg_pkt_len + n > OGG_PKT_MAX) {
        s_ogg_pkt_len = 0;                  /* 异常超长，丢弃重来 */
        return;
    }
    memcpy(s_ogg_pkt + s_ogg_pkt_len, p, n);
    s_ogg_pkt_len += n;
}

static void ogg_handle_packet(uint8_t *p, size_t len)
{
    if (len == 0) {
        return;
    }
    s_ogg_pkts++;

    if (s_ogg_hdr_cnt < 3) {
        if (len < 7 || memcmp(p + 1, "vorbis", 6) != 0) {
            ESP_LOGE(TAG, "OGG 里不是 Vorbis 流（不支持 Opus/FLAC in OGG）");
            s_ogg_hdr_cnt = 3;
            return;
        }
        if (p[0] == 0x01 && len <= OGG_PKT_MAX) {
            memcpy(s_ogg_ident, p, len);
            s_ogg_ident_len = (uint32_t)len;
            s_ogg_hdr_cnt = 1;
            /* 0x01 + "vorbis"(6) + version(4) + channels(1) + rate(4) */
            if (len >= 16) {
                int ch = p[11];
                uint32_t rt = (uint32_t)p[12] | ((uint32_t)p[13] << 8) |
                              ((uint32_t)p[14] << 16) | ((uint32_t)p[15] << 24);
                if (rt) {
                    s_ogg_rate = rt;
                    request_cfg(rt, 16);
                }
                s_ogg_src_ch = (ch >= 1 && ch <= 2) ? ch : 1;
                ESP_LOGI(TAG, "ident: %d ch %u Hz", ch, (unsigned)rt);
            }
        } else if (p[0] == 0x03) {
            if (s_ogg_hdr_cnt < 2) {
                s_ogg_hdr_cnt = 2;
            }
        } else if (p[0] == 0x05 && len <= OGG_PKT_MAX) {
            ESP_LOGI(TAG, "setup %u 字节: %02X %02X %02X %02X", (unsigned)len, p[0], p[1], p[2], p[3]);
            memcpy(s_ogg_setup, p, len);
            s_ogg_setup_len = (uint32_t)len;
            s_ogg_hdr_cnt = 3;
            if (!ogg_open_vorbis()) {
                return;
            }
            ESP_LOGI(TAG, "Vorbis 头已就绪（ident %u / setup %u 字节）",
                     (unsigned)s_ogg_ident_len, (unsigned)s_ogg_setup_len);
        }
        return;
    }

    if (!s_vorbis || !s_ogg_pcm) {
        return;
    }

    esp_audio_dec_in_raw_t raw = { .buffer = p, .len = (uint32_t)len };
    esp_audio_dec_out_frame_t out = { .buffer = (uint8_t *)s_ogg_pcm, .len = OGG_PCM_SZ };
    esp_audio_dec_info_t info = { 0 };
    esp_audio_err_t err = esp_vorbis_dec_decode(s_vorbis, &raw, &out, &info);
    if (err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
        ESP_LOGW(TAG, "vorbis 输出缓冲不足 need=%u", (unsigned)out.needed_size);
        s_ogg_badpkt++;
        return;
    }
    if (err != ESP_AUDIO_ERR_OK || out.decoded_size == 0) {
        s_ogg_badpkt++;
        return;
    }
    s_ogg_out += out.decoded_size;

    /* 解码器输出的声道数以 ident 头为准：info.channel 在单声道源上会误报 2，
     * 按 2 去算采样数会让进度和播放速度都变成两倍。 */
    int nch = s_ogg_src_ch;
    if (nch > 2 || nch < 1) {
        nch = 2;
    }
    uint32_t rate = info.sample_rate ? info.sample_rate : s_ogg_rate;
    int samples = (int)(out.decoded_size / (2 * (uint32_t)nch));
    if (samples <= 0) {
        return;
    }

    if (rate == 0) {
        rate = s_ogg_rate;
    } else if (s_ogg_rate == 0) {
        s_ogg_rate = rate;
        request_cfg(rate, 16);
    }
    if (!s_ogg_logged && rate) {
        s_ogg_logged = true;
        if (s_ogg_total_samples) {
            s_dur_ms = (uint32_t)(s_ogg_total_samples * 1000 / (uint64_t)rate);
        }
        ESP_LOGI(TAG, "OGG Vorbis %u Hz %d ch 时长 %lu ms",
                 (unsigned)rate, nch, (unsigned long)s_dur_ms);
    }

    s_nch = nch;
    push_pcm(s_ogg_pcm, samples, nch, (int)rate, 16);
}

/* 把缓冲里所有完整的 OGG 页拆成 packet 处理掉 */
static void ogg_parse_pages(void)
{
    int guard = 0;
    while (s_ogg_len >= 27 && guard++ < 512) {
        if (s_state != AP_PLAYING && s_state != AP_TRANSITIONING) {
            break;                          /* 暂停/停止：处理完当前页就交给主循环 */
        }
        if (memcmp(s_ogg_buf, "OggS", 4) != 0) {
            size_t k = 1;
            while (k + 4 <= s_ogg_len && memcmp(s_ogg_buf + k, "OggS", 4) != 0) {
                k++;
            }
            if (k + 4 > s_ogg_len) {
                k = (s_ogg_len > 3) ? s_ogg_len - 3 : s_ogg_len;
            }
            memmove(s_ogg_buf, s_ogg_buf + k, s_ogg_len - k);
            s_ogg_len -= k;
            return;                         /* 等更多数据 */
        }

        int nsegs = s_ogg_buf[26];
        if (s_ogg_len < (size_t)(27 + nsegs)) {
            break;
        }
        size_t payload = 0;
        for (int i = 0; i < nsegs; i++) {
            payload += s_ogg_buf[27 + i];
        }
        size_t total = 27 + (size_t)nsegs + payload;
        if (s_ogg_len < total) {
            break;                          /* 页还没收全 */
        }

        uint8_t  htype = s_ogg_buf[5];
        uint64_t gran  = 0;
        memcpy(&gran, s_ogg_buf + 6, 8);

        /* 页首是续包但我们手上没有前半段（seek 落到页中间），丢掉这个不完整的包 */
        bool skip_first = (htype & 0x01) && (s_ogg_pkt_len == 0);
        if (!(htype & 0x01)) {
            s_ogg_pkt_len = 0;
        }

        size_t off = 27 + (size_t)nsegs;
        for (int i = 0; i < nsegs; i++) {
            size_t lace = s_ogg_buf[27 + i];
            if (off + lace > total) {
                break;
            }
            if (skip_first) {
                off += lace;
                if (lace < 255) {
                    skip_first = false;
                }
                continue;
            }
            ogg_pkt_append(s_ogg_buf + off, lace);
            off += lace;
            if (lace < 255) {
                ogg_handle_packet(s_ogg_pkt, s_ogg_pkt_len);
                s_ogg_pkt_len = 0;
                if (s_state != AP_PLAYING && s_state != AP_TRANSITIONING) {
                    /* 暂停/停止时不要再往下解，保留剩余数据 */
                    memmove(s_ogg_buf, s_ogg_buf + total, s_ogg_len - total);
                    s_ogg_len -= total;
                    return;
                }
            }
        }
        s_ogg_pages++;

        /* seek 落到某一页后，用这页的 granule（累计采样数）把时间轴对齐到真实位置，
         * 避免按平均码率估算带来的偏差。 */
        if (s_ogg_align_granule && s_ogg_rate && gran != 0 && gran != UINT64_MAX) {
            uint32_t t_end = (uint32_t)(s_ogg_align_granule * 1000 / s_ogg_rate);
            uint32_t f_ms  = (uint32_t)((uint64_t)s_frames * 1000 / s_ogg_rate);
            s_base_ms = (t_end > f_ms) ? (t_end - f_ms) : 0;
            s_pos_ms  = t_end;
            ESP_LOGI(TAG, "OGG 位置校准 -> %lu ms", (unsigned long)t_end);
            s_ogg_align_granule = 0;
        }

        memmove(s_ogg_buf, s_ogg_buf + total, s_ogg_len - total);
        s_ogg_len -= total;
    }
}

static bool ogg_open(void)
{
    static bool s_vorbis_reg;
    if (!s_vorbis_reg) {
        if (esp_vorbis_dec_register() != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(TAG, "Vorbis 解码器注册失败");
            return false;
        }
        s_vorbis_reg = true;
    }

    s_ogg_total_samples = ogg_probe_last_granule();
    if (reopen_at(0) < 0) {
        return false;
    }


    s_ogg_len       = 0;
    s_ogg_pkt_len   = 0;
    s_ogg_hdr_cnt   = 0;
    s_ogg_ident_len = 0;
    s_ogg_setup_len = 0;
    s_ogg_rate      = 0;
    s_ogg_src_ch    = 1;
    s_ogg_in = s_ogg_out = s_ogg_pkts = s_ogg_pages = s_ogg_badpkt = 0;
    s_ogg_logged = false;
    s_bitrate_kbps  = 0;

    if (!s_ogg_buf) {
        s_ogg_buf = heap_caps_malloc(OGG_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ogg_buf) {
            s_ogg_buf = heap_caps_malloc(OGG_BUF_SZ, MALLOC_CAP_8BIT);
        }
    }
    if (!s_ogg_pkt) {
        s_ogg_pkt = heap_caps_malloc(OGG_PKT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ogg_pkt) {
            s_ogg_pkt = heap_caps_malloc(OGG_PKT_MAX, MALLOC_CAP_8BIT);
        }
    }
    if (!s_ogg_pcm) {
        s_ogg_pcm = heap_caps_malloc(OGG_PCM_SZ, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!s_ogg_pcm) {
            s_ogg_pcm = heap_caps_malloc(OGG_PCM_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
    }
    if (!s_ogg_ident) {
        s_ogg_ident = heap_caps_malloc(OGG_PKT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_ogg_setup) {
        s_ogg_setup = heap_caps_malloc(OGG_PKT_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_ogg_buf || !s_ogg_pkt || !s_ogg_pcm || !s_ogg_ident || !s_ogg_setup) {
        ESP_LOGE(TAG, "OGG 缓冲分配失败");
        return false;
    }
    ESP_LOGI(TAG, "OGG 流已打开（总采样 %llu）", (unsigned long long)s_ogg_total_samples);
    return true;
}

static bool pump_ogg(void)
{
    if (!s_ogg_buf) {
        return false;
    }
    if (s_ogg_len >= OGG_BUF_SZ) {
        ogg_parse_pages();                  /* 先把已有的解掉腾空间 */
        if (s_ogg_len >= OGG_BUF_SZ) {
            ESP_LOGW(TAG, "ogg 缓冲仍然满，丢弃整块");
            s_ogg_len = 0;
        }
    }

    int n = esp_http_client_read(s_client, (char *)s_ogg_buf + s_ogg_len,
                                 (int)(OGG_BUF_SZ - s_ogg_len));
    if (n < 0) {
        ESP_LOGW(TAG, "read error %d", n);
        return false;
    }
    if (n == 0) {
        if (esp_http_client_is_complete_data_received(s_client)) {
            s_zero_reads = 0;
            /* 流读完了，但缓冲里可能还压着几十秒的数据：先解完再收尾，
             * 否则暂停/抖动之后恢复播放会直接从中间截断。 */
            if (s_ogg_len > 0) {
                ogg_parse_pages();
            }
            ESP_LOGW(TAG, "OGG EOF: in=%u out=%u 页=%u 包=%u 坏包=%u 残留=%u",
                     (unsigned)s_ogg_in, (unsigned)s_ogg_out, (unsigned)s_ogg_pages,
                     (unsigned)s_ogg_pkts, (unsigned)s_ogg_badpkt, (unsigned)s_ogg_len);
            return false;
        }
        if (++s_zero_reads >= 50) {
            ESP_LOGW(TAG, "连续超时，判定断流");
            s_zero_reads = 0;
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        return true;
    }
    s_zero_reads = 0;
    s_rx_bytes += n;
    s_ogg_in += (uint32_t)n;
    s_ogg_len += (size_t)n;

    ogg_parse_pages();
    return true;
}

/* OGG 没有索引，只能按平均码率估算字节位置，再从那里对齐到页边界。
 * 中间位置没有 Vorbis 头，需要用手上存好的 ident/setup 重建解码器。 */
static bool ogg_seek(uint32_t target_ms)
{
    if (!s_ogg_ident_len || !s_ogg_setup_len) {
        return false;
    }
    uint32_t off = 0;
    if (s_dur_ms > 0 && s_total_bytes > 0) {
        off = (uint32_t)((uint64_t)target_ms * (uint64_t)s_total_bytes / s_dur_ms);
    }
    if (reopen_at(off) < 0) {
        return false;
    }

    s_ogg_len     = 0;
    s_ogg_pkt_len = 0;

    bool found = false;
    for (int round = 0; round < 32 && !found && s_ogg_len < 16384; round++) {
        int n = esp_http_client_read(s_client, (char *)s_ogg_buf + s_ogg_len, 4096);
        if (n <= 0) {
            break;
        }
        size_t prev = s_ogg_len;
        s_ogg_len += (size_t)n;
        for (size_t i = prev; i + 4 <= s_ogg_len; i++) {
            if (memcmp(s_ogg_buf + i, "OggS", 4) == 0) {
                memmove(s_ogg_buf, s_ogg_buf + i, s_ogg_len - i);
                s_ogg_len -= i;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        ESP_LOGW(TAG, "OGG seek 找不到页边界");
        return false;
    }

    if (!ogg_open_vorbis()) {
        return false;
    }

    /* 记下这页的 granule，等它解完再校准时间轴 */
    if (s_ogg_len >= 14 && !memcmp(s_ogg_buf, "OggS", 4)) {
        uint64_t g = 0;
        memcpy(&g, s_ogg_buf + 6, 8);
        if (g != 0 && g != UINT64_MAX) {
            s_ogg_align_granule = g;
        }
    }

    s_frames   = 0;
    s_base_ms  = target_ms;
    s_pos_ms   = target_ms;
    s_rx_bytes = 0;
    ring_reset();
    ESP_LOGI(TAG, "OGG seek -> %lums (off %u)", (unsigned long)target_ms, (unsigned)off);
    return true;
}

/* ---------------- 打开流 ---------------- */

static int  mp3_frame_len(const uint8_t *h);

static bool open_stream(void)
{
    close_stream();
    ring_reset();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_url, s_uri, sizeof(s_url));
    xSemaphoreGive(s_lock);
    if (s_url[0] == '\0') {
        return false;
    }

    bool retry;
    int64_t len = open_http_once(0, &retry);
    // Only retry the initial connection, never a decoder seek or a rejected URL.
    if (retry && !s_ext_active && uxQueueMessagesWaiting(s_q) == 0) {
        ESP_LOGW(TAG, "retrying initial HTTP connection once");
        len = reopen_at(0);
    }
    if (len < 0) {
        return false;
    }
    s_total_bytes = len;
    ESP_LOGI(TAG, "open len=%lld heap=%u", (long long)len,
             (unsigned)esp_get_free_heap_size());

    uint8_t magic[12] = { 0 };
    int got = 0;
    while (got < 12) {
        int n = esp_http_client_read(s_client, (char *)magic + got, 12 - got);
        if (n <= 0) {
            break;
        }
        got += n;
    }

    if (got < 4) {
        ESP_LOGE(TAG, "流不可读（只读到 %d 字节），放弃", got);
        close_stream();
        return false;
    }

    if (got >= 12 && !memcmp(magic, "RIFF", 4) && !memcmp(magic + 8, "WAVE", 4)) {
        s_mode = DEC_WAV;
        s_wav_ch = 2;
        s_wav_bits = 16;
        s_wav_float = false;
        s_wav_left = 0;
        s_bitrate_kbps = 0;
        if (!wav_parse()) {
            ESP_LOGE(TAG, "WAV 解析失败");
            close_stream();
            return false;
        }
        s_dur_ms = (s_wav_rate && s_wav_ch && s_wav_bits)
                   ? (uint32_t)((uint64_t)s_wav_left * 1000 /
                                ((uint64_t)s_wav_rate * (uint32_t)s_wav_ch * (uint32_t)(s_wav_bits / 8)))
                   : 0;
        request_cfg(s_wav_rate, s_wav_bits <= 16 ? 16 : (s_wav_bits > 24 ? 32 : 24));
        s_nch    = s_wav_ch;
    } else if (got >= 12 && !memcmp(magic + 4, "ftyp", 4)) {
        s_mode = DEC_AAC;
        s_bitrate_kbps = 0;
        if (!open_aac()) {
            close_stream();
            return false;
        }
    } else if (!memcmp(magic, "OggS", 4)) {
        s_mode = DEC_OGG;
        if (!ogg_open()) {
            ESP_LOGE(TAG, "OGG 打开失败");
            close_stream();
            return false;
        }
    } else if (!memcmp(magic, "fLaC", 4)) {
        /* 将格式探测读走的字节交还给解码器，复用原连接。 */
        memcpy(s_flac_prefix, magic, got);
        s_flac_prefix_len = got;
        s_flac_pos = 0;
        s_flac = drflac_open(flac_read_cb, flac_seek_cb, flac_tell_cb, NULL, NULL);
        if (!s_flac) {
            ESP_LOGE(TAG, "FLAC 打开失败");
            close_stream();
            return false;
        }
        s_mode = DEC_FLAC;
        s_nch  = s_flac->channels;
        s_bitrate_kbps = 0;
        s_dur_ms = (uint32_t)((uint64_t)s_flac->totalPCMFrameCount * 1000 / s_flac->sampleRate);
        request_cfg(s_flac->sampleRate,
                    s_flac->bitsPerSample <= 16 ? 16 : (s_flac->bitsPerSample > 24 ? 32 : 24));
        ESP_LOGI(TAG, "FLAC %u Hz %u ch 时长 %lu ms",
                 (unsigned)s_flac->sampleRate, (unsigned)s_flac->channels,
                 (unsigned long)s_dur_ms);
    } else if (memcmp(magic, "ID3", 3) != 0 && mp3_frame_len(magic) == 0) {
        ESP_LOGE(TAG, "不支持的音频格式（支持 MP3/FLAC/WAV/AAC-m4a/OGG）：%02X %02X %02X %02X",
                 magic[0], magic[1], magic[2], magic[3]);
        close_stream();
        return false;
    } else {
        if (!s_mp3buf) {
            ESP_LOGE(TAG, "MP3 缓冲未分配");
            close_stream();
            return false;
        }
        memcpy(s_mp3buf, magic, (size_t)got);
        s_mp3len = (size_t)got;
        mp3dec_init(&s_dec);
        s_mode = DEC_MP3;
        s_nch  = 2;
    }

    s_frames      = 0;
    s_zero_reads  = 0;
    s_rx_bytes    = 0;
    s_base_ms     = 0;
    s_pos_ms      = 0;
    s_stream_open = true;
    return true;
}

/* ---------------- 解码 ---------------- */

static void push_pcm(void *pcm, int samples_per_ch, int nch, int rate, int bits)
{
    if (!s_ring || !pcm || samples_per_ch <= 0 || nch <= 0 || nch > 2) {
        return;
    }
    if (bits <= 0) {
        bits = 16;
    }
    int bps = (bits <= 16) ? 2 : 4;      /* 24bit 在 IDF 里也占 4 字节 */

    if (rate > 0) {
        request_cfg((uint32_t)rate, bits);
    }

    /* 单声道就地展开成 L=R：I2S 固定两声道，不展开会以双倍速播放、音高翻倍。
     * 各调用方传入的缓冲都是按立体声容量分配的，就地展开不会越界。 */
    if (nch == 1) {
        if (bps == 2) {
            int16_t *p = (int16_t *)pcm;
            for (int i = samples_per_ch - 1; i >= 0; i--) {
                p[i * 2]     = p[i];
                p[i * 2 + 1] = p[i];
            }
        } else {
            int32_t *p = (int32_t *)pcm;
            for (int i = samples_per_ch - 1; i >= 0; i--) {
                p[i * 2]     = p[i];
                p[i * 2 + 1] = p[i];
            }
        }
        nch = 2;
    }

    size_t bytes = (size_t)samples_per_ch * (size_t)nch * (size_t)bps;

    /* 先让 writer 安全完成 I2S 重配；配置完成会清空旧参数下的待播 PCM。 */
    while (config_pending()) {
        if (s_state != AP_PLAYING || uxQueueMessagesWaiting(s_q) > 0) return;
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    /* 反压：等缓冲空位。一旦有控制命令在排队（暂停/停止/切歌）或状态已变，
     * 立刻放弃本帧，交给主循环处理命令，否则暂停要等好几秒才生效。 */
    bool space = false;
    for (int i = 0; i < 200; i++) {
        if (ring_free() >= bytes) {
            space = true;
            break;
        }
        if (s_state != AP_PLAYING || uxQueueMessagesWaiting(s_q) > 0) return;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (!space) {
        ESP_LOGW(TAG, "PCM ring backpressure timeout; dropping whole frame");
        return;
    }
    size_t written = ring_write((const uint8_t *)pcm, bytes, false, 0);
    if (written != bytes) {
        ESP_LOGW(TAG, "PCM ring partial write %u/%u", (unsigned)written, (unsigned)bytes);
        return;
    }

    if (rate > 0) {
        s_frames += (uint32_t)samples_per_ch;
        /* 进度要用"已经放出去的"样本数：解码往往跑在播放前面（OGG 这种小文件
         * 更是瞬间就把整首解完），直接拿 s_frames 会让时间轴虚高、暂停后还继续走。 */
        uint32_t backlog = 0;
        if (s_ring && nch > 0) {
            backlog = ring_used() / (uint32_t)(bps * nch);
        }
        uint32_t played = (s_frames > backlog) ? (s_frames - backlog) : 0;
        s_pos_ms = s_base_ms + (uint32_t)((uint64_t)played * 1000 / (uint32_t)rate);
    }
}

/* 从 4 字节帧头算出整帧长度；返回 0 表示不是有效的 Layer III 帧头。 */
static int mp3_frame_len(const uint8_t *h)
{
    static const int br_v1[16] = { 0, 32, 40, 48, 56, 64, 80, 96,
                                   112, 128, 160, 192, 224, 256, 320, 0 };
    static const int br_v2[16] = { 0, 8, 16, 24, 32, 40, 48, 56,
                                   64, 80, 96, 112, 128, 144, 160, 0 };
    static const int sr_v1[3]  = { 44100, 48000, 32000 };

    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) {
        return 0;
    }
    int ver   = (h[1] >> 3) & 0x03;      /* 3=MPEG1 2=MPEG2 0=MPEG2.5 */
    int layer = (h[1] >> 1) & 0x03;      /* 1=Layer III */
    int brx   = (h[2] >> 4) & 0x0F;
    int srx   = (h[2] >> 2) & 0x03;
    if (ver == 1 || layer != 1 || brx == 0 || brx == 15 || srx == 3) {
        return 0;
    }
    int br = (ver == 3) ? br_v1[brx] : br_v2[brx];
    int sr = sr_v1[srx];
    if (ver == 2) {
        sr /= 2;
    } else if (ver == 0) {
        sr /= 4;
    }
    if (br == 0) {
        return 0;
    }
    int pad = (h[2] >> 1) & 0x01;
    return (ver == 3 ? 144 : 72) * br * 1000 / sr + pad;
}

static bool pump_mp3(void)
{
    /* 只有缓冲里确实没地方了才丢（正常情况压缩后至少还剩 14 KB） */
    if (s_mp3len >= MP3_BUF_SZ) {
        ESP_LOGW(TAG, "mp3 缓冲满，丢弃整块");
        s_mp3len = 0;
    }
    size_t want = MP3_BUF_SZ - s_mp3len;
    int n = esp_http_client_read(s_client, (char *)s_mp3buf + s_mp3len,
                                 want > 4096 ? 4096 : (int)want);
    if (n < 0) {
        ESP_LOGW(TAG, "read error %d", n);
        return false;
    }
    if (n == 0) {
        /* read 返回 0 不代表流结束，可能只是这次超时。
         * 必须用 is_complete_data_received 判断真正 EOF，否则网络抖动会被
         * 当成结尾，表现为“跳歌 / 播放变快”。 */
        if (esp_http_client_is_complete_data_received(s_client)) {
            s_zero_reads = 0;
            return false;
        }
        if (++s_zero_reads >= 50) {        /* 连续 50 次（≈1 s）无数据才算断流 */
            ESP_LOGW(TAG, "连续超时，判定断流");
            s_zero_reads = 0;
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
        return true;
    }
    s_zero_reads = 0;
    s_rx_bytes += n;
    s_mp3len += (size_t)n;

    size_t off = 0;
    while (s_mp3len - off >= 4) {
        /* 先确认整帧都在缓冲里再交给 minimp3：
         * 把“半帧”喂进去会让它 memset 掉解码器状态（含 bit reservoir），
         * 于是每个缓冲边界都丢一段数据——正是“变快 + 有规律爆豆”的来源。 */
        int flen = mp3_frame_len(s_mp3buf + off);
        if (flen == 0) {
            off++;                         /* 不是帧头：逐字节重同步 */
            continue;
        }
        if ((size_t)flen > s_mp3len - off) {
            break;                         /* 整帧还没到齐，等下次读 */
        }

        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&s_dec, s_mp3buf + off, flen, s_frame_pcm, &info);
        off += (size_t)flen;
        if (samples <= 0) {
            continue;                      /* 该帧解不出有效样本，跳过 */
        }

        if (info.bitrate_kbps > 0 && s_bitrate_kbps == 0) {
            s_bitrate_kbps = info.bitrate_kbps;
            if (s_total_bytes > 0) {
                s_dur_ms = (uint32_t)(s_total_bytes * 8 / s_bitrate_kbps);
            }
            ESP_LOGI(TAG, "MP3 %d Hz %d kbps %d ch 时长 %lu ms",
                     info.hz, info.bitrate_kbps, info.channels, (unsigned long)s_dur_ms);
        }
        int nch = info.channels > 0 ? info.channels : 2;
        if (nch > 2) {
            nch = 2;
        }
        s_nch = nch;
        push_pcm(s_frame_pcm, samples, nch, info.hz, 16);
        if (s_state != AP_PLAYING || uxQueueMessagesWaiting(s_q) > 0) {
            break;                         /* 有命令待处理，先把控制权让出去 */
        }
    }

    if (off > 0) {
        memmove(s_mp3buf, s_mp3buf + off, s_mp3len - off);
        s_mp3len -= off;
    }
    return true;
}

static bool pump_flac(void)
{
    if (!s_flac) {
        return false;
    }
    int bits = (int)s_flac->bitsPerSample;
    s_nch = s_flac->channels;
    if (bits > 16) {
        /* dr_flac 的 s32 输出是左对齐的（有效位在高位），正好对应 IDF 的
         * 24/32bit I2S 时隙格式，中间不做任何位深转换。 */
        uint32_t got = drflac_read_pcm_frames_s32(s_flac, FLAC_CHUNK, (drflac_int32 *)s_frame_pcm32);
        if (got == 0) {
            return false;
        }
        push_pcm(s_frame_pcm32, (int)got, s_flac->channels, (int)s_flac->sampleRate,
                 bits > 24 ? 32 : 24);
    } else {
        uint32_t got = drflac_read_pcm_frames_s16(s_flac, FLAC_CHUNK, s_frame_pcm);
        if (got == 0) {
            return false;
        }
        push_pcm(s_frame_pcm, (int)got, s_flac->channels, (int)s_flac->sampleRate, 16);
    }
    return true;
}

static bool pump(void)
{
    if (s_mode == DEC_FLAC) {
        return pump_flac();
    }
    if (s_mode == DEC_MP3) {
        return pump_mp3();
    }
    if (s_mode == DEC_WAV) {
        return pump_wav();
    }
    if (s_mode == DEC_AAC) {
        return pump_aac();
    }
    if (s_mode == DEC_OGG) {
        return pump_ogg();
    }
    return false;
}

/* ---------------- 命令 ---------------- */

static void handle_seek(uint32_t target_ms)
{
    if (s_mode == DEC_OGG) {
        if (!ogg_seek(target_ms)) {
            ESP_LOGW(TAG, "OGG seek 失败");
        }
        return;
    }

    if (s_mode == DEC_FLAC && s_flac) {
        uint64_t frame = (uint64_t)target_ms * s_flac->sampleRate / 1000;
        if (flac_http_seek(s_flac, frame, s_total_bytes > 0 ? (uint64_t)s_total_bytes : 0)) {
            s_frames  = (uint32_t)frame;
            s_base_ms = 0;
            s_pos_ms  = target_ms;
            ring_reset();
            ESP_LOGI(TAG, "FLAC seek -> %lums", (unsigned long)target_ms);
        } else {
            ESP_LOGW(TAG, "FLAC seek 失败");
        }
        return;
    }

    if (s_mode == DEC_AAC && s_media && s_mp4_tr >= 0) {
        const unsigned hop = 1024;                 /* AAC 每帧 1024 采样 */
        unsigned cnt = s_mp4.track[s_mp4_tr].sample_count;
        unsigned target = (unsigned)((uint64_t)target_ms * s_aac_rate / 1000 / hop) + 1;
        if (target < 1) {
            target = 1;
        }
        if (target > cnt) {
            target = cnt;
        }
        if (s_aac) {
            esp_aac_dec_reset(s_aac);
        }
        s_mp4_sample = target;
        s_frames     = (target - 1) * hop;
        s_base_ms    = 0;
        s_pos_ms     = target_ms;
        ring_reset();
        ESP_LOGI(TAG, "AAC seek -> %lums (sample %u/%u)",
                 (unsigned long)target_ms, target, cnt);
        return;
    }

    if (s_mode == DEC_WAV && s_wav_rate && s_wav_total) {
        int fb = s_wav_ch * (s_wav_bits / 8);
        uint64_t boff = s_wav_data_off + ((uint64_t)target_ms * s_wav_rate / 1000) * fb;
        uint64_t end = s_wav_data_off + s_wav_total;
        if (boff >= end) {
            boff = end - (uint64_t)fb;
        }
        if (boff > UINT32_MAX || !seek_http((uint32_t)boff)) {
            ESP_LOGW(TAG, "WAV seek 失败");
            return;
        }
        s_wav_left = (uint32_t)(end - boff);
        s_frames   = (uint32_t)((boff - s_wav_data_off) / (uint64_t)fb);
        s_base_ms  = 0;
        s_pos_ms   = target_ms;
        ring_reset();
        ESP_LOGI(TAG, "WAV seek -> %lums (off %llu)", (unsigned long)target_ms,
                 (unsigned long long)boff);
        return;
    }

    if (!s_stream_open || s_mode != DEC_MP3) return;
    if (target_ms && !s_bitrate_kbps) {
        ESP_LOGW(TAG, "MP3 seek before bitrate is known");
        return;
    }
    uint64_t off = (uint64_t)target_ms * s_bitrate_kbps / 8;
    if (off > UINT32_MAX || (s_total_bytes > 0 && off >= (uint64_t)s_total_bytes) ||
        !seek_http((uint32_t)off)) {
        ESP_LOGW(TAG, "MP3 seek failed, keeping current stream");
        return;
    }
    ring_reset();
    mp3dec_init(&s_dec);
    s_mp3len = 0;
    s_frames = 0;
    s_base_ms = target_ms;
    s_pos_ms = target_ms;
    s_rx_bytes = 0;
    ESP_LOGI(TAG, "MP3 seek -> %lums (off %u)", (unsigned long)target_ms, (unsigned)off);
}

static void handle_cmd(cmd_t *c)
{
    if (c->type == CMD_EXT_START) {
        /* DLNA 流可以保持打开以便稍后恢复，但音频任务停止继续解码。 */
        close_stream();
        s_draining = false;
        s_pos_ms = 0;
        goto done;
    }

    if (s_ext_active) {
        switch (c->type) {
        case CMD_SET_URI:
            /* 外部音频播放期间允许更新待播 URI，但不打开流。 */
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_uri, c->uri ? c->uri : "", sizeof(s_uri));
            strlcpy(s_meta, c->meta ? c->meta : "", sizeof(s_meta));
            xSemaphoreGive(s_lock);
            break;
        case CMD_STOP:
            close_stream();
            s_pos_ms = 0;
            s_frames = 0;
            break;
        default:
            ESP_LOGD(TAG, "外部音频期间忽略控制命令 %d", (int)c->type);
            break;
        }
        goto done;
    }

    switch (c->type) {
    case CMD_SET_URI: {
        close_stream();
        ring_reset();
        s_draining = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_uri, c->uri ? c->uri : "", sizeof(s_uri));
        if (c->meta) {
            strlcpy(s_meta, c->meta, sizeof(s_meta));
        }
        xSemaphoreGive(s_lock);
        s_bitrate_kbps = 0;
        s_total_bytes  = 0;
        s_dur_ms       = 0;
        s_pos_ms       = 0;
        s_frames       = 0;
        set_state_quiet(AP_TRANSITIONING);
        ESP_LOGI(TAG, "SET_URI length=%u", (unsigned)strlen(s_uri));
        break;
    }
    case CMD_PLAY:
        if (s_state == AP_PAUSED && s_stream_open) {
            set_state(AP_PLAYING);
        } else if (!s_stream_open) {
            set_state(AP_TRANSITIONING);
            if (open_stream()) {
                set_state(AP_PLAYING);
            } else {
                set_state(AP_STOPPED);
            }
        } else {
            set_state(AP_PLAYING);
        }
        break;
    case CMD_PAUSE:
        if (s_state == AP_PLAYING) {
            set_state(AP_PAUSED);
        }
        break;
    case CMD_STOP:
        s_draining = false;
        close_stream();
        ring_reset();
        s_pos_ms = 0;
        s_frames = 0;
        set_state(AP_STOPPED);
        break;
    case CMD_SEEK:
        if (s_state != AP_STOPPED && s_uri[0]) {
            cmd_t next;
            while (xQueuePeek(s_q, &next, 0) == pdTRUE && next.type == CMD_SEEK) {
                xQueueReceive(s_q, &next, 0);
                c->arg = next.arg;
            }
            handle_seek(c->arg);
            if (s_on_change) s_on_change();
        }
        break;
    case CMD_EXT_START:
        break;
    }
done:
    if (c->uri)  free(c->uri);
    if (c->meta) free(c->meta);
}

static void audio_task(void *arg)
{
    for (;;) {
        cmd_t c;
        TickType_t wait = (s_state == AP_PLAYING && !s_ext_active) ? 0 : portMAX_DELAY;
        if (xQueueReceive(s_q, &c, wait) == pdTRUE) {
            handle_cmd(&c);
            continue;
        }
        if (s_state == AP_PLAYING && !s_ext_active) {
            if (!pump()) {
                ESP_LOGI(TAG, "stream ended: read=%lld/%lld pos=%lums",
                         (long long)s_rx_bytes, (long long)s_total_bytes,
                         (unsigned long)s_pos_ms);
                close_stream();
                s_draining = true;
                ring_set_prebuffered(true);
                /* 解码已结束，仍按 I2S 双声道实际消耗更新尾音进度。 */
                for (int i = 0; i < 500; i++) {
                    uint32_t pending = ring_used();
                    if (!pending || s_ext_active || uxQueueMessagesWaiting(s_q) > 0) break;
                    uint32_t backlog = pending / (s_bits > 16 ? 8u : 4u);
                    if (s_hz && s_frames >= backlog) {
                        s_pos_ms = s_base_ms + (uint32_t)((uint64_t)(s_frames - backlog) * 1000 / s_hz);
                    }
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                s_draining = false;
                if (uxQueueMessagesWaiting(s_q) == 0) {
                    ring_reset();
                    s_pos_ms = 0;
                    set_state(AP_STOPPED);
                }
            }
        }
    }
}

/* ---------------- 音量持久化 ---------------- */

static void volume_load(void)
{
    s_vol = DEFAULT_VOLUME;
    s_mute = false;

    nvs_handle_t h;
    esp_err_t err = nvs_open("audio", NVS_READONLY, &h);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "音量使用默认值 %d%%", s_vol);
        return;
    }
    uint8_t vol, mute;
    if (nvs_get_u8(h, "volume", &vol) == ESP_OK && vol <= 100) {
        s_vol = vol;
    }
    if (nvs_get_u8(h, "mute", &mute) == ESP_OK && mute <= 1) {
        s_mute = (mute != 0);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "音量已恢复 %d%% mute=%d", s_vol, (int)s_mute);
}

static void volume_save_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* 音量滑块会连续下发多次；等停手后再写，避免频繁擦写 NVS。 */
        vTaskDelay(pdMS_TO_TICKS(VOL_SAVE_DELAY_MS));
        ulTaskNotifyTake(pdTRUE, 0);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint8_t vol = (uint8_t)s_vol;
        uint8_t mute = s_mute ? 1 : 0;
        xSemaphoreGive(s_lock);

        nvs_handle_t h;
        esp_err_t err = nvs_open("audio", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_u8(h, "volume", vol);
            if (err == ESP_OK) err = nvs_set_u8(h, "mute", mute);
            if (err == ESP_OK) err = nvs_commit(h);
            nvs_close(h);
        }
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "音量已保存 %d%% mute=%d", (int)vol, (int)mute);
        } else {
            ESP_LOGW(TAG, "音量保存失败: %s", esp_err_to_name(err));
        }
    }
}

static void schedule_volume_save(void)
{
    if (s_vol_save_task) {
        xTaskNotifyGive(s_vol_save_task);
    }
}

/* ---------------- 对外 ---------------- */

void ap_init(void (*on_change)(void))
{
    s_on_change = on_change;
    s_lock = xSemaphoreCreateMutex();
    s_ring_lock = xSemaphoreCreateMutex();
    s_space_ready = xSemaphoreCreateBinary();
    s_q = xQueueCreate(16, sizeof(cmd_t));
    if (!s_lock || !s_ring_lock || !s_q || !s_space_ready) {
        ESP_LOGE(TAG, "同步对象创建失败");
        return;
    }

    s_ring = heap_caps_malloc(RING_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_ring) {
        s_ring = heap_caps_malloc(RING_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_LOGW(TAG, "PCM 环形缓冲退到 PSRAM");
    }
    ESP_LOGI(TAG, "PCM ring %d KB (%s)", RING_SIZE / 1024, s_ring ? "ok" : "FAIL");

    s_mp3buf = heap_caps_malloc(MP3_BUF_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_mp3buf) {
        s_mp3buf = heap_caps_malloc(MP3_BUF_SZ, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    ESP_LOGI(TAG, "MP3 缓冲 %d KB (%s)", MP3_BUF_SZ / 1024, s_mp3buf ? "ok" : "FAIL");

    volume_load();

    i2s_reinit(44100, 16);
    BaseType_t r1 = xTaskCreatePinnedToCore(audio_task, "audio", 32768, NULL, 10, NULL, 1);
    BaseType_t r2 = xTaskCreatePinnedToCore(writer_task, "i2s_out", 4096, NULL, 12, &s_writer, 1);
    BaseType_t r3 = xTaskCreate(volume_save_task, "vol_save", 2560, NULL, 3, &s_vol_save_task);
    if (r1 != pdPASS || r2 != pdPASS || r3 != pdPASS) {
        ESP_LOGE(TAG, "任务创建失败 audio=%d i2s=%d vol=%d（内存不足）",
                 (int)r1, (int)r2, (int)r3);
    }
    ESP_LOGI(TAG, "audio pipeline ready");
}

static bool post(cmd_type_t type, uint32_t arg, const char *uri, const char *meta)
{
    if (!s_q) return false;
    cmd_t c = { .type = type, .arg = arg, .uri = NULL, .meta = NULL };
    if (uri) {
        c.uri = strdup(uri);
        if (!c.uri) goto alloc_failed;
    }
    if (meta) {
        c.meta = strdup(meta);
        if (!c.meta) goto alloc_failed;
    }
    if (xQueueSend(s_q, &c, pdMS_TO_TICKS(200)) != pdTRUE) {
        if (c.uri) free(c.uri);
        if (c.meta) free(c.meta);
        ESP_LOGW(TAG, "cmd queue full, dropped %d", type);
        return false;
    }
    return true;

alloc_failed:
    if (c.uri) free(c.uri);
    if (c.meta) free(c.meta);
    ESP_LOGE(TAG, "cmd allocation failed, dropped %d", type);
    return false;
}

void ap_set_uri(const char *uri, const char *metadata)
{
    if (!uri || !post(CMD_SET_URI, 0, uri, metadata ? metadata : "")) {
        ESP_LOGW(TAG, "SetURI rejected");
    }
}

void ap_play(void)
{
    if (s_ext_active) {
        return;
    }
    if (post(CMD_PLAY, 0, NULL, NULL) && s_state == AP_PAUSED) {
        /* 状态立刻改，不等音频任务从阻塞的网络读里返回。 */
        set_state(AP_PLAYING);
    }
}

void ap_pause(void)
{
    if (s_ext_active) {
        return;
    }
    if (post(CMD_PAUSE, 0, NULL, NULL) &&
        (s_state == AP_PLAYING || s_state == AP_TRANSITIONING)) {
        set_state(AP_PAUSED);
    }
}
void ap_stop(void)  { (void)post(CMD_STOP, 0, NULL, NULL); }

void ap_ext_set_format(uint32_t hz, int bits, bool usb)
{
    if (!s_ring_lock) return;
    if (!hz) hz = 48000;
    if (bits != 16 && bits != 24 && bits != 32) bits = 16;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    // USB claims the pipeline on SET_INTERFACE, even before its first PCM packet.
    if (!usb && s_ext_format_valid && (s_ext_usb || (s_ext_hz == hz && s_ext_bits == bits))) {
        xSemaphoreGive(s_ring_lock);
        return;
    }
    ++s_ext_epoch;
    s_ext_usb = usb;
    s_ext_format_valid = true;
    s_ext_bits = bits;
    s_ext_hz = hz;
    xSemaphoreGive(s_ring_lock);
    if (s_ext_active) {
        ring_reset();
        request_cfg(hz, bits);
    }
    xSemaphoreGive(s_space_ready);
}

void ap_ext_format(uint32_t *hz, int *bits)
{
    if (hz) *hz = s_ext_hz;
    if (bits) *bits = s_ext_bits;
}

bool ap_ext_start(void)
{
    if (s_ext_active) {
        if (s_ext_drain) {
            /* 上一路外部音频刚结束又有新数据：取消排空，重新接管。 */
            s_ext_drain = false;
            s_draining = false;
            ring_reset();
            ring_set_prebuffered(false);
        }
        return true;
    }
    s_ext_prev_state = s_state;
    s_ext_drain = false;
    s_ext_active = true;
    s_draining = false;
    s_nch = 2;
    s_pos_ms = 0;
    s_dur_ms = 0;
    ring_reset();
    /* 外部音频接管时强制重建 I2S 通道：即使格式与上一条相同，
     * writer 记录的通道可能处于未使能/陈旧状态，必须重新 init+enable 才有输出。 */
    request_cfg_ex(s_ext_hz, s_ext_bits, true);
    set_state(AP_PLAYING);
    if (!post(CMD_EXT_START, 0, NULL, NULL)) {
        ESP_LOGW(TAG, "EXT START 命令入队失败");
    }
    ESP_LOGI(TAG, "外部音频接管输出（%luHz/%dbit/2ch）",
             (unsigned long)s_ext_hz, s_ext_bits);
    return true;
}

bool ap_ext_feed(const uint8_t *data, size_t len, bool usb)
{
    if (!data || !len || len > RING_SIZE || !s_ring || !s_writer) return false;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t epoch = s_ext_epoch;
    bool valid = s_ext_format_valid && usb == s_ext_usb && len % (s_ext_bits > 16 ? 8u : 4u) == 0;
    xSemaphoreGive(s_ring_lock);
    if (!valid || (usb ? !ap_ext_start() : !s_ext_active)) return false;

    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(usb ? 10 : 400);
    for (;;) {
        if (ring_write(data, len, true, epoch) == len) return true;
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        bool cancelled = epoch != s_ext_epoch || s_ext_drain || !s_ext_active;
        xSemaphoreGive(s_ring_lock);
        if (cancelled) return false;
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) break;
        xSemaphoreTake(s_space_ready, timeout - elapsed);
    }
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    uint32_t drops = ++s_ext_drops;
    xSemaphoreGive(s_ring_lock);
    if (drops == 1 || drops % 100 == 0) {
        ESP_LOGW(TAG, "%s PCM write timeout, dropped blocks=%u", usb ? "USB" : "MiPlay", (unsigned)drops);
    }
    return false;
}

bool ap_ext_active(void)
{
    return s_ext_active;
}

void ap_ext_stop(void)
{
    if (!s_ring_lock || !s_space_ready) return;
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    ++s_ext_epoch;
    s_ext_format_valid = false;
    xSemaphoreGive(s_ring_lock);
    xSemaphoreGive(s_space_ready);
    if (!s_ext_active) {
        return;
    }
    s_ext_drain = true;
    s_draining = true;
    ring_set_prebuffered(true);
    ESP_LOGI(TAG, "外部音频停止，排空剩余数据");
}

bool ap_seek_ms(uint32_t ms)
{
    if (s_ext_active || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool has_uri = s_uri[0] != '\0';
    xSemaphoreGive(s_lock);
    if (!has_uri) {
        return false;
    }
    return post(CMD_SEEK, ms, NULL, NULL);
}

static void set_volume_impl(int vol, bool save)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_vol = vol;
    if (vol > 0) s_mute = false;
    xSemaphoreGive(s_lock);
    if (save) schedule_volume_save();
}

void ap_set_volume(int vol)          { set_volume_impl(vol, true);  }
void ap_set_volume_no_save(int vol)  { set_volume_impl(vol, false); }  /* USB：音量由主机保存，不写 NVS */

int ap_volume(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int v = s_vol;
    xSemaphoreGive(s_lock);
    return v;
}

void ap_set_mute(bool m)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_mute = m;
    xSemaphoreGive(s_lock);
    schedule_volume_save();
}

bool ap_muted(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool m = s_mute;
    xSemaphoreGive(s_lock);
    return m;
}

ap_state_t ap_state(void) { return s_state; }
uint32_t ap_pos_ms(void)  { return s_pos_ms; }
uint32_t ap_dur_ms(void)  { return s_dur_ms; }

/* 堆上取一份一致的 URI/metadata 快照：调用方线程栈很小（HTTP/事件任务），
 * 不能在栈上放 4KB 的 metadata 副本。成功返回 true，两个字符串需 free。 */
bool ap_media_snapshot(char **uri_out, char **meta_out)
{
    if (uri_out) *uri_out = NULL;
    if (meta_out) *meta_out = NULL;
    if (!s_lock) return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    char *u = strdup(s_uri);
    char *m = strdup(s_meta);
    xSemaphoreGive(s_lock);

    if (!u || !m) {
        free(u);
        free(m);
        return false;
    }
    if (uri_out) *uri_out = u; else free(u);
    if (meta_out) *meta_out = m; else free(m);
    return true;
}
