#pragma once

#define DEVICE_NAME      "ESP32-S3 Music Player"
#define DEVICE_MODEL     "ESP32-S3 DLNA Player"
#define DEVICE_UUID      "2f402f80-da50-11e1-9b23-001788092242"
#define DEVICE_SERIAL    "00000001"

#define DEFAULT_SSID     "老表"
#define DEFAULT_PASSWORD "32345678@"

#define AP_SSID          "ESP32-S3-Music-AP"
#define AP_PASSWORD      "12345678"

/* PCM5102A I2S 引脚 */
#define PIN_I2S_BCLK     15
#define PIN_I2S_LRC      16
#define PIN_I2S_DIN      7

/* 板载音量键，按下拉低 */
#define PIN_VOL_UP       40
#define PIN_VOL_DOWN     39

/* ST7735S 160x80 屏幕引脚（44pin 扩展板固定接线，与官方 bread-compact-wifi-lcd 一致）
 * 注意：DC 与 PIN_VOL_UP 同为 GPIO40 —— 屏幕 DC 是输出、按键是输入上拉，
 * 分时复用；按键按下的瞬间可能让 DC 线波动导致短暂花屏，松手即恢复。 */
#define PIN_LCD_SCLK     21
#define PIN_LCD_MOSI     47
#define PIN_LCD_CS       41
#define PIN_LCD_DC       40
#define PIN_LCD_RST      45
#define PIN_LCD_BL       42

#define HTTP_PORT        80
