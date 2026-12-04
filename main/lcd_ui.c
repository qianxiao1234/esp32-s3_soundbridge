#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

#include "lcd_ui.h"
#include "st7735.h"
#include "audio_pipe.h"
#include "usb_audio.h"
#include "miplay.h"

static const char *TAG = "lcd_ui";

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

/* ---- 配色 ---- */
#define C_BG      RGB565(0, 0, 0)
#define C_WHITE   RGB565(255, 255, 255)
#define C_GREEN   RGB565(0, 255, 0)     /* 顶栏：当前已连接来源（绿色） */
#define C_CYAN    RGB565(0, 220, 255)
#define C_YELLOW  RGB565(255, 200, 0)   /* 顶栏：妙播连接中 */
#define C_PURPLE  RGB565(160, 80, 255)  /* 顶栏：妙播流断但 TCP 仍连 */
#define C_DIM     RGB565(90, 90, 90)    /* 顶栏：未连接的来源 */

/* 布局常量 */
#define SEP_Y     17
#define BAR_H     2
#define GLYPH_H   16
#define LINE_H    17

/* 顶栏三来源 */
typedef enum { SRC_USB = 0, SRC_DLNA, SRC_CAST } src_t;
static const char *LABELS[] = { "USB", "DLNA", "CAST" };

/* 当前显示内容缓存（避免重复刷屏） */
typedef struct {
    int  src;
    int  vol;
    int  conn;      /* 妙播连接状态：参与比较，保证黄→绿能触发重绘 */
    char title[64];
    char artist[64];
} view_t;
static view_t s_view = { -1, -1, -1, "", "" };
static view_t s_last = { -99, -99, -99, "\1", "\1" };  /* 强制首帧刷新 */

/* ---- HTML/XML 实体解码：把 s 中的 &amp; &lt; &gt; &quot; &apos; &#NN; 就地解码 ---- */
static void xml_unescape(char *s)
{
    if (!s) return;
    char *dst = s;
    const char *p = s;
    while (*p) {
        if (*p == '&') {
            if      (!strncmp(p, "&amp;",  5)) { *dst++ = '&';  p += 5; continue; }
            else if (!strncmp(p, "&lt;",   4)) { *dst++ = '<';  p += 4; continue; }
            else if (!strncmp(p, "&gt;",   4)) { *dst++ = '>';  p += 4; continue; }
            else if (!strncmp(p, "&quot;", 6)) { *dst++ = '"';  p += 6; continue; }
            else if (!strncmp(p, "&apos;", 6)) { *dst++ = '\''; p += 6; continue; }
            else if (!strncmp(p, "&#", 2)) {
                const char *q = p + 2;
                int base = 10;
                if (*q == 'x' || *q == 'X') { base = 16; q++; }
                unsigned code = 0;
                while (*q && isxdigit((unsigned char)*q)) {
                    int d = isdigit((unsigned char)*q) ? (*q - '0') : (tolower((unsigned char)*q) - 'a' + 10);
                    code = code * base + d;
                    q++;
                }
                if (*q == ';' && code > 0 && code < 0x10000) {
                    /* UTF-8 编码该码点 */
                    if (code < 0x80) {
                        *dst++ = (char)code;
                    } else if (code < 0x800) {
                        *dst++ = (char)(0xC0 | (code >> 6));
                        *dst++ = (char)(0x80 | (code & 0x3F));
                    } else {
                        *dst++ = (char)(0xE0 | (code >> 12));
                        *dst++ = (char)(0x80 | ((code >> 6) & 0x3F));
                        *dst++ = (char)(0x80 | (code & 0x3F));
                    }
                    p = q + 1;
                    continue;
                }
            }
        }
        *dst++ = *p++;
    }
    *dst = 0;
}

