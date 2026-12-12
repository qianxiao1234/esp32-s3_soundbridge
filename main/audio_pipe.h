#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    AP_STOPPED = 0,
    AP_PLAYING,
    AP_PAUSED,
    AP_TRANSITIONING,
} ap_state_t;

/* on_change 在音频任务上下文中调用，必须快速返回（只置标志/发通知） */
void ap_init(void (*on_change)(void));

void ap_set_uri(const char *uri, const char *metadata);
void ap_play(void);
void ap_pause(void);
void ap_stop(void);
bool ap_seek_ms(uint32_t ms);

void ap_set_volume(int vol);
void ap_set_volume_no_save(int vol);   /* USB 模式：音量由主机保存，不读写 NVS */
int  ap_volume(void);
void ap_set_mute(bool m);
bool ap_muted(void);

ap_state_t ap_state(void);
uint32_t ap_pos_ms(void);
uint32_t ap_dur_ms(void);
/* 堆快照，避免在小栈任务上分配 4KB metadata；返回值需 free */
bool ap_media_snapshot(char **uri_out, char **meta_out);

/* 外部 PCM 源（USB 声卡 / 妙播等）注入 ring。流开始时暂停 DLNA，空闲后恢复。 */
bool ap_ext_start(void);
void ap_ext_set_format(uint32_t hz, int bits, bool usb);
void ap_ext_format(uint32_t *hz, int *bits);   /* 读取当前外部 PCM 源格式（供 UI 显示） */
/* Whole PCM blocks only; false on timeout, source change or misalignment. */
bool ap_ext_feed(const uint8_t *data, size_t len, bool usb);
void ap_ext_stop(void);
bool ap_ext_active(void);
