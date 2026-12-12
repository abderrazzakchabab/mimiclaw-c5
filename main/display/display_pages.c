#include "display_ui_priv.h"
#include "display_gfx.h"
#include "display_hw.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "mimi_config.h"
#include "wifi/wifi_manager.h"
#include "llm/llm_proxy.h"
#include "channels/telegram/telegram_bot.h"

static const char *const TAB_NAMES[TAB_COUNT] = { "Chat", "Ask", "Status" };

static void ap_name(char *out, size_t n)
{
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(out, n, "%s%02X%02X", MIMI_ONBOARD_AP_PREFIX, mac[4], mac[5]);
}

static void draw_wifi_icon(int x, int y, int rssi, bool up)
{
    int bars = !up ? 0 : rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -78 ? 2 : 1;
    for (int i = 0; i < 4; i++) {
        int h = 4 + i * 3;
        gfx_rect(x + i * 5, y + 14 - h, 3, h, i < bars ? COL_TXT : COL_BTN_HI);
    }
}

static void render_bar(void)
{
    gfx_rect(0, 0, DISP_W, UI_BAR_H, COL_BAR);
    gfx_text(6, 2, "MimiClaw", -1, COL_ACC, 1);

    int x = DISP_W - 6;
    time_t now = time(NULL);
    if (now > 1700000000) {
        struct tm tm;
        char clock[8];
        localtime_r(&now, &tm);
        strftime(clock, sizeof(clock), "%H:%M", &tm);
        x -= 5 * GFX_FONT_W;
        gfx_text(x, 2, clock, -1, COL_TXT, 1);
        x -= 8;
    }
    wifi_ap_record_t ap;
    bool up = wifi_manager_is_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    draw_wifi_icon(x - 18, 3, up ? ap.rssi : -100, up);

    if (g_ui.busy) {
        static const char *const dots[] = { "thinking   ", "thinking.  ", "thinking.. ", "thinking..." };
        int phase = (int)((esp_timer_get_time() / 400000) % 4);
        gfx_text(96, 2, dots[phase], -1, COL_WARN, 1);
    }
}

static void render_tabs(void)
{
    int w = DISP_W / TAB_COUNT;
    for (int i = 0; i < TAB_COUNT; i++) {
        int x = i * w, tw = (i == TAB_COUNT - 1) ? DISP_W - x : w;
        bool on = (g_ui.tab == (ui_tab_t)i);
        gfx_rect(x, UI_TAB_Y, tw, UI_TAB_H, on ? COL_BTN_HI : COL_BTN);
        if (on) gfx_rect(x, UI_TAB_Y, tw, 2, COL_ACC);
        if (i) gfx_rect(x, UI_TAB_Y, 1, UI_TAB_H, COL_BG);
        gfx_text_center(x + tw / 2, UI_TAB_Y + 9, TAB_NAMES[i], on ? COL_TXT : COL_DIM, 1);
    }
}

/* Chat: entries word-wrapped, newest at the bottom, a blank line between. */
typedef struct { const char *p; uint8_t len; uint8_t kind; } chat_line_t;
#define CHAT_MAX_LINES 400
static chat_line_t *s_lines;