/* ---- 从 DIDL-Lite XML 里提取指定标签的文本内容 ---- */
static bool xml_tag(const char *xml, const char *tag, char *out, size_t out_len)
{
    if (!xml || !tag || !out || out_len == 0) return false;
    char open[48], close[48];
    snprintf(open, sizeof(open), "<%s", tag);
    snprintf(close, sizeof(close), "</%s>", tag);

    const char *p = strstr(xml, open);
    while (p) {
        /* 找到 '>' 作为起始标签结束（跳过可能的属性） */
        const char *gt = strchr(p, '>');
        if (!gt) return false;
        /* 自闭合 <tag/> 跳过 */
        if (gt > p && gt[-1] == '/') { p = strstr(gt + 1, open); continue; }
        const char *begin = gt + 1;
        const char *end = strstr(begin, close);
        if (!end) return false;
        size_t len = (size_t)(end - begin);
        if (len >= out_len) len = out_len - 1;
        memcpy(out, begin, len);
        out[len] = 0;
        xml_unescape(out);
        /* 去掉首尾空白 */
        while (*out && isspace((unsigned char)*out)) memmove(out, out + 1, strlen(out));
        size_t l = strlen(out);
        while (l && isspace((unsigned char)out[l - 1])) out[--l] = 0;
        return true;
    }
    return false;
}

/* 尝试多个候选标签名（不同 UPnP 服务端用 dc:title 或 title 等） */
static bool xml_tag_any(const char *xml, const char *const *tags, char *out, size_t out_len)
{
    for (int i = 0; tags[i]; i++) {
        if (xml_tag(xml, tags[i], out, out_len) && out[0]) return true;
    }
    out[0] = 0;
    return false;
}

static src_t current_source(void)
{
    /* USB 是最高优先级：主机一连上（含静音）USB 就一直高亮，
     * DLNA/妙播在 USB 连接期间已被 arbiter_usb(true) 暂停/停止。 */
    if (usb_audio_connected()) return SRC_USB;
#if CONFIG_MIPLAY_ENABLE
    miplay_conn_state_t cs = miplay_conn_state();
    if (cs == MIPLAY_CONN_CONNECTING || cs == MIPLAY_CONN_CONNECTED ||
        cs == MIPLAY_CONN_STREAM_ENDED) return SRC_CAST;
#endif
    if (ap_ext_active()) return SRC_USB;
    /* 仅 DLNA 真的在播放/暂停时才高亮 DLNA；都空闲时返回 -1 不高亮任何标签 */
    if (ap_state() == AP_PLAYING || ap_state() == AP_PAUSED) return SRC_DLNA;
    return (src_t)-1;
}

/* 采集当前应显示的内容。注意 ap_media_snapshot 在堆上返回，必须 free。 */
static void collect_view(void)
{
    s_view.src = (int)current_source();
#if CONFIG_MIPLAY_ENABLE
    s_view.conn = (int)miplay_conn_state();
#else
    s_view.conn = 0;
#endif

    s_view.vol = ap_volume();

    /* 默认无元数据，按来源填充 */
    s_view.title[0] = 0;
    s_view.artist[0] = 0;

    if (s_view.src == SRC_USB) {
        /* USB UAC：歌名行显示主机下发的采样率/位深，歌手行留空 */
        uint32_t hz = 0; int bits = 0;
        ap_ext_format(&hz, &bits);
        snprintf(s_view.title, sizeof(s_view.title), "%luHz/%dbit",
                 (unsigned long)hz, bits);
    } else if (s_view.src == SRC_CAST) {
#if CONFIG_MIPLAY_ENABLE
        miplay_media_info(s_view.title, sizeof(s_view.title),
                          s_view.artist, sizeof(s_view.artist));
#endif
    } else if (s_view.src == SRC_DLNA) {
        char *uri = NULL, *meta = NULL;
        if (ap_media_snapshot(&uri, &meta) && meta && meta[0]) {
            static const char *const title_tags[]  = { "dc:title", "title", "DIDL-Lite:title", NULL };
            static const char *const artist_tags[] = { "upnp:artist", "dc:creator", "artist", "creator", NULL };
            xml_tag_any(meta, title_tags,  s_view.title,  sizeof(s_view.title));
            xml_tag_any(meta, artist_tags, s_view.artist, sizeof(s_view.artist));
        }
        free(uri);
        free(meta);
    }
}

