#include "display_hw.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "nvs.h"

static const char *TAG = "disp_hw";

#define STRIP_H        12                       /* rows per DMA transfer */
#define STRIP_PIXELS   (DISP_W * STRIP_H)
#define LCD_SPI_HZ     (40 * 1000 * 1000)
#define TOUCH_SPI_HZ   (2 * 1000 * 1000)
#define TOUCH_Z_MIN    380                      /* pressure threshold */
#define CAL_NVS_NS     "disp_cal"
#define CAL_NVS_KEY    "cal1"

static esp_lcd_panel_handle_t s_panel;
static spi_device_handle_t s_touch;
static uint16_t *s_dma[2];
static SemaphoreHandle_t s_strip_done;
static bool s_ready;
static int s_miso = -1;
static bool s_has_saved_cal;

/* Starting calibration for 320x240 landscape, from community firmware for this
 * board. Units differ, so the UI offers a 3-point calibration saved to NVS. */
static touch_cal_t s_cal = {
    .x_min = 260, .x_max = 3820,
    .y_min = 240, .y_max = 3850,
    .swap_xy = true,
};

static bool IRAM_ATTR on_strip_done(esp_lcd_panel_io_handle_t io,
                                    esp_lcd_panel_io_event_data_t *ev, void *ctx)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_strip_done, &woken);
    return woken == pdTRUE;
}

static uint16_t xpt_cmd(uint8_t cmd)
{
    uint8_t tx[3] = { cmd, 0, 0 };
    uint8_t rx[3] = { 0 };
    spi_transaction_t t = { .length = 24, .tx_buffer = tx, .rx_buffer = rx };
    if (spi_device_polling_transmit(s_touch, &t) != ESP_OK) return 0;
    return (uint16_t)((((rx[1] << 8) | rx[2]) >> 3) & 0x0FFF);
}

/* The XPT2046's internal temperature diode reads a stable mid-scale value
 * whatever the touch state. A MISO line that is not wired to the chip reads
 * 4095 (pull-up) or noise, so this tells the two candidate pins apart. */
