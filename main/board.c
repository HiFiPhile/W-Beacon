#include <string.h>
#include <strings.h>
#include "board.h"

/* Pin maps taken from the schematics in doc/ */
static const board_t s_boards[BOARD_COUNT] = {
    [BOARD_TDONGLE] = {
        .name = "T-Dongle-S3", .key = "tdongle",
        .lcd_mosi = 3, .lcd_sclk = 5, .lcd_cs = 4, .lcd_dc = 2, .lcd_rst = 1,
        .lcd_bl = 38, .lcd_bl_active_low = true,     /* SI2301 P-FET high-side switch */
        .lcd_spi_hz = 26 * 1000 * 1000,
        .button = 0,
        .led_di = 40, .led_ci = 39,                  /* APA102 */
    },
    [BOARD_POCKET] = {
        .name = "Pocket-Dongle-S3", .key = "pocket",
        .lcd_mosi = 11, .lcd_sclk = 10, .lcd_cs = 12, .lcd_dc = 13, .lcd_rst = 14,
        .lcd_bl = -1, .lcd_bl_active_low = false,    /* LEDK tied to GND via 10R */
        .lcd_spi_hz = 26 * 1000 * 1000,
        .button = 0,
        .led_di = -1, .led_ci = -1,
    },
};

const board_t *board_get(int id)
{
    if (id < 0 || id >= BOARD_COUNT) id = 0;
    return &s_boards[id];
}

int board_find(const char *key)
{
    for (int i = 0; i < BOARD_COUNT; i++) {
        if (strcasecmp(key, s_boards[i].key) == 0) return i;
    }
    return -1;
}
