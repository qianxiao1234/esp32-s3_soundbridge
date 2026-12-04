#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

/* 小米妙播（MiPlay）接收端 —— 里程碑 1：可被发现 + 可建立控制通道
 *
 * 协议事实来源：fusionplay-miplay-sdk (Rust, AGPL-3.0-only)
 *   _lyra-mdns._udp.local.      端口 5353
 *   _mi-connect._udp.local.     端口 56666 (mDNS SRV 指向的控制 UDP)
 *   TCP 8899                    控制通道（0x24 帧头）
 */
#define MIPLAY_TCP_PORT        8899
#define MIPLAY_DISCOVERY_PORT  56666
#define MIPLAY_TXT_VERSION     "196608"

typedef struct {
    const char *receiver_name;   /* 妙播面板显示名 */
    const char *device_id;       /* idmDeviceId，通常用 MAC 或固定串 */
    uint16_t    tcp_port;
} miplay_cfg_t;

typedef int (*miplay_get_vol_t)(void);
typedef void (*miplay_set_vol_t)(int);

/* 应用层注册音量读写（ap_volume / ap_set_volume），组件不直接依赖 main */
void miplay_set_session_cb(void (*cb)(bool active));
void miplay_set_volume_hooks(miplay_get_vol_t getter, miplay_set_vol_t setter);
/* 板子音量键：返回 true 表示已由妙播接管（控制手机端音量） */
bool miplay_volume_button(int delta);
bool miplay_session_active(void);
/* 最近一首歌的元数据（手机经 cmd=0x12 推送的 mediaInfoEx JSON）。
 * 无数据时返回 false，输出缓冲保持不变。线程安全（单写单读，原子快照）。 */
bool miplay_media_info(char *title, size_t title_cap, char *artist, size_t artist_cap);

/* 妙播连接状态（供 UI 显示）：
 *   IDLE         无连接 / 连接失败 / 已断开
 *   CONNECTING   TCP 控制通道已连上，尚未收到 OPEN（含鉴权、能力协商）
 *   CONNECTED    收到 OPEN，手机正在推流
 *   STREAM_ENDED RTSP 音频流已结束，但 TCP 控制通道仍连着 */
typedef enum {
    MIPLAY_CONN_IDLE = 0,
    MIPLAY_CONN_CONNECTING,
    MIPLAY_CONN_CONNECTED,
    MIPLAY_CONN_STREAM_ENDED
} miplay_conn_state_t;
miplay_conn_state_t miplay_conn_state(void);
/* RTSP 流结束时由 rtsp 组件调用，把状态降为 STREAM_ENDED（紫色） */
void miplay_conn_stream_ended(void);

esp_err_t miplay_start(const miplay_cfg_t *cfg);
esp_err_t miplay_stop(void);
bool      miplay_is_running(void);