static bool touch_link_ok(void)
{
    uint16_t lo = 0xFFFF, hi = 0;
    for (int i = 0; i < 8; i++) {
        uint16_t v = xpt_cmd(0x87);            /* TEMP0, single-ended, ref + ADC on */
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    xpt_cmd(0x80);                             /* power down, pen IRQ enabled */
    ESP_LOGI(TAG, "touch probe MISO=%d: temp0 %u..%u", s_miso, lo, hi);
    return lo > 200 && hi < 3000 && (hi - lo) < 200;
}

static esp_err_t bus_up(int miso)
{
    spi_bus_config_t bus = {
        .sclk_io_num = DISP_PIN_SCK,
        .mosi_io_num = DISP_PIN_MOSI,
        .miso_io_num = miso,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = STRIP_PIXELS * sizeof(uint16_t),
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) return err;
    gpio_set_pull_mode(miso, GPIO_PULLUP_ONLY);
    s_miso = miso;

    spi_device_interface_config_t dev = {
        .clock_speed_hz = TOUCH_SPI_HZ,
        .mode = 0,
        .spics_io_num = DISP_PIN_TOUCH_CS,
        .queue_size = 2,
    };
    return spi_bus_add_device(SPI2_HOST, &dev, &s_touch);
}

static void bus_down(void)
{
    if (s_touch) {
        spi_bus_remove_device(s_touch);
        s_touch = NULL;
    }
    spi_bus_free(SPI2_HOST);
}

static void load_cal(void)
{
    nvs_handle_t h;
    if (nvs_open(CAL_NVS_NS, NVS_READONLY, &h) != ESP_OK) return;
    touch_cal_t c;
    size_t sz = sizeof(c);
    if (nvs_get_blob(h, CAL_NVS_KEY, &c, &sz) == ESP_OK && sz == sizeof(c)) {
        s_cal = c;
        s_has_saved_cal = true;
    }
    nvs_close(h);
}

static void backlight_init(void)
{
    ledc_timer_config_t tc = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ledc_timer_config(&tc);
    ledc_channel_config_t cc = {
        .gpio_num = DISP_PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
    };
    ledc_channel_config(&cc);
}

void display_hw_backlight(uint8_t percent)
{
    if (percent > 100) percent = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)percent * 255 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

esp_err_t display_hw_init(void)
{
    backlight_init();

    /* Keep every chip on the shared bus deselected while it comes up. */
    gpio_config_t cs = {
        .pin_bit_mask = (1ULL << DISP_PIN_TOUCH_CS) | (1ULL << DISP_PIN_SD_CS) |
                        (1ULL << DISP_PIN_LCD_CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&cs);
    gpio_set_level(DISP_PIN_TOUCH_CS, 1);
    gpio_set_level(DISP_PIN_SD_CS, 1);
    gpio_set_level(DISP_PIN_LCD_CS, 1);

    /* Find which pin carries the touch controller's data line. */
    const int candidates[] = { DISP_PIN_MISO_A, DISP_PIN_MISO_B };
    bool found = false;
    for (size_t i = 0; i < 2 && !found; i++) {
        if (bus_up(candidates[i]) != ESP_OK) {
            bus_down();
            continue;
        }
        if (touch_link_ok()) {
            found = true;
        } else {
            bus_down();
        }
    }
    if (!found) {
        ESP_LOGW(TAG, "touch controller not detected on GPIO%d or GPIO%d; using GPIO%d",
                 DISP_PIN_MISO_A, DISP_PIN_MISO_B, DISP_PIN_MISO_A);
        if (bus_up(DISP_PIN_MISO_A) != ESP_OK) return ESP_FAIL;
    }

    s_dma[0] = heap_caps_malloc(STRIP_PIXELS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_dma[1] = heap_caps_malloc(STRIP_PIXELS * sizeof(uint16_t), MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_strip_done = xSemaphoreCreateCounting(2, 0);
    if (!s_dma[0] || !s_dma[1] || !s_strip_done) {
        ESP_LOGE(TAG, "no memory for display DMA buffers");
        return ESP_ERR_NO_MEM;
    }

    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = {
        .dc_gpio_num = DISP_PIN_LCD_DC,
        .cs_gpio_num = DISP_PIN_LCD_CS,
        .pclk_hz = LCD_SPI_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_strip_done,
    };
    esp_err_t err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io);
    if (err != ESP_OK) return err;

    esp_lcd_panel_dev_config_t pcfg = {
        .reset_gpio_num = -1,                  /* tied to the chip reset */
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    err = esp_lcd_new_panel_st7789(io, &pcfg, &s_panel);
    if (err != ESP_OK) return err;
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_swap_xy(s_panel, true);      /* landscape */
    esp_lcd_panel_mirror(s_panel, true, false);
    esp_lcd_panel_invert_color(s_panel, true); /* IPS panel */
    esp_lcd_panel_disp_on_off(s_panel, true);

    load_cal();
    s_ready = true;
    ESP_LOGI(TAG, "ST7789 320x240 + XPT2046 ready (touch MISO=GPIO%d, %s calibration)",
             s_miso, s_has_saved_cal ? "saved" : "default");
    return ESP_OK;
}

bool display_hw_ready(void) { return s_ready; }
int display_hw_touch_miso_pin(void) { return s_miso; }

void display_hw_flush(const uint16_t *fb)
{
    if (!s_ready || !fb) return;
    int inflight = 0, n = 0;
    for (int y = 0; y < DISP_H; y += STRIP_H, n++) {
        int h = (y + STRIP_H <= DISP_H) ? STRIP_H : DISP_H - y;
        if (inflight == 2) {                   /* reuse the oldest buffer once it is sent */
            xSemaphoreTake(s_strip_done, portMAX_DELAY);
            inflight--;
        }
        uint16_t *buf = s_dma[n & 1];
        memcpy(buf, fb + y * DISP_W, (size_t)DISP_W * h * sizeof(uint16_t));
        esp_lcd_panel_draw_bitmap(s_panel, 0, y, DISP_W, y + h, buf);
        inflight++;
    }
    while (inflight-- > 0) {
        xSemaphoreTake(s_strip_done, portMAX_DELAY);
    }
}

bool display_hw_touch_raw(uint16_t *rx, uint16_t *ry)
{
    if (!s_ready) return false;
    uint16_t z1 = xpt_cmd(0xB1);
    uint16_t z2 = xpt_cmd(0xC1);
    int32_t z = (int32_t)z1 + 4095 - (int32_t)z2;
    if (z < TOUCH_Z_MIN) {
        xpt_cmd(0xD0);
        return false;
    }
    uint32_t sx = 0, sy = 0;
    for (int i = 0; i < 4; i++) {
        sx += xpt_cmd(0xD1);
        sy += xpt_cmd(0x91);
    }
    xpt_cmd(0xD0);
    uint16_t x = (uint16_t)(sx / 4), y = (uint16_t)(sy / 4);
    if (x < 50 || x > 4050 || y < 50 || y > 4050) return false;
    *rx = x;
    *ry = y;
    return true;
}

static int16_t map_axis(int32_t a, int32_t lo, int32_t hi, int max)
{
    int32_t d = hi - lo;
    if (d == 0) d = 1;
    int32_t v = (a - lo) * (max - 1) / d;
    if (v < 0) v = 0;
    if (v >= max) v = max - 1;
    return (int16_t)v;
}

bool display_hw_touch(int16_t *x, int16_t *y)
{
    uint16_t rx, ry;
    if (!display_hw_touch_raw(&rx, &ry)) return false;
    int32_t ax = s_cal.swap_xy ? ry : rx;
    int32_t ay = s_cal.swap_xy ? rx : ry;
    *x = map_axis(ax, s_cal.x_min, s_cal.x_max, DISP_W);
    *y = map_axis(ay, s_cal.y_min, s_cal.y_max, DISP_H);
    return true;
}

void display_hw_get_cal(touch_cal_t *cal) { *cal = s_cal; }
bool display_hw_has_saved_cal(void) { return s_has_saved_cal; }

void display_hw_set_cal(const touch_cal_t *cal, bool save)
{
    s_cal = *cal;
    if (!save) return;
    nvs_handle_t h;
    if (nvs_open(CAL_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, CAL_NVS_KEY, &s_cal, sizeof(s_cal));
        nvs_commit(h);
        nvs_close(h);
        s_has_saved_cal = true;
    }
    ESP_LOGI(TAG, "touch calibration: swap=%d X[%ld..%ld] Y[%ld..%ld]%s",
             s_cal.swap_xy, (long)s_cal.x_min, (long)s_cal.x_max,
             (long)s_cal.y_min, (long)s_cal.y_max, save ? " (saved)" : "");
}
