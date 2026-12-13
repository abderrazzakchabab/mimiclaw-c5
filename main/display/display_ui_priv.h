#pragma once

/* State shared between the UI task (display_ui.c) and the page renderers
 * (display_pages.c). Entries are guarded by ui_lock()/ui_unlock(). */

#include <stdbool.h>
#include <stdint.h>
#include "display_ui.h"

#define UI_BAR_H        20
#define UI_TAB_Y        206
#define UI_TAB_H        (240 - UI_TAB_Y)
#define UI_CONTENT_Y    (UI_BAR_H + 2)
#define UI_CONTENT_H    (UI_TAB_Y - UI_CONTENT_Y)
#define UI_CHAT_COLS    38                       /* 304 px of text, 8 px scrollbar */
#define UI_CHAT_ROWS    (UI_CONTENT_H / 16)

#define UI_MAX_ENTRIES  16
#define UI_ENTRY_MAX    2000
#define UI_MAX_PROMPTS  4
#define UI_PROMPT_MAX   120

typedef enum { TAB_HOME, TAB_CHAT, TAB_ASK, TAB_STATUS, TAB_COUNT } ui_tab_t;
typedef enum { ENTRY_USER, ENTRY_MIMI } entry_kind_t;

typedef struct {
    entry_kind_t kind;
    char *text;                                  /* Latin-1, PSRAM */
} ui_entry_t;

typedef struct {
    disp_mode_t mode;
    ui_tab_t tab;
    int scroll;                                  /* chat lines scrolled up from the bottom */
    int chat_total_lines;                        /* set by the chat renderer */
    bool busy;                                   /* agent is working on a turn */
    int64_t busy_since_us;
    uint8_t brightness;                          /* percent */
    char prompts[UI_MAX_PROMPTS][UI_PROMPT_MAX];
    int prompt_count;
    ui_entry_t entries[UI_MAX_ENTRIES];          /* ring buffer */
    int entry_head;                              /* next write slot */
    int entry_count;
} ui_state_t;

extern ui_state_t g_ui;

void ui_lock(void);
void ui_unlock(void);
/* i = 0 is the oldest entry. Caller holds the lock. */
const ui_entry_t *ui_entry(int i);

/* Page geometry shared by renderer and touch handling. */
#define ASK_BTN_W  148
#define ASK_BTN_H  82
static inline int ask_btn_x(int i) { return 8 + (i % 2) * (ASK_BTN_W + 8); }
static inline int ask_btn_y(int i) { return UI_CONTENT_Y + 6 + (i / 2) * (ASK_BTN_H + 8); }

#define STATUS_BTN_Y  (UI_TAB_Y - 40)
#define STATUS_BTN_H  34
#define STATUS_BTN_W  148

/* display_pages.c */
void pages_render(void);
void pages_render_calibration(int step, const char *msg);

/* Home tab: left column clock/date/weather, right column calendar. */
#define HOME_SPLIT_X  160
#define HOME_WX_Y     104                      /* weather block; tap it to refresh */
