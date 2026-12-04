#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/* MiPlay 反向 WFD：连接手机 wfd://ip:port，协商 RTSP 并接收音频数据流。
 * 数据走两条额外 TCP（image / audio），音频侧帧格式：'$' + ch + len(BE16) + RTP
 */
typedef void (*miplay_sink_t)(const uint8_t *data, size_t len);
void miplay_rtsp_set_sink(miplay_sink_t fn);

 esp_err_t miplay_rtsp_start(const char *host, uint16_t port);
void      miplay_rtsp_stop(void);
bool      miplay_rtsp_active(void);
uint32_t  miplay_rtsp_rtp_count(void);
