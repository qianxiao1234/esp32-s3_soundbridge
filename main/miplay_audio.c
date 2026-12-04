/* MiPlay 音频出口：MPEG-TS -> ADTS AAC -> esp_aac_dec -> I2S（复用 USB 声卡的 ring） */
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_aac_dec.h"
#include "audio_pipe.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "miplay_audio";

#define ACC_CAP (64 * 1024)          /* TS 累积缓冲容量 */

static void *s_dec;
static int32_t *s_pcm;
static uint8_t *s_acc;               /* 原静态 64KB 占内部 SRAM .bss，改 PSRAM 动态分配 */
static bool s_ready;
static size_t s_accn;
static uint32_t s_frames;
static uint32_t s_cur_hz;
static int s_cur_bits;
static int s_cur_ch;

/* 惰性分配 TS 累积缓冲：从 PSRAM 分配 64KB，避免占内部 SRAM .bss。
 * 在 sink 首次收到数据前完成，之后复用。 */
static bool ensure_acc(void)
{
    if (s_acc) return true;
    s_acc = heap_caps_malloc(ACC_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_acc) s_acc = heap_caps_malloc(ACC_CAP, MALLOC_CAP_8BIT);
    if (!s_acc) {
        ESP_LOGE(TAG, "s_acc 分配失败(%d B)", ACC_CAP);
        return false;
    }
    ESP_LOGI(TAG, "s_acc 已分配 %d B @ %p (PSRAM 优先)", ACC_CAP, s_acc);
    return true;
}

