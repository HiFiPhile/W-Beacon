#pragma once
#include <stdint.h>
#include "board.h"

void led_init(const board_t *b);
void led_set(uint8_t r, uint8_t g, uint8_t b);   /* no-op on boards without LED */