static void draw_top_bar(int selected, int conn_state)
{
    int n = 3, gap = 14;
    int w[3], total = 0;
    for (int i = 0; i < n; i++) { w[i] = lcd_text_width(LABELS[i]); total += w[i]; }
    total += gap * (n - 1);
    int x = (LCD_W - total) / 2;
    if (x < 0) x = 0;
    for (int i = 0; i < n; i++) {
        uint16_t c = C_DIM;
        if (i == selected) {
            if (i == SRC_CAST) {
                /* CAST 四态：连接中黄、推流中绿、流断TCP仍在紫 */
                if      (conn_state == MIPLAY_CONN_CONNECTING)   c = C_YELLOW;
                else if (conn_state == MIPLAY_CONN_STREAM_ENDED) c = C_PURPLE;
                else c = C_GREEN;
            } else {
                c = C_GREEN;
            }
        }
        lcd_text(x, 0, LABELS[i], c);
        x += w[i] + gap;
    }
    lcd_hline(0, SEP_Y, LCD_W, C_DIM);
}

static int draw_text_wrapped(const char *s, int x, int y, int max_w, uint16_t color, int line_h)
{
    const char *p = s;
    int cx = x, cy = y;
    while (*p) {
        int len = 1;
        unsigned char c0 = (unsigned char)*p;
        if      (c0 >= 0xF0) len = 4;
        else if (c0 >= 0xE0) len = 3;
        else if (c0 >= 0xC0) len = 2;
        char ch[5] = {0};
        memcpy(ch, p, len);
        int adv = lcd_text_width(ch);
        /* 一行放不下就丢弃后续内容，不换行（避免歌名/歌手挤占彼此行） */
        if (cx + adv > x + max_w) break;
        lcd_text(cx, cy, ch, color);
        cx += adv;
        p += len;
    }
    return cy - y + line_h;
}

static bool view_changed(void)
{
    return s_view.src != s_last.src || s_view.vol != s_last.vol ||
           s_view.conn != s_last.conn ||
           strcmp(s_view.title, s_last.title) || strcmp(s_view.artist, s_last.artist);
}

static void render(void)
{
    lcd_fill(C_BG);
    draw_top_bar(s_view.src, s_view.conn);

    /* 歌名+歌手：上留白、行间距、下留白三者均分剩余空间 */
    int content_top = SEP_Y + 1;                   /* 18 */
    int bar_y = LCD_H - BAR_H - 1;                /* 77 */
    int content_bottom = bar_y - 1;               /* 76 */
    int avail = content_bottom - content_top + 1; /* 59 */
    int gap = (avail - GLYPH_H * 2) / 3;          /* 9 */
    if (gap < 0) gap = 0;
    int title_y = content_top + gap;              /* 27 */
    int artist_y = title_y + GLYPH_H + gap;       /* 52 */

    if (s_view.title[0]) {
        draw_text_wrapped(s_view.title, 4, title_y, LCD_W - 8, C_CYAN, LINE_H);
    }
    if (s_view.artist[0]) {
        lcd_text(4, artist_y, s_view.artist, C_YELLOW);
    }

    int bar_w = LCD_W * s_view.vol / 100;
    if (bar_w > LCD_W) bar_w = LCD_W;
    if (bar_w < 0) bar_w = 0;
    lcd_fill_rect(0, bar_y, LCD_W, BAR_H, RGB565(20, 20, 20));
    lcd_fill_rect(0, bar_y, bar_w, BAR_H, C_CYAN);

    lcd_flush();

    s_last = s_view;
}

static void lcd_ui_task(void *arg)
{
    while (1) {
        collect_view();
        if (view_changed()) {
            render();
            ESP_LOGI(TAG, "刷新 src=%d conn=%d vol=%d title=%s artist=%s",
                     s_view.src, s_view.conn, s_view.vol, s_view.title, s_view.artist);
        }
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

void lcd_ui_start(void)
{
    lcd_init();
    xTaskCreate(lcd_ui_task, "lcd_ui", 4096, NULL, 3, NULL);
    ESP_LOGI(TAG, "LCD UI 已启动（USB/DLNA/CAST + 音量条）");
}
