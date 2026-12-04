#pragma once
#include <stdint.h>

#define LCD_W 160
#define LCD_H 80

void lcd_init(void);
void lcd_set_window(int xoff, int yoff, int w, int h);
void lcd_fill(uint16_t color);
void lcd_fill_rect(int x, int y, int w, int h, uint16_t color);
void lcd_pixel(int x, int y, uint16_t color);
void lcd_flush(void);                                  /* 把帧缓冲刷到屏 */
int  lcd_text(int x, int y, const char *utf8, uint16_t color);
int  lcd_text_width(const char *utf8);
int  lcd_text_half(int x, int y, const char *utf8, uint16_t color);   /* 半尺寸（8px 高） */
int  lcd_text_half_width(const char *utf8);
void lcd_hline(int x, int y, int w, uint16_t color);
