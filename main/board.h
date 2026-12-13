#pragma once
#include <stdbool.h>

typedef enum {
    BOARD_TDONGLE = 0,      /* LilyGO T-Dongle-S3 */
    BOARD_POCKET  = 1,      /* Pocket-Dongle-S3 / "ESP32-S3-0.96LCD" */
    BOARD_COUNT
} board_id_t;

typedef struct {
    const char *name;       /* human readable */
    const char *key;        /* value used by 'set board <key>' */
    int lcd_mosi, lcd_sclk, lcd_cs, lcd_dc, lcd_rst;
    int lcd_bl;             /* -1 = backlight hard-wired on */
    bool lcd_bl_active_low;
    int lcd_spi_hz;
    int button;             /* active low, -1 = none */
    int led_di, led_ci;     /* APA102 data/clock, -1 = none */
} board_t;

const board_t *board_get(int id);
int board_find(const char *key);   /* -1 if unknown */
