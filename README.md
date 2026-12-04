# esp32-s3_soundbridge

ESP32-S3 三合一音频接收端：**USB 声卡 / DLNA 渲染器 / 小米妙播（MiPlay）**，带 0.96 寸 ST7735 状态屏。
同一时刻只有一个音源接管，USB 优先级最高。

```
                    ┌─────────────────────┐
   USB Host ───────▶│                     │
   (UAC 声卡)        │   ESP32-S3          │───▶ I2S ──▶ 功放/耳机
   DLNA  ──────────▶│   音源仲裁 + 解码     │
   妙播(MiPlay) ───▶│                     │───▶ SPI ──▶ 0.96" ST7735
                    └─────────────────────┘
```

## 功能

| 能力 | 说明 |
|---|---|
| **USB 声卡（UAC）** | 插电脑即用，主机音量条与板载按键双向同步 |
| **DLNA 渲染器** | SSDP + AVTransport/RenderingControl，主流音乐 App 可投 |
| **小米妙播** | 控制中心「妙播」面板可见、可投音，音量双向、按键可反控 |
| **状态屏** | 顶栏音源（USB/DLNA/CAST）、歌名/歌手、采样率、底部音量条 |
| **音源互斥** | USB > 妙播 / DLNA 二选一，接管方独占设备 |
| **解码** | MP3 / FLAC（24bit）/ MP4-AAC / WAV / Vorbis / AAC；妙播走 MPEG-TS→ADTS |

## 硬件

- **主控**：ESP32-S3（N16R8，16MB Flash + 8MB PSRAM）
- **扩展板**：小智 AI 扩展底板（44pin 标准版）
- **屏幕**：0.96" IPS，ST7735S，80×160（横屏使用 160×80）

### 屏幕接线（扩展板固定座，直插）

| 信号 | GPIO |
|---|---|
| SCLK | 21 |
| MOSI (SDA) | 47 |
| CS | 41 |
| DC (A0) | 40 |
| RST | 45 |
| BL | 42 |

屏参：`MADCTL=0x68`、偏移 `xoff=1 / yoff=26`、SPI 20 MHz、RGB565。
偏移可在运行时用 `lcd_set_window()` 校准。

## 目录结构

```
components/
├── miplay_sdk/          小米妙播接收端（mDNS / 8899 控制通道 / 鉴权 / RTSP / RTP）
│   ├── src/miplay_ctrl.c    帧协议、加解密、命令分发、音量
│   ├── src/miplay_rtsp.c    反连 wfd、SETUP/PLAY、双数据通道、'$' 帧解析
│   ├── src/miplay_crypto.c  AES-128-CBC 信封、小米 CRC32、HMAC-SHA256
│   └── src/miplay_mdns.c    _mi-connect / _lyra-mdns 广播
├── dr_flac / minimp3 / minimp4 / esp_audio_codec   解码
└── usb_device_uac        UAC 声卡
main/
├── main.c               初始化、任务编排、按键
├── audio_pipe.c         音频管道（ring、I2S、音量、状态机）
├── usb_audio.c          UAC 数据通路
├── miplay_audio.c       妙播出口：TS → PES → ADTS → AAC → I2S
├── lcd_ui.c             状态屏 UI
├── source_arbiter.c     音源仲裁（USB / 妙播 / DLNA 互斥）
├── ssdp.c / upnp_srv.c  DLNA
└── partitions.csv       app 4MB + 字库 2MB
```

## 编译与烧录

```bash
# 依赖 ESP-IDF v6.x
export IDF_PATH=~/work/esp-idf IDF_PATH_FORCE=1
. $IDF_PATH/export.sh

idf.py set-target esp32s3
idf.py -j 1 build          # btrfs 上并行易卡编译，建议 -j 1
idf.py -p /dev/serial/by-id/usb-1a86_USB_Serial-if00-port0 -b 460800 flash

# 字库单独烧一次（0.96 屏中文显示用，2MB 全 BMP 点阵）
python -m esptool --chip esp32s3 -p <PORT> -b 460800 write_flash 0x210000 font_hzk16.bin
```

## 使用

1. 上电后屏幕显示 `USB / DLNA / CAST`，当前音源绿色高亮
2. **USB**：插电脑即识别为声卡
3. **DLNA**：同一局域网的音乐 App 里选择本设备
4. **妙播**：小米手机控制中心 → 妙播 → 选择设备
5. 板载按键 `VOL+ / VOL-`：妙播会话中控制手机音量，其他情况控制本地

## 已知限制

- 音源切换后如遇到状态残留，按复位键恢复（不做计时推测，避免误杀正常会话）
- DLNA / 妙播客户端“悄悄离开”时协议本身无信令，不会自动释放
- 妙播仅实测 AAC-LC 48kHz 立体声

## 协议说明

妙播部分的实现参考了 [fusionplay-miplay-sdk](https://github.com/qianxiao1234/myplay)（Rust）的协议研究，
帧格式、鉴权、加密信封等细节见 `HANDOFF-miplay.md`。

## License

MIT（除 `components/` 下各第三方组件遵循其原始许可）
