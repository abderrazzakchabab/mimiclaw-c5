#pragma once

/* Minimal framebuffer drawing for the 320x240 screen. Text is Latin-1 bytes
 * (see gfx_to_latin1) drawn with the Terminus 8x16 font. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GFX_FONT_W 8
#define GFX_FONT_H 16

/* RGB565 swapped into the panel's big-endian byte order. */
#define GFX_RGB(r, g, b) ((uint16_t)( \
    ((((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3))) >> 8) | \
    (((((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3))) & 0xFF) << 8)))

#define COL_BG     GFX_RGB(14, 17, 22)
#define COL_BAR    GFX_RGB(26, 31, 40)
#define COL_TXT    GFX_RGB(230, 232, 235)
#define COL_DIM    GFX_RGB(130, 138, 150)
#define COL_ACC    GFX_RGB(79, 195, 247)
#define COL_OK     GFX_RGB(102, 187, 106)
#define COL_WARN   GFX_RGB(255, 183, 77)
#define COL_ERR    GFX_RGB(239, 83, 80)
#define COL_BTN    GFX_RGB(38, 46, 58)
#define COL_BTN_HI GFX_RGB(52, 64, 82)

bool gfx_init(void);
uint16_t *gfx_fb(void);
void gfx_fill(uint16_t c);
void gfx_rect(int x, int y, int w, int h, uint16_t c);
void gfx_frame(int x, int y, int w, int h, uint16_t c);
/* Filled circle. */
void gfx_circle(int cx, int cy, int r, uint16_t c);
/* Draw len bytes (len < 0: whole string). Returns the x after the text. */
int gfx_text(int x, int y, const char *s, int len, uint16_t fg, int scale);
void gfx_text_center(int cx, int y, const char *s, uint16_t fg, int scale);

/* Convert UTF-8 to drawable Latin-1: typographic punctuation becomes ASCII,
 * emoji and other unsupported characters are dropped, light Markdown (**, __,
 * `, leading #) is removed. Writes at most out_size-1 bytes plus NUL. */
size_t gfx_to_latin1(const char *utf8, char *out, size_t out_size);

/* Word-wrap: returns the number of bytes of s that fit on one line of `cols`
 * characters (stopping at '\n', which the caller skips), and sets *next to
 * where the following line starts. */
int gfx_wrap_line(const char *s, int cols, const char **next);
