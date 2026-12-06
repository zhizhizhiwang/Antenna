# GMT020-02-8P VER:1.21 · ST7789 240 × 320

The eight-wire panel takes write-only, four-wire SPI. The board reports this optional assembly when the operator enables it. The panel has no wired readback.

| Panel signal | DevKitC-1 connection |
| --- | --- |
| GND | GND |
| VCC | 3V3 |
| SCL / SCK | GPIO12, SPI2 SCLK |
| SDA / DIN | GPIO11, SPI2 MOSI |
| RES / RST | GPIO5, active low |
| DC / A0 | GPIO4, command low / data high |
| CS | GPIO10, SPI2 CS0 |
| BLK / BL | 3V3, backlight always on |

From the platform SDK run `python build.py peripherals/st7789.c`. Deploy it and invoke `draw_test_pattern`. Expect red, green and blue vertical bands with a white square at the top left. Check all four edges in portrait orientation. A completed SPI write records the transmitted bytes. Colour and orientation require a visual observation.

For custom drawing use the native SPI2 master in mode 0. Issue SLPOUT and DISPON with the prescribed delays, select RGB565, set the inclusive column and row bounds, then send high-byte-first pixels after RAMWR. Bounded DMA strips avoid a 153,600-byte framebuffer. The example starts at 10 MHz for jumper wires. Measure before raising the clock. [IDF SPI master](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s3/api-reference/peripherals/spi_master.html) · [Same-silkscreen wiring](https://github.com/EduSantander/esp32_tft_st7789/blob/main/README.md)
