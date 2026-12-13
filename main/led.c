/* Single APA102 on the T-Dongle-S3, bit-banged (only a few bytes per update) */
#include "led.h"
#include "driver/gpio.h"
#include "rom/ets_sys.h"

static int s_di = -1, s_ci = -1;

static void tx_byte(uint8_t v)
{
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(s_di, (v >> i) & 1);
        gpio_set_level(s_ci, 1);
        gpio_set_level(s_ci, 0);
    }
}

void led_init(const board_t *b)
{
    if (b->led_di < 0 || b->led_ci < 0) return;
    s_di = b->led_di;
    s_ci = b->led_ci;
    gpio_config_t io = { .pin_bit_mask = (1ULL << s_di) | (1ULL << s_ci), .mode = GPIO_MODE_OUTPUT };
    gpio_config(&io);
    gpio_set_level(s_ci, 0);
    led_set(0, 0, 0);
}

void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_di < 0) return;
    for (int i = 0; i < 4; i++) tx_byte(0x00);     /* start frame */
    tx_byte(0xE0 | 4);                              /* global brightness 4/31 */
    tx_byte(b);                                     /* BGR order */
    tx_byte(g);
    tx_byte(r);
    for (int i = 0; i < 4; i++) tx_byte(0xFF);     /* end frame */
}
