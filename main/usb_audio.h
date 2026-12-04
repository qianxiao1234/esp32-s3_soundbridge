#pragma once

#include "esp_err.h"

esp_err_t usb_audio_start(void);

/* USB 播放时按钮音量：发 UAC notification 通知主机，主机音量条同步后由 SET_VOLUME 回写。
 * 返回 true 表示已按 USB 路径处理（调用方不要再改本地音量），false 表示当前非 USB 模式。 */
bool usb_audio_volume_button(int delta);

/* USB 主机是否已连接/枚举本设备（top 栏 USB 最高优先级显示用）。
 * 只要主机选了 USB 声卡格式即为 true，直到拔线。 */
bool usb_audio_connected(void);
