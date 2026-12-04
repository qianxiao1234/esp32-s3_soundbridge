#include "st7735.h"
#include "app_cfg.h"
#include "driver/spi_master.h"
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>
#include "esp_partition.h"

/* ST7735S 160x80 横屏。驱动方式照搬 esp32_bt_speaker/bt_display.c：
 * 手动 CS + 一次整帧 DMA 传输 + 完整初始化序列（含 16 字节 gamma）。
 * 原实现逐行 80 次传输且用硬件 CS，每行之间 CS 拉高，最后几行数据错位 -> 右下角杂色。 */

static uint16_t *fb;        /* RGB565, [y*LCD_W+x] */
static uint16_t *txfb;      /* 字节交换后的 DMA 发送缓冲 */
static const esp_partition_t *hzk;

static const char *TAG = "st7735";

#define PIN_SCLK PIN_LCD_SCLK
#define PIN_MOSI PIN_LCD_MOSI
#define PIN_CS   PIN_LCD_CS
#define PIN_DC   PIN_LCD_DC
#define PIN_RST  PIN_LCD_RST
#define PIN_BL   PIN_LCD_BL

#define MADCTL 0x68

/* 显示窗口参数，运行时可改用于校准 */
static int s_xoff = 1;   /* 新屏校准结果：组2 四边对称 */
static int s_yoff = 26;
static int s_win_w = LCD_W;
static int s_win_h = LCD_H;

static spi_device_handle_t s_spi;

static void ms(int n) { vTaskDelay(pdMS_TO_TICKS(n)); }

/* 手动控制 CS：命令与数据段共用一个低电平窗口，避免硬件 CS 在
 * 命令/数据之间拉高导致控制器丢弃后续参数。 */
static void cmd(uint8_t c, const uint8_t *data, size_t len)
{
    spi_transaction_t t;
    gpio_set_level((gpio_num_t)PIN_DC, 0);
    gpio_set_level((gpio_num_t)PIN_CS, 0);
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.tx_buffer = &c;
    spi_device_polling_transmit(s_spi, &t);
    if (data && len) {
        gpio_set_level((gpio_num_t)PIN_DC, 1);
        memset(&t, 0, sizeof(t));
        t.length = len * 8;
        t.tx_buffer = data;
        spi_device_polling_transmit(s_spi, &t);
    }
    gpio_set_level((gpio_num_t)PIN_CS, 1);
}

static void cmd1(uint8_t c, uint8_t v) { cmd(c, &v, 1); }

/* 读取控制器 ID（0x04 RDDID），判断是新屏还是旧屏型号。
 * 命令后需空读 1 字节 dummy，再读 3 字节 ID。 */
static void read_id(void)
{
    uint8_t dummy = 0, id[3] = {0};
    gpio_set_level((gpio_num_t)PIN_DC, 0);
    gpio_set_level((gpio_num_t)PIN_CS, 0);
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8; t.tx_buffer = &(uint8_t){0x04};
    spi_device_polling_transmit(s_spi, &t);
    gpio_set_level((gpio_num_t)PIN_DC, 1);
    memset(&t, 0, sizeof(t));
    t.length = 8; t.rx_buffer = &dummy;
    spi_device_polling_transmit(s_spi, &t);
    for (int i = 0; i < 3; i++) {
        memset(&t, 0, sizeof(t));
        t.length = 8; t.rx_buffer = &id[i];
        spi_device_polling_transmit(s_spi, &t);
    }
    gpio_set_level((gpio_num_t)PIN_CS, 1);
    ESP_LOGI(TAG, "RDDID: %02X %02X %02X", id[0], id[1], id[2]);
}

void lcd_set_window(int xoff, int yoff, int w, int h)
{
    s_xoff = xoff;
    s_yoff = yoff;
    s_win_w = (w > 0 && w <= LCD_W + 8) ? w : LCD_W;
    s_win_h = (h > 0 && h <= LCD_H + 8) ? h : LCD_H;
    ESP_LOGI(TAG, "window: xoff=%d yoff=%d w=%d h=%d", s_xoff, s_yoff, s_win_w, s_win_h);
}

