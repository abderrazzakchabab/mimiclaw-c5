#include "display_ui_priv.h"
#include "display_gfx.h"
#include "display_hw.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_console.h"
#include "esp_sntp.h"
#include "nvs.h"
#include "mimi_config.h"
#include "bus/message_bus.h"
#include "llm/llm_proxy.h"
#include "weather.h"
#include "mbedtls/base64.h"

static const char *TAG = "disp_ui";

#define POLL_MS          20
#define REFRESH_MS       1000          /* status bar clock, busy animation */
#define IDLE_NVS_NS      "disp_cfg"
#define IDLE_NVS_KEY     "idle_min"     /* backlight-off timeout in minutes, 0 = always on */
#define BUSY_TIMEOUT_US  (3LL * 60 * 1000000)
#define TAP_SLOP_PX      10
#define PROMPTS_FILE     MIMI_SPIFFS_BASE "/screen_prompts.txt"

ui_state_t g_ui;
static SemaphoreHandle_t s_lock;
static volatile bool s_dirty = true;
static volatile bool s_wake;           /* a new reply turns the screen back on */
static volatile bool s_req_cal;
static volatile int64_t s_raw_log_until_us;
static bool s_started;
static volatile uint16_t s_idle_min;   /* 0 = screen always on (default) */

void ui_lock(void) { xSemaphoreTake(s_lock, portMAX_DELAY); }
void ui_unlock(void) { xSemaphoreGive(s_lock); }

const ui_entry_t *ui_entry(int i)
{
    int idx = (g_ui.entry_head - g_ui.entry_count + i + UI_MAX_ENTRIES) % UI_MAX_ENTRIES;
    return &g_ui.entries[idx];
}