static void render_chat(void)
{
    if (!s_lines) s_lines = heap_caps_malloc(sizeof(chat_line_t) * CHAT_MAX_LINES, MALLOC_CAP_SPIRAM);
    if (!s_lines) return;

    ui_lock();
    int n = 0;
    for (int e = 0; e < g_ui.entry_count; e++) {
        const ui_entry_t *en = ui_entry(e);
        const char *s = en->text;
        if (n && n < CHAT_MAX_LINES) s_lines[n++] = (chat_line_t){ s, 0, 255 };
        while (*s) {
            const char *next;
            int len = gfx_wrap_line(s, UI_CHAT_COLS, &next);
            if (n == CHAT_MAX_LINES) {           /* keep the newest lines */
                memmove(s_lines, s_lines + 1, sizeof(chat_line_t) * (CHAT_MAX_LINES - 1));
                n--;
            }
            s_lines[n++] = (chat_line_t){ s, (uint8_t)len, (uint8_t)en->kind };
            s = next;
        }
    }
    g_ui.chat_total_lines = n;
    int max_scroll = n > UI_CHAT_ROWS ? n - UI_CHAT_ROWS : 0;
    if (g_ui.scroll > max_scroll) g_ui.scroll = max_scroll;
    if (g_ui.scroll < 0) g_ui.scroll = 0;

    if (n == 0) {
        gfx_text_center(DISP_W / 2, 80, "No messages yet.", COL_DIM, 1);
        gfx_text_center(DISP_W / 2, 104, "Message Mimi on Telegram,", COL_DIM, 1);
        gfx_text_center(DISP_W / 2, 120, "or tap Ask below.", COL_DIM, 1);
    } else {
        int first = n - UI_CHAT_ROWS - g_ui.scroll;
        if (first < 0) first = 0;
        int y = UI_CONTENT_Y + 1;
        for (int i = first; i < n && i < first + UI_CHAT_ROWS; i++, y += 16) {
            if (s_lines[i].kind == 255) continue;
            uint16_t col = s_lines[i].kind == ENTRY_USER ? COL_ACC : COL_TXT;
            gfx_text(6, y, s_lines[i].p, s_lines[i].len, col, 1);
        }
        if (n > UI_CHAT_ROWS) {                  /* scrollbar */
            int track = UI_CONTENT_H - 4;
            int thumb = track * UI_CHAT_ROWS / n;
            if (thumb < 10) thumb = 10;
            int pos = (track - thumb) * (n - UI_CHAT_ROWS - g_ui.scroll) / (n - UI_CHAT_ROWS);
            gfx_rect(DISP_W - 5, UI_CONTENT_Y + 2, 3, track, COL_BTN);
            gfx_rect(DISP_W - 5, UI_CONTENT_Y + 2 + pos, 3, thumb, COL_DIM);
        }
    }
    ui_unlock();
}

static void button(int x, int y, int w, int h, const char *label, uint16_t fg)
{
    gfx_rect(x, y, w, h, COL_BTN);
    gfx_frame(x, y, w, h, COL_BTN_HI);
    /* up to 4 wrapped lines, centred */
    const char *lines[4];
    int lens[4], count = 0, cols = (w - 12) / GFX_FONT_W;
    const char *s = label;
    while (*s && count < 4) {
        const char *next;
        lens[count] = gfx_wrap_line(s, cols, &next);
        lines[count++] = s;
        s = next;
    }
    int ty = y + (h - count * 16) / 2;
    for (int i = 0; i < count; i++, ty += 16) {
        gfx_text(x + (w - lens[i] * GFX_FONT_W) / 2, ty, lines[i], lens[i], fg, 1);
    }
}

static void render_ask(void)
{
    if (!llm_has_api_key()) {
        gfx_text_center(DISP_W / 2, 50, "No AI key set yet.", COL_WARN, 1);
        gfx_text_center(DISP_W / 2, 82, "On the USB console run:", COL_DIM, 1);
        gfx_text_center(DISP_W / 2, 102, "set_api_key <KEY>", COL_TXT, 1);
        gfx_text_center(DISP_W / 2, 134, "Then ask Mimi from here.", COL_DIM, 1);
        return;
    }
    for (int i = 0; i < g_ui.prompt_count; i++) {
        button(ask_btn_x(i), ask_btn_y(i), ASK_BTN_W, ASK_BTN_H, g_ui.prompts[i], COL_TXT);
    }
}

static void kv(int y, const char *k, const char *v, uint16_t col)
{
    gfx_text(6, y, k, -1, COL_DIM, 1);
    char buf[64];
    gfx_to_latin1(v, buf, sizeof(buf));
    buf[(DISP_W - 6 - 80) / GFX_FONT_W] = '\0';
    gfx_text(80, y, buf, -1, col, 1);
}

