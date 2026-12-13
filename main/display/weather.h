#pragma once

/* Current weather and a 3-day forecast for the Home tab, from Open-Meteo
 * (free, no API key). Fetched every 30 minutes over plain HTTP: the data is
 * public and HTTP avoids a TLS handshake in the C5's scarce internal RAM.
 * The location follows the board's public IP (ip-api.com) unless set by
 * hand; it is kept in /spiffs/config/weather.json. */

#include <stdbool.h>
#include <time.h>
#include <stddef.h>
#include "esp_err.h"

#define WEATHER_DAYS 3

typedef struct {
    bool valid;
    char place[32];
    float temp;            /* deg C */
    int code;              /* WMO weather code */
    bool is_day;
    int humidity;          /* % */
    float wind;            /* km/h */
    float tmax[WEATHER_DAYS], tmin[WEATHER_DAYS];
    int dcode[WEATHER_DAYS];
    time_t updated;        /* 0 = never */
    char error[48];        /* last failure, "" if none */
} weather_t;

/* Start the background fetch task (once Wi-Fi is up). Safe to call twice. */
void weather_start(void);
/* Copy the latest data. */
void weather_get(weather_t *out);
/* Ask for a refresh now. */
void weather_refresh(void);
/* Short English description of a WMO code, e.g. "Partly cloudy". */
const char *weather_text(int code);
/* Agent tool "get_weather": {"location"?: city, "days"?: 1-7}. With no
 * location it uses the board's own (IP-based or user-set) location. */
esp_err_t weather_tool_execute(const char *input_json, char *output, size_t output_size);
/* Console: weather, weather_loc auto | <city> | <lat> <lon> [name]. */
void weather_register_cli(void);
