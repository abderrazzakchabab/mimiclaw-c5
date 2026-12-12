#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "sdkconfig.h"

typedef enum {
    DISP_MODE_BOOT,   /* starting up / connecting to Wi-Fi */
    DISP_MODE_SETUP,  /* no Wi-Fi: captive setup portal is running */
    DISP_MODE_READY,  /* connected, agent running */
} disp_mode_t;

#if CONFIG_MIMI_DISPLAY_NM_CYD_C5

/* Bring up the screen and start the UI task. Safe to call before Wi-Fi. */
esp_err_t display_ui_start(void);
/* Register the screen's serial console commands (after serial_cli_init). */
void display_ui_register_cli(void);
void display_ui_set_mode(disp_mode_t mode);
/* Mirror a bus message on screen. Called before the bus takes ownership of
 * the text, so it copies what it needs. */
void display_ui_on_message(const char *channel, const char *text, bool inbound);

#else

static inline esp_err_t display_ui_start(void) { return ESP_OK; }
static inline void display_ui_register_cli(void) {}
static inline void display_ui_set_mode(disp_mode_t mode) { (void)mode; }
static inline void display_ui_on_message(const char *channel, const char *text, bool inbound)
{
    (void)channel; (void)text; (void)inbound;
}

#endif
