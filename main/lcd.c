/* ST7735S 80x160 SPI panel driver with a 160x80 landscape RGB565 framebuffer */
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "lcd.h"
#include "font5x7.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "lcd"
#define LCD_HOST SPI2_HOST
#define CHUNK_LINES 20

static spi_device_handle_t s_spi;
static const board_t *s_board;
static uint16_t *s_fb;          /* byte-swapped RGB565, ready for the panel */
static int s_xoff, s_yoff;
static bool s_bl_pwm;

static void lcd_write(const void *data, size_t len, bool is_data)
{
    if (!len) return;
    gpio_set_level(s_board->lcd_dc, is_data);
    spi_transaction_t t = { 0 };
    if (len <= 4) {
        t.flags = SPI_TRANS_USE_TXDATA;
        memcpy(t.tx_data, data, len);
    } else {
        t.tx_buffer = data;
    }
    t.length = len * 8;
    esp_err_t e = spi_device_polling_transmit(s_spi, &t);
    if (e != ESP_OK) ESP_LOGW(TAG, "SPI transmit failed: %s", esp_err_to_name(e));
}

static void lcd_cmd(uint8_t cmd, const uint8_t *data, size_t len)
{
    lcd_write(&cmd, 1, false);
    if (len) lcd_write(data, len, true);
}

