#pragma once

#include <stdint.h>
#include "driver/rmt_types.h"

/* One DevKitC-1 v1.1 LED, 20 MHz RMT clock, GRB wire order. */
static inline void antenna_rgb_symbols(rmt_symbol_word_t symbols[25], uint8_t red, uint8_t green, uint8_t blue)
{
    const uint8_t grb[] = {green, red, blue};
    unsigned index = 0;
    for (unsigned color = 0; color < sizeof grb; color++) {
        for (uint8_t bit = 0x80; bit; bit >>= 1) {
            unsigned high = (grb[color] & bit) ? 13 : 7;
            symbols[index++] = (rmt_symbol_word_t){
                .level0 = 1, .duration0 = high, .level1 = 0, .duration1 = 25 - high,
            };
        }
    }
    symbols[index] = (rmt_symbol_word_t){.duration0 = 3000, .duration1 = 3000};
}
