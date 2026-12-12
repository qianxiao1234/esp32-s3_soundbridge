#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

/* 音源互斥：
 *   USB 最高优先级 —— 连上后妙播与 DLNA 都下线
 *   妙播 / DLNA 互斥 —— 一方接管时另一方既不可被发现也不可被连接
 */
void arbiter_init(void);
bool arbiter_dlna_visible(void);      /* SSDP 与 SOAP 处理器据此决定是否应答 */
void arbiter_miplay_session(bool active);
bool arbiter_miplay_pcm(const uint8_t *pcm, size_t bytes, uint32_t hz, int bits);
bool arbiter_miplay_playing(void);
void arbiter_poll(void);
void arbiter_usb(bool active);
bool arbiter_dlna_playing(bool active);
