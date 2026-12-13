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
#include "weather.h"

static const char *const TAB_NAMES[TAB_COUNT] = { "Home", "Chat", "Ask", "Status" };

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

/* ── Home: clock, date, weather, month calendar ───────────────────── */

typedef enum { WX_SUN, WX_PART, WX_CLOUD, WX_FOG, WX_RAIN, WX_SNOW, WX_STORM } wx_kind_t;

static wx_kind_t wx_kind(int code)
{
    if (code <= 1) return WX_SUN;
    if (code == 2) return WX_PART;
    if (code == 3) return WX_CLOUD;
    if (code == 45 || code == 48) return WX_FOG;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return WX_SNOW;
    if (code >= 95) return WX_STORM;
    if (code >= 51) return WX_RAIN;
    return WX_CLOUD;
}

#define COL_SUN   GFX_RGB(255, 202, 40)
#define COL_CLOUD GFX_RGB(176, 186, 200)
#define COL_DARKC GFX_RGB(110, 120, 135)
#define COL_RAIN  GFX_RGB(79, 160, 247)

static void draw_cloud(int x, int y, uint16_t c)
{
    gfx_circle(x + 11, y + 20, 7, c);
    gfx_circle(x + 21, y + 15, 9, c);
    gfx_circle(x + 30, y + 21, 6, c);
    gfx_rect(x + 11, y + 21, 20, 7, c);
}

/* A 42x40 icon at (x, y). */
static void draw_weather_icon(int x, int y, int code, bool day)
{
    wx_kind_t k = wx_kind(code);
    if (k == WX_SUN || k == WX_PART) {
        int cx = k == WX_SUN ? x + 21 : x + 30, cy = k == WX_SUN ? y + 18 : y + 10;
        int r = k == WX_SUN ? 9 : 7;
        if (day) {
            for (int i = 0; i < 8; i++) {               /* rays */
                static const int8_t dx[8] = { 0, 1, 1, 1, 0, -1, -1, -1 };
                static const int8_t dy[8] = { -1, -1, 0, 1, 1, 1, 0, -1 };
                int d = r + 4;
                gfx_rect(cx + dx[i] * d - 1, cy + dy[i] * d - 1, 3, 3, COL_SUN);
            }
            gfx_circle(cx, cy, r, COL_SUN);
        } else {                                        /* crescent moon */
            gfx_circle(cx, cy, r, COL_CLOUD);
            gfx_circle(cx + r / 2 + 1, cy - r / 2, r - 1, COL_BG);
        }
        if (k == WX_PART) draw_cloud(x - 2, y + 12, COL_CLOUD);
        return;
    }
    if (k == WX_FOG) {
        for (int i = 0; i < 4; i++) gfx_rect(x + 4 + (i % 2) * 4, y + 10 + i * 6, 32, 3, COL_CLOUD);
        return;
    }
    draw_cloud(x, y, k == WX_STORM ? COL_DARKC : COL_CLOUD);
    if (k == WX_RAIN) {
        for (int i = 0; i < 4; i++) gfx_rect(x + 10 + i * 6, y + 31 + (i % 2) * 2, 2, 6, COL_RAIN);
    } else if (k == WX_SNOW) {
        for (int i = 0; i < 4; i++) gfx_rect(x + 10 + i * 6, y + 31 + (i % 2) * 3, 3, 3, COL_TXT);
    } else if (k == WX_STORM) {                         /* lightning bolt */
        gfx_rect(x + 20, y + 28, 3, 4, COL_SUN);
        gfx_rect(x + 17, y + 31, 3, 4, COL_SUN);
        gfx_rect(x + 20, y + 34, 3, 4, COL_SUN);
    }
}

static void deg(char *out, size_t n, float t)
{
    snprintf(out, n, "%d\xB0", (int)(t < 0 ? t - 0.5f : t + 0.5f));
}