void lcd_init(void)
{
    ESP_LOGI(TAG, "SCLK=%d MOSI=%d CS=%d DC=%d RST=%d BL=%d",
             PIN_SCLK, PIN_MOSI, PIN_CS, PIN_DC, PIN_RST, PIN_BL);

    size_t fb_bytes = LCD_W * LCD_H * 2;
    fb = heap_caps_malloc(fb_bytes, MALLOC_CAP_DMA);
    if (!fb) fb = heap_caps_malloc(fb_bytes, MALLOC_CAP_8BIT);
    /* txfb 必须按 32 字节对齐：SPI DMA 驱动要求 tx_buffer 地址对齐到
     * MAX(dma_align, cache_align)，本工程 CONFIG_ESP32S3_DATA_CACHE_LINE_SIZE=32，
     * 所以对齐必须 >=32；16 字节对齐仍会触发 priv TX buffer 动态分配，
     * 本项目 DMA 内存紧张导致分配失败、整帧刷不出去。
     * fb_bytes=25600 恰是 32 的倍数，配合 32 对齐地址可完全绕开该分配。 */
    txfb = heap_caps_aligned_alloc(32, fb_bytes, MALLOC_CAP_DMA);
    if (!txfb) txfb = heap_caps_aligned_alloc(32, fb_bytes, MALLOC_CAP_8BIT);
    if (!fb || !txfb) {
        ESP_LOGE(TAG, "framebuffer alloc failed");
        return;
    }
    memset(fb, 0, fb_bytes);

    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_DC) | (1ULL << PIN_RST) |
                        (1ULL << PIN_CS) | (1ULL << PIN_BL),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level((gpio_num_t)PIN_BL, 1);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = fb_bytes + 16,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t dev = {
        .clock_speed_hz = 20 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1,              /* CS 手动控制 */
        .queue_size = 4,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &dev, &s_spi));

    hzk = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x50, "hzk");
    ESP_LOGI(TAG, "HZK partition: %s", hzk ? "ok" : "MISSING");

    /* 硬件复位 */
    gpio_set_level((gpio_num_t)PIN_RST, 1); ms(20);
    gpio_set_level((gpio_num_t)PIN_RST, 0); ms(20);
    gpio_set_level((gpio_num_t)PIN_RST, 1); ms(120);

    cmd(0x01, NULL, 0); ms(120);         /* SWRESET */
    read_id();
    cmd(0x11, NULL, 0); ms(120);         /* SLPOUT */

    const uint8_t b1[] = { 0x01, 0x2C, 0x2D }; cmd(0xB1, b1, sizeof(b1));
    const uint8_t b2[] = { 0x01, 0x2C, 0x2D }; cmd(0xB2, b2, sizeof(b2));
    const uint8_t b3[] = { 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D }; cmd(0xB3, b3, sizeof(b3));
    const uint8_t b4[] = { 0x07 }; cmd(0xB4, b4, sizeof(b4));
    const uint8_t c0[] = { 0xA2, 0x02, 0x84 }; cmd(0xC0, c0, sizeof(c0));
    const uint8_t c1[] = { 0xC5 }; cmd(0xC1, c1, sizeof(c1));
    const uint8_t c2[] = { 0x0A, 0x00 }; cmd(0xC2, c2, sizeof(c2));
    const uint8_t c3[] = { 0x8A, 0x2A }; cmd(0xC3, c3, sizeof(c3));
    const uint8_t c4[] = { 0x8A, 0xEE }; cmd(0xC4, c4, sizeof(c4));
    const uint8_t c5[] = { 0x0E }; cmd(0xC5, c5, sizeof(c5));

    cmd(0x21, NULL, 0);                  /* INVON：这块 0.96 模组需要反色 */
    const uint8_t mad[] = { MADCTL }; cmd(0x36, mad, 1);
    const uint8_t col[] = { 0x05 }; cmd(0x3A, col, 1); /* 16bit */

    /* 完整 16 字节 gamma（原实现只发 11 字节，导致色阶异常） */
    const uint8_t e0[] = { 0x02, 0x1C, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2D,
                           0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10 };
    const uint8_t e1[] = { 0x03, 0x1D, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                           0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10 };
    cmd(0xE0, e0, sizeof(e0));
    cmd(0xE1, e1, sizeof(e1));

    cmd(0x13, NULL, 0); ms(10);          /* NORON */
    cmd(0x29, NULL, 0); ms(100);         /* DISPON */

    ESP_LOGI(TAG, "init done (%dx%d)", LCD_W, LCD_H);
}

void lcd_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    if (!fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) {
        uint16_t *row = fb + (y + r) * LCD_W + x;
        for (int i = 0; i < w; i++) row[i] = color;
    }
}

void lcd_hline(int x, int y, int w, uint16_t color) { lcd_fill_rect(x, y, w, 1, color); }

void lcd_pixel(int x, int y, uint16_t color)
{
    if (!fb) return;
    if (x < 0 || x >= LCD_W || y < 0 || y >= LCD_H) return;
    fb[y * LCD_W + x] = color;
}

/* 分段 DMA 传输：整帧 25600B 的 DMA priv buffer 在本项目分配失败
 * （audio/USB/miplay 占满 DMA 内存），逐行 320B 又会有事务切换导致的最左侧错位。
 * 折中：分成 8 段（每段 10 行 = 3200B），段缓冲 32 字节对齐静态分配：
 *   - 3200B 的 priv buffer 容易分配成功
 *   - 段内连续，减少边界数量（8 个而非 80 个）
 *   - 每段用 DMA_CAPABLE 缓冲 + 32B 对齐，尽量不触发 priv buffer 分配 */
