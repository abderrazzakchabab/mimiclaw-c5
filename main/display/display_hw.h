#pragma once

/* NM-CYD-C5 board: 2.8" ST7789 320x240 TFT + XPT2046 resistive touch on one
 * shared SPI2 bus. Pin map taken from the RockBase NM-CYD-C5 board repo and
 * cross-checked against community firmware for the same board. */

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define DISP_W 320
#define DISP_H 240

#define DISP_PIN_SCK      6
#define DISP_PIN_MOSI     7
#define DISP_PIN_MISO_A   2   /* vendor pinout */
#define DISP_PIN_MISO_B   9   /* found by GPIO scan on some units; probed at boot */
#define DISP_PIN_LCD_CS   23
#define DISP_PIN_LCD_DC   24
#define DISP_PIN_LCD_BL   25  /* active high, PWM dimmed */
#define DISP_PIN_TOUCH_CS 1
#define DISP_PIN_SD_CS    10  /* not used here, held high so the card stays off the bus */

/* Raw XPT2046 reading -> screen pixel: x = (a - x_min) * (W-1) / (x_max - x_min),
 * where a is raw y when swap_xy is set. x_min > x_max is a valid (mirrored) axis. */
typedef struct {
    int32_t x_min, x_max, y_min, y_max;
    bool swap_xy;
} touch_cal_t;

esp_err_t display_hw_init(void);
bool display_hw_ready(void);

/* Send a full 320x240 frame. Pixels are RGB565 already in panel (big-endian) byte order. */
void display_hw_flush(const uint16_t *fb);
void display_hw_backlight(uint8_t percent);

/* Raw 12-bit touch reading; false when not pressed. */
bool display_hw_touch_raw(uint16_t *rx, uint16_t *ry);
/* Calibrated screen coordinates; false when not pressed. */
bool display_hw_touch(int16_t *x, int16_t *y);

void display_hw_get_cal(touch_cal_t *cal);
void display_hw_set_cal(const touch_cal_t *cal, bool save);
bool display_hw_has_saved_cal(void);
int  display_hw_touch_miso_pin(void);
