#pragma once
#include <stdint.h>
#include <stdbool.h>
#include "board.h"
#include "config.h"

#define LCD_W 160
#define LCD_H 80

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
#define C_BLACK   RGB565(0, 0, 0)
#define C_WHITE   RGB565(255, 255, 255)
#define C_GREY    RGB565(130, 140, 150)
#define C_DGREY   RGB565(40, 48, 56)
#define C_RED     RGB565(255, 70, 70)
#define C_GREEN   RGB565(80, 220, 100)
#define C_BLUE    RGB565(40, 110, 220)
#define C_CYAN    RGB565(80, 200, 255)
#define C_YELLOW  RGB565(255, 210, 40)
#define C_ORANGE  RGB565(255, 140, 0)
#define C_MAGENTA RGB565(230, 80, 230)

bool lcd_init(const board_t *b, const wb_config_t *c);   /* false if out of memory */
void lcd_reconfigure(const wb_config_t *c);   /* orientation/inversion/offset/brightness */
void lcd_flush(void);
void lcd_power(bool on);

/* framebuffer drawing (160x80 landscape) */
void fb_clear(uint16_t color);
void fb_rect(int x, int y, int w, int h, uint16_t color);
/* draws text with the 5x7 font; scale 1 => 6x8 cell. Returns x after text. */
int  fb_text(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale);
int  fb_textf(int x, int y, uint16_t fg, uint16_t bg, int scale, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