#define SEG_ROWS 10
#define SEG_BYTES (LCD_W * SEG_ROWS * 2)   /* 160*10*2 = 3200 */
void lcd_flush(void)
{
    if (!fb) return;
    const uint8_t ca[] = { 0, (uint8_t)s_xoff, 0, (uint8_t)(s_xoff + s_win_w - 1) };
    const uint8_t ra[] = { 0, (uint8_t)s_yoff, 0, (uint8_t)(s_yoff + s_win_h - 1) };
    cmd(0x2A, ca, 4);
    cmd(0x2B, ra, 4);
    cmd(0x2C, NULL, 0);                  /* RAMWR */

    static uint8_t __attribute__((aligned(32))) segbuf[SEG_BYTES];
    int bytes_per_row = s_win_w * 2;

    gpio_set_level((gpio_num_t)PIN_DC, 1);
    gpio_set_level((gpio_num_t)PIN_CS, 0);
    for (int r = 0; r < s_win_h; r += SEG_ROWS) {
        int rows = (s_win_h - r < SEG_ROWS) ? (s_win_h - r) : SEG_ROWS;
        int n = 0;
        for (int rr = 0; rr < rows; rr++) {
            const uint16_t *src = fb + (r + rr) * LCD_W;
            for (int c = 0; c < s_win_w; c++) {
                uint16_t v = src[c];
                /* 高字节先：与测试项目验证过的 txfb=(c>>8)|(c<<8) 一致。
                 * 低字节先会导致青→黄、绿→红、灰→紫（黑不变）的字节序颠倒。 */
                segbuf[n++] = (uint8_t)(v >> 8);
                segbuf[n++] = (uint8_t)(v & 0xFF);
            }
        }
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = rows * bytes_per_row * 8;
        t.tx_buffer = segbuf;
        esp_err_t e = spi_device_polling_transmit(s_spi, &t);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "seg r=%d transmit failed: %s", r, esp_err_to_name(e));
            break;
        }
    }
    gpio_set_level((gpio_num_t)PIN_CS, 1);
}

void lcd_fill(uint16_t color) { lcd_fill_rect(0, 0, LCD_W, LCD_H, color); }

/* ---------------- 文字（16x16 全 BMP 点阵） ---------------- */
static int cp_advance(uint32_t cp) { return (cp >= 0x20 && cp < 0x2E80) ? 8 : 16; }

static int draw_cp(uint32_t cp, int x, int y, uint16_t color)
{
    int adv = cp_advance(cp);
    if (!hzk || cp < 0x20 || cp >= 0x10000) return adv;
    uint8_t buf[32];
    if (esp_partition_read(hzk, cp * 32, buf, 32) != ESP_OK) return adv;
    for (int row = 0; row < 16; row++) {
        uint8_t hi = buf[row * 2], lo = buf[row * 2 + 1];
        for (int col = 0; col < 8; col++) {
            if (hi & (1 << (7 - col))) lcd_pixel(x + col, y + row, color);
            if (lo & (1 << (7 - col))) lcd_pixel(x + 8 + col, y + row, color);
        }
    }
    return adv;
}

static uint32_t utf8_next(const uint8_t **pp)
{
    const uint8_t *p = *pp;
    uint32_t cp = 0; int len = 1;
    if      (p[0] < 0x80)           { cp = p[0]; len = 1; }
    else if ((p[0] & 0xE0) == 0xC0) { cp = ((p[0] & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
    else if ((p[0] & 0xF0) == 0xE0) { cp = ((p[0] & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
    else if ((p[0] & 0xF8) == 0xF0) { cp = ((p[0] & 0x07) << 18) | ((p[1] & 0x3F) << 12) |
                                            ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4; }
    *pp = p + len;
    return cp;
}

int lcd_text(int x, int y, const char *utf8, uint16_t color)
{
    const uint8_t *p = (const uint8_t *)utf8;
    int cx = x;
    while (*p) {
        cx += draw_cp(utf8_next(&p), cx, y, color);
        if (cx > LCD_W + 8) break;
    }
    return cx - x;
}

int lcd_text_width(const char *utf8)
{
    const uint8_t *p = (const uint8_t *)utf8;
    int w = 0;
    while (*p) w += cp_advance(utf8_next(&p));
    return w;
}

/* 1/2 缩放文字：16x16 字形采样成 8x8 */
static int draw_cp_half(uint32_t cp, int x, int y, uint16_t color)
{
    int adv = cp_advance(cp) / 2;
    if (!hzk || cp < 0x20 || cp >= 0x10000) return adv;
    uint8_t buf[32];
    if (esp_partition_read(hzk, cp * 32, buf, 32) != ESP_OK) return adv;
    for (int row = 0; row < 8; row++) {
        uint8_t hi = buf[row * 4], lo = buf[row * 4 + 2];
        for (int col = 0; col < 4; col++) {
            if (hi & (1 << (7 - col * 2))) lcd_pixel(x + col, y + row, color);
            if (lo & (1 << (7 - col * 2))) lcd_pixel(x + 4 + col, y + row, color);
        }
    }
    return adv;
}

int lcd_text_half(int x, int y, const char *utf8, uint16_t color)
{
    const uint8_t *p = (const uint8_t *)utf8;
    int cx = x;
    while (*p) {
        cx += draw_cp_half(utf8_next(&p), cx, y, color);
        if (cx > LCD_W + 4) break;
    }
    return cx - x;
}

int lcd_text_half_width(const char *utf8)
{
    const uint8_t *p = (const uint8_t *)utf8;
    int w = 0;
    while (*p) w += cp_advance(utf8_next(&p)) / 2;
    return w;
}
