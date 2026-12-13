#include "display_gfx.h"
#include "display_hw.h"
#include "font_terminus16.h"

#include <string.h>
#include "esp_heap_caps.h"

static uint16_t *s_fb;

bool gfx_init(void)
{
    s_fb = heap_caps_malloc(DISP_W * DISP_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    return s_fb != NULL;
}

uint16_t *gfx_fb(void) { return s_fb; }

void gfx_rect(int x, int y, int w, int h, uint16_t c)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > DISP_W) w = DISP_W - x;
    if (y + h > DISP_H) h = DISP_H - y;
    if (w <= 0 || h <= 0) return;
    for (int r = y; r < y + h; r++) {
        uint16_t *p = s_fb + r * DISP_W + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

void gfx_fill(uint16_t c) { gfx_rect(0, 0, DISP_W, DISP_H, c); }

void gfx_frame(int x, int y, int w, int h, uint16_t c)
{
    gfx_rect(x, y, w, 1, c);
    gfx_rect(x, y + h - 1, w, 1, c);
    gfx_rect(x, y, 1, h, c);
    gfx_rect(x + w - 1, y, 1, h, c);
}

void gfx_circle(int cx, int cy, int r, uint16_t c)
{
    for (int dy = -r; dy <= r; dy++) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r * r) dx++;
        gfx_rect(cx - dx, cy + dy, 2 * dx + 1, 1, c);
    }
}

static int glyph_index(uint8_t ch)
{
    if (ch >= 0x20 && ch <= 0x7E) return ch - 0x20;
    if (ch >= 0xA0) return 95 + ch - 0xA0;
    return '?' - 0x20;
}

static void draw_char(int x, int y, uint8_t ch, uint16_t fg, int scale)
{
    const uint8_t *g = font_t16[glyph_index(ch)];
    for (int r = 0; r < GFX_FONT_H; r++) {
        uint8_t bits = g[r];
        if (!bits) continue;
        for (int c = 0; c < GFX_FONT_W; c++) {
            if (!(bits & (0x80 >> c))) continue;
            int px = x + c * scale, py = y + r * scale;
            if (scale == 1) {
                if (px >= 0 && px < DISP_W && py >= 0 && py < DISP_H) s_fb[py * DISP_W + px] = fg;
            } else {
                gfx_rect(px, py, scale, scale, fg);
            }
        }
    }
}

int gfx_text(int x, int y, const char *s, int len, uint16_t fg, int scale)
{
    if (len < 0) len = (int)strlen(s);
    for (int i = 0; i < len && x < DISP_W; i++) {
        draw_char(x, y, (uint8_t)s[i], fg, scale);
        x += GFX_FONT_W * scale;
    }
    return x;
}

void gfx_text_center(int cx, int y, const char *s, uint16_t fg, int scale)
{
    int w = (int)strlen(s) * GFX_FONT_W * scale;
    gfx_text(cx - w / 2, y, s, -1, fg, scale);
}

static uint32_t utf8_next(const char **p)
{
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t cp;
    int n;
    if (s[0] < 0x80) {
        cp = s[0]; n = 1;
    } else if ((s[0] & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x1F) << 6) | (s[1] & 0x3F); n = 2;
    } else if ((s[0] & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F); n = 3;
    } else if ((s[0] & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 &&
               (s[3] & 0xC0) == 0x80) {
        cp = ((uint32_t)(s[0] & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
             ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F); n = 4;
    } else {
        cp = 0xFFFD; n = 1;
    }
    *p += n;
    return cp;
}

/* Returns an ASCII replacement for common typographic characters, or NULL. */
static const char *translit(uint32_t cp)
{
    switch (cp) {
    case 0x2018: case 0x2019: case 0x201A: case 0x2032: return "'";
    case 0x201C: case 0x201D: case 0x201E: case 0x2033: return "\"";
    case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: return "-";
    case 0x2026: return "...";
    case 0x2022: case 0x25CF: case 0x25AA: case 0x2023: return "*";
    case 0x2192: case 0x27A1: return "->";
    case 0x2190: return "<-";
    case 0x2713: case 0x2714: case 0x2705: return "ok";
    case 0x00A0: case 0x2002: case 0x2003: case 0x2009: case 0x202F: return " ";
    case 0x20AC: return "EUR";
    default: return NULL;
    }
}

size_t gfx_to_latin1(const char *in, char *out, size_t out_size)
{
    size_t o = 0;
    bool line_start = true;
    int newlines = 0;
    if (!out_size) return 0;
    while (*in && o + 4 < out_size) {
        /* light Markdown cleanup */
        if ((in[0] == '*' && in[1] == '*') || (in[0] == '_' && in[1] == '_')) { in += 2; continue; }
        if (in[0] == '`') { in++; continue; }
        if (line_start && in[0] == '#') {
            while (*in == '#') in++;
            if (*in == ' ') in++;
            continue;
        }
        uint32_t cp = utf8_next(&in);
        if (cp == '\r') continue;
        if (cp == '\n') {
            if (++newlines <= 2 && o > 0) out[o++] = '\n';
            line_start = true;
            continue;
        }
        if (cp == '\t') cp = ' ';
        const char *rep = translit(cp);
        if (rep) {
            while (*rep && o + 1 < out_size) out[o++] = *rep++;
        } else if ((cp >= 0x20 && cp <= 0x7E) || (cp >= 0xA1 && cp <= 0xFF)) {
            out[o++] = (char)cp;
        } else {
            continue;                           /* emoji, CJK, control chars: drop */
        }
        newlines = 0;
        line_start = false;
    }
    while (o > 0 && (out[o - 1] == '\n' || out[o - 1] == ' ')) o--;
    out[o] = '\0';
    return o;
}

int gfx_wrap_line(const char *s, int cols, const char **next)
{
    int last_space = -1;
    int i = 0;
    for (; s[i] && s[i] != '\n'; i++) {
        if (i == cols) {
            int cut = (last_space > 0) ? last_space : cols;
            const char *n = s + cut;
            while (*n == ' ') n++;
            *next = n;
            return cut;
        }
        if (s[i] == ' ') last_space = i;
    }
    *next = s[i] == '\n' ? s + i + 1 : s + i;
    return i;
}
