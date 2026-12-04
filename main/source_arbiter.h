#pragma once
#include <stdbool.h>

/* 音源互斥：
 *   USB 最高优先级 —— 连上后妙播与 DLNA 都下线
 *   妙播 / DLNA 互斥 —— 一方接管时另一方既不可被发现也不可被连接
 */
void arbiter_init(void);
bool arbiter_dlna_visible(void);      /* SSDP 与 SOAP 处理器据此决定是否应答 */
void arbiter_miplay_session(bool active);
void arbiter_usb(bool active);
void arbiter_dlna_playing(bool active);