static void render_status(void)
{
    char v[96];
    int y = UI_CONTENT_Y + 2;
    const int dy = 16;

    wifi_ap_record_t ap;
    if (wifi_manager_is_connected() && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        snprintf(v, sizeof(v), "%.24s %d dBm", (const char *)ap.ssid, ap.rssi);
        kv(y, "Wi-Fi", v, COL_OK);
        y += dy;
        kv(y, "IP", wifi_manager_get_ip(), COL_TXT);
    } else {
        kv(y, "Wi-Fi", "not connected", COL_ERR);
        y += dy;
        kv(y, "IP", "-", COL_DIM);
    }
    y += dy;

    snprintf(v, sizeof(v), "%s / %s", llm_provider_name(), llm_model_name());
    kv(y, "AI", v, COL_TXT);
    y += dy;
    kv(y, "AI key", llm_has_api_key() ? "set" : "missing: set_api_key", llm_has_api_key() ? COL_OK : COL_WARN);
    y += dy;
    kv(y, "Telegram", telegram_has_token() ? "on" : "off: set_tg_token", telegram_has_token() ? COL_OK : COL_DIM);
    y += dy;

    char ap_ssid[32];
    ap_name(ap_ssid, sizeof(ap_ssid));
    snprintf(v, sizeof(v), "%s -> 192.168.4.1", ap_ssid);
    kv(y, "Setup", v, COL_TXT);
    y += dy;

    snprintf(v, sizeof(v), "%uK int, %uK psram free",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    kv(y, "Memory", v, COL_TXT);
    y += dy;

    int64_t up = esp_timer_get_time() / 1000000;
    snprintf(v, sizeof(v), "%dd %02dh %02dm", (int)(up / 86400), (int)(up / 3600 % 24), (int)(up / 60 % 60));
    kv(y, "Uptime", v, COL_TXT);

    snprintf(v, sizeof(v), "Brightness %u%%", g_ui.brightness);
    button(8, STATUS_BTN_Y, STATUS_BTN_W, STATUS_BTN_H, v, COL_TXT);
    button(DISP_W - 8 - STATUS_BTN_W, STATUS_BTN_Y, STATUS_BTN_W, STATUS_BTN_H, "Calibrate touch", COL_TXT);
}

static void render_setup(void)
{
    char ap_ssid[32];
    ap_name(ap_ssid, sizeof(ap_ssid));
    gfx_text_center(DISP_W / 2, 30, "Wi-Fi setup", COL_ACC, 2);
    gfx_text(16, 78, "1. On your phone, join Wi-Fi:", -1, COL_TXT, 1);
    gfx_text_center(DISP_W / 2, 98, ap_ssid, COL_WARN, 2);
    gfx_text(16, 142, "2. Open http://192.168.4.1", -1, COL_TXT, 1);
    gfx_text(16, 162, "3. Enter your Wi-Fi details.", -1, COL_TXT, 1);
    gfx_text(16, 194, "The board restarts when done.", -1, COL_DIM, 1);
}

static void render_boot(void)
{
    gfx_text_center(DISP_W / 2, 80, "MimiClaw", COL_ACC, 3);
    gfx_text_center(DISP_W / 2, 150, "Connecting to Wi-Fi...", COL_DIM, 1);
}

void pages_render(void)
{
    gfx_fill(COL_BG);
    render_bar();
    switch (g_ui.mode) {
    case DISP_MODE_BOOT:  render_boot(); break;
    case DISP_MODE_SETUP: render_setup(); break;
    case DISP_MODE_READY:
        if (g_ui.tab == TAB_CHAT) render_chat();
        else if (g_ui.tab == TAB_ASK) render_ask();
        else render_status();
        render_tabs();
        break;
    }
    display_hw_flush(gfx_fb());
}

void pages_render_calibration(int step, const char *msg)
{
    static const int px[3] = { 30, 290, 30 }, py[3] = { 30, 30, 210 };
    gfx_fill(COL_BG);
    gfx_text_center(DISP_W / 2, 90, "Touch calibration", COL_ACC, 1);
    gfx_text_center(DISP_W / 2, 116, msg, COL_TXT, 1);
    if (step >= 0 && step < 3) {
        gfx_rect(px[step] - 12, py[step], 25, 1, COL_WARN);
        gfx_rect(px[step], py[step] - 12, 1, 25, COL_WARN);
        gfx_frame(px[step] - 4, py[step] - 4, 9, 9, COL_WARN);
    }
    display_hw_flush(gfx_fb());
}