static void render_home_weather(int y)
{
    weather_t w;
    weather_get(&w);
    const int cx = HOME_SPLIT_X / 2;
    if (!w.valid) {
        gfx_text_center(cx, y + 14, "Weather", COL_DIM, 1);
        gfx_text_center(cx, y + 34, w.error[0] ? "unavailable" : "loading...", COL_DIM, 1);
        if (w.error[0]) gfx_text_center(cx, y + 54, "tap to retry", COL_DIM, 1);
        return;
    }
    char t[16], hi[12], lo[12], line[40];
    draw_weather_icon(6, y, w.code, w.is_day);
    deg(t, sizeof(t), w.temp);
    gfx_text(52, y + 4, t, -1, COL_TXT, 2);
    deg(hi, sizeof(hi), w.tmax[0]);
    deg(lo, sizeof(lo), w.tmin[0]);
    snprintf(line, sizeof(line), "H %s", hi);
    gfx_text(110, y + 2, line, -1, COL_WARN, 1);
    snprintf(line, sizeof(line), "L %s", lo);
    gfx_text(110, y + 20, line, -1, COL_ACC, 1);

    gfx_text_center(cx, y + 42, weather_text(w.code), COL_TXT, 1);
    snprintf(line, sizeof(line), "%.12s %.0fkm/h", w.place, w.wind);
    gfx_text_center(cx, y + 60, line, COL_DIM, 1);

    /* next two days */
    time_t now = time(NULL);
    for (int i = 1; i < WEATHER_DAYS && i <= 2; i++) {
        struct tm tm;
        time_t d = now + i * 86400;
        localtime_r(&d, &tm);
        char day[4];
        strftime(day, sizeof(day), "%a", &tm);
        day[2] = '\0';                                  /* "Mo" */
        deg(hi, sizeof(hi), w.tmax[i]);
        deg(lo, sizeof(lo), w.tmin[i]);
        snprintf(line, sizeof(line), "%s %s/%s", day, hi, lo);
        int x = 4 + (i - 1) * 78;
        gfx_text(x, y + 80, line, -1, COL_DIM, 1);
    }
}

static int days_in_month(int year, int mon /* 0-11 */)
{
    static const uint8_t d[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return d[mon] + (mon == 1 && leap);
}

static void render_calendar(const struct tm *now)
{
    const int x0 = HOME_SPLIT_X + 6, cell_w = 21, row_h = 21;
    char title[24];
    strftime(title, sizeof(title), "%B %Y", now);
    gfx_text_center(x0 + 7 * cell_w / 2, UI_CONTENT_Y + 4, title, COL_ACC, 1);

    static const char *const wd[7] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    int y = UI_CONTENT_Y + 24;
    for (int i = 0; i < 7; i++) {
        gfx_text(x0 + i * cell_w + 2, y, wd[i], -1, i >= 5 ? COL_WARN : COL_DIM, 1);
    }
    gfx_rect(x0, y + 17, 7 * cell_w, 1, COL_BTN_HI);

    struct tm first = *now;
    first.tm_mday = 1;
    mktime(&first);                                     /* fills tm_wday */
    int col = (first.tm_wday + 6) % 7;                  /* Monday first */
    int days = days_in_month(now->tm_year + 1900, now->tm_mon);
    y += 22;
    for (int day = 1; day <= days; day++) {
        char s[12];
        snprintf(s, sizeof(s), "%2d", day);
        int cx = x0 + col * cell_w;
        bool today = day == now->tm_mday;
        if (today) gfx_rect(cx - 1, y - 2, cell_w - 1, row_h - 1, COL_ACC);
        uint16_t fg = today ? COL_BG : col >= 5 ? COL_WARN : COL_TXT;
        gfx_text(cx + 2, y, s, 2, fg, 1);
        if (++col == 7) {
            col = 0;
            y += row_h;
        }
    }
}

static void render_home(void)
{
    const int cx = HOME_SPLIT_X / 2;
    time_t now = time(NULL);
    gfx_rect(HOME_SPLIT_X, UI_CONTENT_Y + 2, 1, UI_CONTENT_H - 4, COL_BTN_HI);
    if (now < 1700000000) {                             /* no NTP time yet */
        gfx_text_center(cx, UI_CONTENT_Y + 8, "--:--", COL_DIM, 3);
        gfx_text_center(cx, UI_CONTENT_Y + 58, "waiting for time", COL_DIM, 1);
    } else {
        struct tm tm;
        localtime_r(&now, &tm);
        char clock[8], date[32];
        strftime(clock, sizeof(clock), "%H:%M", &tm);
        gfx_text_center(cx, UI_CONTENT_Y + 6, clock, COL_TXT, 3);
        strftime(date, sizeof(date), "%a %e %b %Y", &tm);
        gfx_text_center(cx, UI_CONTENT_Y + 58, date, COL_ACC, 1);
        render_calendar(&tm);
    }
    gfx_rect(8, HOME_WX_Y - 6, HOME_SPLIT_X - 16, 1, COL_BTN_HI);
    render_home_weather(HOME_WX_Y);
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
        if (g_ui.tab == TAB_HOME) render_home();
        else if (g_ui.tab == TAB_CHAT) render_chat();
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