static void backlight_set(uint8_t pct)
{
    if (!s_bl_pwm) return;
    uint32_t duty = (uint32_t)pct * 255 / 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void lcd_reconfigure(const wb_config_t *c)
{
    /* Landscape: MV swaps axes; flip selects the 180 degree variant */
    uint8_t madctl = c->lcd_flip ? 0x60 /* MX|MV */ : 0xA0 /* MY|MV */;
    if (c->lcd_bgr) madctl |= 0x08;
    lcd_cmd(0x36, &madctl, 1);
    lcd_cmd(c->lcd_invert ? 0x21 : 0x20, NULL, 0);
    /* the 80x160 glass is centred in the 132x162 controller RAM, so the offsets are
     * symmetric and do not change with mirroring; in landscape the roles swap */
    s_xoff = c->lcd_rowofs;
    s_yoff = c->lcd_colofs;
    backlight_set(c->lcd_bright);
}

bool lcd_init(const board_t *b, const wb_config_t *c)
{
    s_board = b;
    s_fb = heap_caps_malloc(LCD_W * LCD_H * 2, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    if (!s_fb) {
        ESP_LOGE(TAG, "no memory for framebuffer, running headless");
        return false;
    }
    memset(s_fb, 0, LCD_W * LCD_H * 2);

    gpio_config_t io = { .pin_bit_mask = (1ULL << b->lcd_dc) | (1ULL << b->lcd_rst), .mode = GPIO_MODE_OUTPUT };
    gpio_config(&io);

    spi_bus_config_t bus = {
        .mosi_io_num = b->lcd_mosi, .miso_io_num = -1, .sclk_io_num = b->lcd_sclk,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * CHUNK_LINES * 2,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    spi_device_interface_config_t dev = {
        .clock_speed_hz = b->lcd_spi_hz, .mode = 0, .spics_io_num = b->lcd_cs, .queue_size = 2,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(LCD_HOST, &dev, &s_spi));

    if (b->lcd_bl >= 0) {
        ledc_timer_config_t tc = {
            .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT,
            .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
        };
        ledc_timer_config(&tc);
        ledc_channel_config_t cc = {
            .gpio_num = b->lcd_bl, .speed_mode = LEDC_LOW_SPEED_MODE, .channel = LEDC_CHANNEL_0,
            .timer_sel = LEDC_TIMER_0, .duty = 0, .flags.output_invert = b->lcd_bl_active_low,
        };
        ledc_channel_config(&cc);
        s_bl_pwm = true;
    }

    /* hardware reset */
    gpio_set_level(b->lcd_rst, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(b->lcd_rst, 1);
    vTaskDelay(pdMS_TO_TICKS(120));

    lcd_cmd(0x01, NULL, 0);                          /* SWRESET */
    vTaskDelay(pdMS_TO_TICKS(150));
    lcd_cmd(0x11, NULL, 0);                          /* SLPOUT */
    vTaskDelay(pdMS_TO_TICKS(120));
    lcd_cmd(0xB1, (const uint8_t[]){ 0x01, 0x2C, 0x2D }, 3);
    lcd_cmd(0xB2, (const uint8_t[]){ 0x01, 0x2C, 0x2D }, 3);
    lcd_cmd(0xB3, (const uint8_t[]){ 0x01, 0x2C, 0x2D, 0x01, 0x2C, 0x2D }, 6);
    lcd_cmd(0xB4, (const uint8_t[]){ 0x07 }, 1);     /* column inversion */
    lcd_cmd(0xC0, (const uint8_t[]){ 0xA2, 0x02, 0x84 }, 3);
    lcd_cmd(0xC1, (const uint8_t[]){ 0xC5 }, 1);
    lcd_cmd(0xC2, (const uint8_t[]){ 0x0A, 0x00 }, 2);
    lcd_cmd(0xC3, (const uint8_t[]){ 0x8A, 0x2A }, 2);
    lcd_cmd(0xC4, (const uint8_t[]){ 0x8A, 0xEE }, 2);
    lcd_cmd(0xC5, (const uint8_t[]){ 0x0E }, 1);
    lcd_cmd(0x3A, (const uint8_t[]){ 0x05 }, 1);     /* 16 bpp */
    lcd_cmd(0xE0, (const uint8_t[]){ 0x02, 0x1c, 0x07, 0x12, 0x37, 0x32, 0x29, 0x2d,
                                     0x29, 0x25, 0x2B, 0x39, 0x00, 0x01, 0x03, 0x10 }, 16);
    lcd_cmd(0xE1, (const uint8_t[]){ 0x03, 0x1d, 0x07, 0x06, 0x2E, 0x2C, 0x29, 0x2D,
                                     0x2E, 0x2E, 0x37, 0x3F, 0x00, 0x00, 0x02, 0x10 }, 16);
    lcd_reconfigure(c);
    lcd_cmd(0x13, NULL, 0);                          /* NORON */
    vTaskDelay(pdMS_TO_TICKS(10));
    lcd_flush();
    lcd_cmd(0x29, NULL, 0);                          /* DISPON */
    backlight_set(c->lcd_bright);
    ESP_LOGI(TAG, "ST7735 initialised on %s", b->name);
    return true;
}

void lcd_flush(void)
{
    uint16_t x0 = s_xoff, x1 = s_xoff + LCD_W - 1, y0 = s_yoff, y1 = s_yoff + LCD_H - 1;
    uint8_t ca[4] = { x0 >> 8, x0 & 0xFF, x1 >> 8, x1 & 0xFF };
    uint8_t ra[4] = { y0 >> 8, y0 & 0xFF, y1 >> 8, y1 & 0xFF };
    lcd_cmd(0x2A, ca, 4);
    lcd_cmd(0x2B, ra, 4);
    lcd_cmd(0x2C, NULL, 0);
    for (int y = 0; y < LCD_H; y += CHUNK_LINES) {
        lcd_write(&s_fb[y * LCD_W], LCD_W * CHUNK_LINES * 2, true);
    }
}

void lcd_power(bool on)
{
    lcd_cmd(on ? 0x29 : 0x28, NULL, 0);
    if (s_bl_pwm) {
        wb_config_t c;
        config_snapshot(&c);
        backlight_set(on ? c.lcd_bright : 0);
    }
}

/* ------------------------------------------------------------------------ */

static inline uint16_t sw(uint16_t c) { return (c >> 8) | (c << 8); }

void fb_clear(uint16_t color)
{
    uint16_t c = sw(color);
    for (int i = 0; i < LCD_W * LCD_H; i++) s_fb[i] = c;
}

void fb_rect(int x, int y, int w, int h, uint16_t color)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > LCD_W) w = LCD_W - x;
    if (y + h > LCD_H) h = LCD_H - y;
    if (w <= 0 || h <= 0) return;
    uint16_t c = sw(color);
    for (int j = y; j < y + h; j++) {
        uint16_t *p = &s_fb[j * LCD_W + x];
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static void fb_char(int x, int y, char ch, uint16_t fg, uint16_t bg, int s)
{
    if (ch < 0x20 || ch > 0x7E) ch = '?';
    const uint8_t *g = font5x7[ch - 0x20];
    for (int col = 0; col < 6; col++) {
        uint8_t bits = col < 5 ? g[col] : 0;
        for (int row = 0; row < 8; row++) {
            fb_rect(x + col * s, y + row * s, s, s, (bits >> row) & 1 ? fg : bg);
        }
    }
}

int fb_text(int x, int y, const char *s, uint16_t fg, uint16_t bg, int scale)
{
    while (*s && x <= LCD_W - 6 * scale) {
        fb_char(x, y, *s++, fg, bg, scale);
        x += 6 * scale;
    }
    return x;
}

int fb_textf(int x, int y, uint16_t fg, uint16_t bg, int scale, const char *fmt, ...)
{
    char buf[48];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    return fb_text(x, y, buf, fg, bg, scale);
}