static bool decoder_open(void)
{
    esp_aac_dec_cfg_t cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    cfg.sample_rate = 48000;
    cfg.channel = 2;
    cfg.bits_per_sample = 32;
    cfg.no_adts_header = false;      /* TS 里带 ADTS 头 */
    if (esp_aac_dec_open(&cfg, sizeof(cfg), &s_dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "AAC 解码器打开失败");
        return false;
    }
    /* 内部 SRAM 被 LCD 帧缓冲(fb+txfb ~51KB)与各任务栈吃掉后，最大连续块可能
     * 不足 16KB（实测 int_maxblk=4.6KB）。改用 PSRAM 优先分配，失败再退回内部。 */
    s_pcm = heap_caps_malloc(4096 * sizeof(int32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_pcm) s_pcm = heap_caps_malloc(4096 * sizeof(int32_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!s_pcm) {
        ESP_LOGE(TAG, "PCM 缓冲分配失败(16KB) int_free=%u int_maxblk=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        esp_aac_dec_close(s_dec); s_dec = NULL;
        return false;
    }
    ESP_LOGI(TAG, "解码器就绪 s_pcm=%p (16KB)", s_pcm);
    ap_ext_start();
    return true;
}

static void decode_frame(const uint8_t *p, size_t len)
{
    esp_audio_dec_in_raw_t raw = { .buffer = (uint8_t *)p, .len = (uint32_t)len };
    esp_audio_dec_out_frame_t out = { .buffer = (uint8_t *)s_pcm, .len = 4096 * sizeof(int32_t) };
    esp_audio_dec_info_t info = {0};
    esp_audio_err_t r = esp_aac_dec_decode(s_dec, &raw, &out, &info);
    if (r == ESP_AUDIO_ERR_OK) {
        uint32_t hz = (info.sample_rate > 0) ? (uint32_t)info.sample_rate : 48000;
        int ch = (info.channel > 0) ? info.channel : 2;
        int bits = (info.bits_per_sample == 16 || info.bits_per_sample == 32)
                   ? info.bits_per_sample : 16;
        if (hz != s_cur_hz || bits != s_cur_bits || ch != s_cur_ch) {
            s_cur_hz = hz; s_cur_bits = bits; s_cur_ch = ch;
            ap_ext_set_format(hz, bits);
            ESP_LOGI(TAG, "输出格式跟随输入: %u Hz / %d bit / %d ch", (unsigned)hz, bits, ch);
        }
    }
    uint32_t pcm_bytes = out.decoded_size;
    if (r == ESP_AUDIO_ERR_OK && pcm_bytes) {
        ap_ext_feed((const uint8_t *)s_pcm, pcm_bytes);
        s_frames++;
        if (s_frames <= 3 || s_frames % 200 == 0) {
            int32_t peak = 0;
            for (int i = 0; i < (int)(pcm_bytes / 4) && i < 2048; i++)
                if (labs(s_pcm[i]) > peak) peak = labs(s_pcm[i]);
            ESP_LOGI(TAG, "帧 %u: in=%u pcm=%u bits=%d sr=%d ch=%d peak=%d",
                     (unsigned)s_frames, (unsigned)len, (unsigned)pcm_bytes,
                     (int)info.bits_per_sample, info.sample_rate, info.channel, (int)peak);
        }
    } else if (s_frames < 5) {
        ESP_LOGW(TAG, "decode rc=%d in=%u", r, (unsigned)len);
    }
}

/* ADTS 头合法性校验，避免把 PSI/PES 字节误判成帧头 */
static bool adts_ok(const uint8_t *p, size_t len)
{
    if (len < 7) return false;
    if (p[0] != 0xFF || (p[1] & 0xF6) != 0xF0) return false;      /* sync + layer 0 */
    if (((p[2] >> 2) & 0x0F) > 12) return false;                   /* sampling_frequency_index */
    if (((p[2] & 0x01) << 2 | (p[3] >> 6)) == 0) return false;     /* channel config */
    size_t flen = ((size_t)(p[3] & 0x03) << 11) | ((size_t)p[4] << 3) | (p[5] >> 5);
    return flen >= 7 && flen <= 8191;
}

/* 只在已确认的 ADTS 流里切帧 */
static void scan_adts(void)
{
    size_t i = 0;
    while (s_accn >= 7) {
        if (!adts_ok(s_acc + i, s_accn - i)) {
            if (s_ready) break;          /* 已在放音：不再盲扫，等下一批 */
            i++;                          /* 未起播：允许逐字节对齐 */
            if (i > s_accn - 7) break;
            continue;
        }
        size_t flen = ((size_t)(s_acc[i + 3] & 0x03) << 11) |
                      ((size_t)s_acc[i + 4] << 3) | (s_acc[i + 5] >> 5);
        if (i + flen > s_accn) break;
        if (!s_ready) { if (!decoder_open()) return; s_ready = true; }
        decode_frame(s_acc + i, flen);
        i += flen;
    }
    if (i) { memmove(s_acc, s_acc + i, s_accn - i); s_accn -= i; }
    if (s_accn > ACC_CAP - 8192) s_accn = 0;
}

/* TS -> PES -> ADTS：只收带 PES 起始标志的载荷，跳过 PSI/空包 */
static int s_audio_pid = -1;
static bool s_pes_start;

void miplay_audio_sink(const uint8_t *data, size_t len)
{
    if (!ensure_acc()) return;
    size_t off = 0;
    while (off + 188 <= len) {
        if (data[off] != 0x47) { off++; continue; }
        int pid = ((data[off + 1] & 0x1F) << 8) | data[off + 2];
        if (pid == 0x1FFF) { off += 188; continue; }            /* 空包 */
        bool pusi = (data[off + 1] & 0x40) != 0;
        int af = (data[off + 3] >> 4) & 0x03;
        size_t poff = off + 4;
        if (af & 0x02) poff += 1 + data[off + 4];
        if (!(af & 0x01) || poff >= off + 188) { off += 188; continue; }
        const uint8_t *pl = data + poff;
        size_t plen = off + 188 - poff;

        if (pusi) {
            if (plen > 9 && pl[0] == 0 && pl[1] == 0 && pl[2] == 1) {
                if (s_audio_pid < 0) s_audio_pid = pid;          /* 记住音频 PID */
                if (pid == s_audio_pid) {
                    size_t hlen = 9 + pl[8];
                    if (hlen < plen) {
                        if (s_accn + (plen - hlen) <= ACC_CAP) {
                            memcpy(s_acc + s_accn, pl + hlen, plen - hlen);
                            s_accn += plen - hlen;
                        }
                    }
                    s_pes_start = true;
                }
            }
        } else if (s_pes_start && pid == s_audio_pid) {
            if (s_accn + plen <= ACC_CAP) {
                memcpy(s_acc + s_accn, pl, plen);
                s_accn += plen;
            }
        }
        off += 188;
    }
    scan_adts();
}

void miplay_audio_reset(void)
{
    s_accn = 0;
    s_frames = 0;
}