static void add_entry(entry_kind_t kind, const char *prefix, const char *utf8)
{
    char *buf = heap_caps_malloc(UI_ENTRY_MAX + 1, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    size_t plen = strlen(prefix);
    memcpy(buf, prefix, plen);
    size_t n = gfx_to_latin1(utf8, buf + plen, UI_ENTRY_MAX + 1 - plen);
    if (n == 0) {
        free(buf);
        return;
    }
    if (plen + n >= UI_ENTRY_MAX - 4) strcpy(buf + UI_ENTRY_MAX - 4, "...");

    ui_lock();
    ui_entry_t *slot = &g_ui.entries[g_ui.entry_head];
    if (g_ui.entry_count == UI_MAX_ENTRIES) free(slot->text);
    else g_ui.entry_count++;
    slot->kind = kind;
    slot->text = buf;
    g_ui.entry_head = (g_ui.entry_head + 1) % UI_MAX_ENTRIES;
    g_ui.scroll = 0;
    ui_unlock();
}

static const char *channel_tag(const char *ch)
{
    if (strcmp(ch, MIMI_CHAN_TELEGRAM) == 0) return "> [tg] ";
    if (strcmp(ch, MIMI_CHAN_FEISHU) == 0) return "> [feishu] ";
    if (strcmp(ch, MIMI_CHAN_WEBSOCKET) == 0) return "> [web] ";
    if (strcmp(ch, MIMI_CHAN_CLI) == 0) return "> [usb] ";
    return "> ";
}

void display_ui_on_message(const char *channel, const char *text, bool inbound)
{
    if (!s_started || !channel || !text) return;
    /* Heartbeat/cron prompts and benchmark traffic are background noise. */
    if (strcmp(channel, MIMI_CHAN_SYSTEM) == 0 || strcmp(channel, MIMI_CHAN_EPISODE) == 0) return;

    if (inbound) {
        add_entry(ENTRY_USER, channel_tag(channel), text);
        g_ui.busy = true;
        g_ui.busy_since_us = esp_timer_get_time();
    } else if (strstr(text, "mimi is working")) {
        g_ui.busy = true;                       /* progress ping, not a reply */
    } else {
        add_entry(ENTRY_MIMI, "", text);
        g_ui.busy = false;
        s_wake = true;
    }
    s_dirty = true;
}

void display_ui_set_mode(disp_mode_t mode)
{
    g_ui.mode = mode;
    s_dirty = true;
    if (mode == DISP_MODE_READY && !esp_sntp_enabled()) {
        esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_init();
    }
    if (mode == DISP_MODE_READY) weather_start();
}

static void load_prompts(void)
{
    static const char *const defaults[UI_MAX_PROMPTS] = {
        "What can you do?",
        "What time is it?",
        "What do you remember about me?",
        "Tell me a fun fact",
    };
    g_ui.prompt_count = 0;
    FILE *f = fopen(PROMPTS_FILE, "r");
    if (f) {
        char line[256];
        while (g_ui.prompt_count < UI_MAX_PROMPTS && fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = '\0';
            if (!line[0]) continue;
            gfx_to_latin1(line, g_ui.prompts[g_ui.prompt_count++], UI_PROMPT_MAX);
        }
        fclose(f);
    }
    if (g_ui.prompt_count == 0) {
        for (int i = 0; i < UI_MAX_PROMPTS; i++) {
            strncpy(g_ui.prompts[i], defaults[i], UI_PROMPT_MAX - 1);
        }
        g_ui.prompt_count = UI_MAX_PROMPTS;
    }
}

/* Prompts are stored as Latin-1 for drawing; the agent expects UTF-8. */
static char *latin1_to_utf8(const char *s)
{
    char *out = malloc(strlen(s) * 2 + 1), *o = out;
    if (!out) return NULL;
    for (; *s; s++) {
        uint8_t c = (uint8_t)*s;
        if (c < 0x80) {
            *o++ = (char)c;
        } else {
            *o++ = (char)(0xC0 | (c >> 6));
            *o++ = (char)(0x80 | (c & 0x3F));
        }
    }
    *o = '\0';
    return out;
}

static void send_prompt(int i)
{
    mimi_msg_t msg = { 0 };
    strncpy(msg.channel, MIMI_CHAN_DISPLAY, sizeof(msg.channel) - 1);
    strncpy(msg.chat_id, "screen", sizeof(msg.chat_id) - 1);
    msg.content = latin1_to_utf8(g_ui.prompts[i]);
    if (!msg.content) return;
    if (message_bus_push_inbound(&msg) != ESP_OK) free(msg.content);
    g_ui.tab = TAB_CHAT;
}

static bool in_rect(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void handle_tap(int x, int y)
{
    if (g_ui.mode != DISP_MODE_READY) return;
    if (y >= UI_TAB_Y) {
        g_ui.tab = (ui_tab_t)(x * TAB_COUNT / DISP_W);
        g_ui.scroll = 0;
        return;
    }
    if (g_ui.tab == TAB_HOME && x < HOME_SPLIT_X && y >= HOME_WX_Y - 6) {
        weather_refresh();
        return;
    }
    if (g_ui.tab == TAB_ASK && llm_has_api_key()) {
        for (int i = 0; i < g_ui.prompt_count; i++) {
            if (in_rect(x, y, ask_btn_x(i), ask_btn_y(i), ASK_BTN_W, ASK_BTN_H)) {
                send_prompt(i);
                return;
            }
        }
    } else if (g_ui.tab == TAB_STATUS && y >= STATUS_BTN_Y && y < STATUS_BTN_Y + STATUS_BTN_H) {
        if (x < DISP_W / 2) {
            g_ui.brightness = g_ui.brightness >= 100 ? 30 : g_ui.brightness >= 60 ? 100 : 60;
            display_hw_backlight(g_ui.brightness);
        } else {
            s_req_cal = true;
        }
    }
}

/* ── Touch calibration: tap three crosses ─────────────────────────── */

static bool wait_release(int timeout_ms)
{
    uint16_t rx, ry;
    int quiet = 0;
    for (int t = 0; t < timeout_ms; t += POLL_MS) {
        quiet = display_hw_touch_raw(&rx, &ry) ? 0 : quiet + POLL_MS;
        if (quiet >= 200) return true;
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    return false;
}

/* Averages raw samples over one press. */
static bool sample_press(int32_t *ox, int32_t *oy, int timeout_ms)
{
    uint16_t rx, ry;
    int32_t sx = 0, sy = 0, n = 0;
    for (int t = 0; t < timeout_ms; t += POLL_MS) {
        if (display_hw_touch_raw(&rx, &ry)) {
            if (n < 64) { sx += rx; sy += ry; n++; }
        } else if (n >= 5) {
            *ox = sx / n;
            *oy = sy / n;
            return true;
        } else {
            n = sx = sy = 0;                    /* too short: a glitch, start over */
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    return false;
}

static void run_calibration(void)
{
    static const int px[3] = { 30, 290, 30 }, py[3] = { 30, 30, 210 };
    int32_t rx[3], ry[3];
    char msg[40];
    for (int i = 0; i < 3; i++) {
        snprintf(msg, sizeof(msg), "Tap the cross (%d of 3)", i + 1);
        pages_render_calibration(i, msg);
        if (!wait_release(10000) || !sample_press(&rx[i], &ry[i], 30000)) {
            pages_render_calibration(-1, "Timed out, nothing changed");
            vTaskDelay(pdMS_TO_TICKS(1500));
            return;
        }
    }
    /* Points 0->1 move along screen x, points 0->2 along screen y. */
    bool swap = abs(ry[1] - ry[0]) > abs(rx[1] - rx[0]);
    int32_t ax[3], ay[3];
    for (int i = 0; i < 3; i++) {
        ax[i] = swap ? ry[i] : rx[i];
        ay[i] = swap ? rx[i] : ry[i];
    }
    float kx = (float)(ax[1] - ax[0]) / (px[1] - px[0]);
    float ky = (float)(ay[2] - ay[0]) / (py[2] - py[0]);
    if (kx > -3 && kx < 3) kx = 0;
    if (ky > -3 && ky < 3) ky = 0;
    if (kx == 0 || ky == 0) {
        pages_render_calibration(-1, "Taps too close, nothing changed");
        vTaskDelay(pdMS_TO_TICKS(2000));
        return;
    }
    touch_cal_t cal = {
        .swap_xy = swap,
        .x_min = (int32_t)(ax[0] - px[0] * kx),
        .x_max = (int32_t)(ax[0] + (DISP_W - 1 - px[0]) * kx),
        .y_min = (int32_t)(ay[0] - py[0] * ky),
        .y_max = (int32_t)(ay[0] + (DISP_H - 1 - py[0]) * ky),
    };
    display_hw_set_cal(&cal, true);
    pages_render_calibration(-1, "Saved");
    wait_release(3000);
    vTaskDelay(pdMS_TO_TICKS(800));
}

/* ── UI task ──────────────────────────────────────────────────────── */

static void ui_task(void *arg)
{
    bool was_pressed = false, dragged = false, swallow = false, lit = true;
    int press_x = 0, press_y = 0, press_polls = 0, scroll_at_press = 0;
    int64_t last_touch = esp_timer_get_time(), last_draw = 0;

    for (;;) {
        int64_t now = esp_timer_get_time();

        if (s_req_cal) {
            s_req_cal = false;
            display_hw_backlight(g_ui.brightness);
            lit = true;
            run_calibration();
            last_touch = esp_timer_get_time();
            was_pressed = false;
            s_dirty = true;
        }

        int16_t tx, ty;
        bool pressed = display_hw_touch(&tx, &ty);
        if (now < s_raw_log_until_us) {
            uint16_t rx, ry;
            if (display_hw_touch_raw(&rx, &ry)) {
                printf("touch raw=%u,%u screen=%d,%d\n", rx, ry, pressed ? tx : -1, pressed ? ty : -1);
            }
        }

        if (pressed) {
            last_touch = now;
            if (!was_pressed) {
                press_x = tx;
                press_y = ty;
                press_polls = 0;
                dragged = false;
                scroll_at_press = g_ui.scroll;
                if (!lit) {                      /* first touch only wakes the screen */
                    swallow = true;
                    lit = true;
                    display_hw_backlight(g_ui.brightness);
                    s_dirty = true;
                }
            }
            press_polls++;
            if (!swallow && g_ui.mode == DISP_MODE_READY && g_ui.tab == TAB_CHAT &&
                press_y >= UI_CONTENT_Y && press_y < UI_TAB_Y) {
                int dy = ty - press_y;
                if (abs(dy) > TAP_SLOP_PX) dragged = true;
                if (dragged) {                   /* drag down reveals older lines */
                    int s = scroll_at_press + dy / 16;
                    if (s != g_ui.scroll) {
                        g_ui.scroll = s;
                        s_dirty = true;
                    }
                }
            }
        } else if (was_pressed) {
            if (!swallow && !dragged && press_polls >= 2) {
                handle_tap(press_x, press_y);
                s_dirty = true;
            }
            swallow = false;
        }
        was_pressed = pressed;

        if (s_wake && !lit) {
            lit = true;
            display_hw_backlight(g_ui.brightness);
            last_touch = now;
        }
        s_wake = false;
        if (lit && s_idle_min && g_ui.mode == DISP_MODE_READY &&
            now - last_touch > (int64_t)s_idle_min * 60 * 1000000LL) {
            lit = false;
            display_hw_backlight(0);
        }
        if (g_ui.busy && now - g_ui.busy_since_us > BUSY_TIMEOUT_US) g_ui.busy = false;

        if (lit && (s_dirty || now - last_draw > REFRESH_MS * 1000LL || (g_ui.busy && now - last_draw > 400000))) {
            s_dirty = false;
            pages_render();
            last_draw = esp_timer_get_time();
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
}

esp_err_t display_ui_start(void)
{
    if (s_started) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock || !gfx_init()) return ESP_ERR_NO_MEM;

    setenv("TZ", MIMI_TIMEZONE, 1);
    tzset();

    esp_err_t err = display_hw_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "display init failed: %s", esp_err_to_name(err));
        return err;
    }
    g_ui.brightness = 100;
    nvs_handle_t h;
    if (nvs_open(IDLE_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint16_t v = 0;
        if (nvs_get_u16(h, IDLE_NVS_KEY, &v) == ESP_OK) s_idle_min = v;
        nvs_close(h);
    }
    load_prompts();
    pages_render();
    display_hw_backlight(g_ui.brightness);

    if (xTaskCreate(ui_task, "display_ui", 6 * 1024, NULL, 4, NULL) != pdPASS) {
        return ESP_FAIL;
    }
    s_started = true;
    return ESP_OK;
}

/* ── Serial console commands ──────────────────────────────────────── */

static int cmd_touch_cal(int argc, char **argv)
{
    s_req_cal = true;
    printf("Calibration started on the screen: tap the 3 crosses.\n");
    return 0;
}

static int cmd_touch_raw(int argc, char **argv)
{
    s_raw_log_until_us = esp_timer_get_time() + 10LL * 1000000;
    touch_cal_t c;
    display_hw_get_cal(&c);
    printf("Touch MISO=GPIO%d, cal %s: swap=%d X[%ld..%ld] Y[%ld..%ld]\n"
           "Logging raw touch for 10 s, touch the screen...\n",
           display_hw_touch_miso_pin(), display_hw_has_saved_cal() ? "saved" : "default",
           c.swap_xy, (long)c.x_min, (long)c.x_max, (long)c.y_min, (long)c.y_max);
    return 0;
}

static int cmd_screen(int argc, char **argv)
{
    if (argc < 2) {
        printf("Usage: screen <0-100>|on|off   (brightness now %u%%)\n", g_ui.brightness);
        return 0;
    }
    int v = strcmp(argv[1], "on") == 0 ? 100 : strcmp(argv[1], "off") == 0 ? 0 : atoi(argv[1]);
    if (v < 0 || v > 100) {
        printf("Brightness must be 0-100\n");
        return 1;
    }
    if (v > 0) g_ui.brightness = (uint8_t)v;
    display_hw_backlight((uint8_t)v);
    s_dirty = true;
    printf("Screen brightness %d%%\n", v);
    return 0;
}

static int cmd_screen_timeout(int argc, char **argv)
{
    if (argc < 2) {
        if (s_idle_min) printf("Screen turns off after %u min idle\n", s_idle_min);
        else printf("Screen is always on\n");
        printf("Usage: screen_timeout <minutes>|never\n");
        return 0;
    }
    int v = strcmp(argv[1], "never") == 0 || strcmp(argv[1], "off") == 0 ? 0 : atoi(argv[1]);
    if (v < 0 || v > 1440) {
        printf("Minutes must be 0-1440 (0 or never = always on)\n");
        return 1;
    }
    s_idle_min = (uint16_t)v;
    nvs_handle_t h;
    if (nvs_open(IDLE_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, IDLE_NVS_KEY, s_idle_min);
        nvs_commit(h);
        nvs_close(h);
    }
    s_wake = true;                                   /* turn it back on now */
    if (v) printf("Screen turns off after %d min idle (saved)\n", v);
    else printf("Screen is always on (saved)\n");
    return 0;
}

/* screenshot [home|chat|ask|status]: dump the framebuffer as base64 RGB565
 * (panel byte order) between SHOT_BEGIN / SHOT_END lines, for docs and
 * remote checks of the layout. */
static int cmd_screenshot(int argc, char **argv)
{
    static const char *const names[TAB_COUNT] = { "home", "chat", "ask", "status" };
    if (argc >= 2) {
        for (int i = 0; i < TAB_COUNT; i++) {
            if (strcmp(argv[1], names[i]) == 0) g_ui.tab = (ui_tab_t)i;
        }
    }
    s_dirty = true;
    vTaskDelay(pdMS_TO_TICKS(300));                  /* let the UI task redraw */
    const uint8_t *fb = (const uint8_t *)gfx_fb();
    const size_t total = (size_t)DISP_W * DISP_H * 2;
    char line[80];
    printf("SHOT_BEGIN %d %d\n", DISP_W, DISP_H);
    for (size_t off = 0; off < total; off += 57) {
        size_t n = total - off < 57 ? total - off : 57, olen = 0;
        mbedtls_base64_encode((unsigned char *)line, sizeof(line), &olen, fb + off, n);
        line[olen] = '\0';
        printf("%s\n", line);
    }
    printf("SHOT_END\n");
    return 0;
}

void display_ui_register_cli(void)
{
    weather_register_cli();
    const esp_console_cmd_t cmds[] = {
        { .command = "touch_cal", .help = "Calibrate the touch screen (tap 3 crosses on screen)", .func = &cmd_touch_cal },
        { .command = "touch_raw", .help = "Log raw touch readings for 10 s", .func = &cmd_touch_raw },
        { .command = "screenshot", .help = "Dump the screen as base64: screenshot [home|chat|ask|status]", .func = &cmd_screenshot },
        { .command = "screen_timeout", .help = "Backlight idle timeout: screen_timeout <minutes>|never (default never)", .func = &cmd_screen_timeout },
        { .command = "screen", .help = "Screen brightness: screen <0-100>|on|off", .func = &cmd_screen },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        esp_console_cmd_register(&cmds[i]);
    }
}
