#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t codepoint;
    uint32_t bitmap_offset;
    uint8_t width;
    uint8_t height;
    uint8_t advance;
} ui_glyph_t;

typedef struct {
    const ui_glyph_t *glyphs;
    size_t glyph_count;
    const uint8_t *bitmap;
    uint8_t line_height;
} ui_font_t;

typedef struct {
    uint16_t width;
    uint16_t height;
    const uint8_t *data; /* big-endian RGB565 + alpha */
} ui_image_t;

extern const ui_font_t ui_font_16;
extern const ui_font_t ui_font_20;
extern const ui_font_t ui_font_28;
extern const ui_font_t ui_font_36;
extern const ui_image_t ui_img_nrf54l15_large;
extern const ui_image_t ui_img_nrf52840_large;

#define UI_IDLE_SIZE 356
#define UI_IDLE_FRAMES 12
