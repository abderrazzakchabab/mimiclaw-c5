#include "weather.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_http_client.h"
#include "esp_console.h"
#include "cJSON.h"
#include "mimi_config.h"

static const char *TAG = "weather";

#define WEATHER_FILE     MIMI_SPIFFS_CONFIG_DIR "/weather.json"
#define REFRESH_OK_MS    (30 * 60 * 1000)
#define REFRESH_FAIL_MS  (2 * 60 * 1000)
#define HTTP_BUF         4096
#define TASK_STACK       (5 * 1024)
#define IP_LOOKUP_US     (12LL * 3600 * 1000000)   /* re-check the public IP twice a day */

typedef struct {
    char name[32];
    float lat, lon;
    bool auto_loc;                     /* follow the public IP's location */
} location_t;

static SemaphoreHandle_t s_lock;
static TaskHandle_t s_task;
static weather_t s_data;
static location_t s_loc = { "Zurich", 47.3769f, 8.5417f, true };
static int64_t s_ip_at;                /* last IP lookup, 0 = never */
static volatile bool s_ip_now;         /* console asked for a lookup */
static char s_geo_query[64];           /* pending city lookup from the console */

/* ── helpers ──────────────────────────────────────────────────────── */

static void load_location(void)
{
    FILE *f = fopen(WEATHER_FILE, "r");
    if (!f) return;
    char buf[256];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    cJSON *root = cJSON_Parse(buf);
    if (!root) return;
    cJSON *name = cJSON_GetObjectItem(root, "name");
    cJSON *lat = cJSON_GetObjectItem(root, "lat");
    cJSON *lon = cJSON_GetObjectItem(root, "lon");
    cJSON *autol = cJSON_GetObjectItem(root, "auto");
    s_loc.auto_loc = cJSON_IsBool(autol) ? cJSON_IsTrue(autol) : false;
    if (cJSON_IsNumber(lat) && cJSON_IsNumber(lon)) {
        s_loc.lat = (float)lat->valuedouble;
        s_loc.lon = (float)lon->valuedouble;
        snprintf(s_loc.name, sizeof(s_loc.name), "%s",
                 cJSON_IsString(name) ? name->valuestring : "Here");
    }
    cJSON_Delete(root);
}

static void save_location(void)
{
    FILE *f = fopen(WEATHER_FILE, "w");
    if (!f) {
        ESP_LOGW(TAG, "cannot write %s", WEATHER_FILE);
        return;
    }
    fprintf(f, "{\"name\":\"%s\",\"lat\":%.4f,\"lon\":%.4f,\"auto\":%s}\n",
            s_loc.name, s_loc.lat, s_loc.lon, s_loc.auto_loc ? "true" : "false");
    fclose(f);
}

/* GET url into buf (NUL-terminated). Returns bytes read or -1. */
static int http_get(const char *url, char *buf, int cap)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .buffer_size = 1024,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    int total = -1;
    if (esp_http_client_open(c, 0) == ESP_OK) {
        esp_http_client_fetch_headers(c);
        int status = esp_http_client_get_status_code(c);
        total = 0;
        while (total < cap - 1) {
            int r = esp_http_client_read(c, buf + total, cap - 1 - total);
            if (r <= 0) break;
            total += r;
        }
        buf[total] = '\0';
        if (status != 200) {
            ESP_LOGW(TAG, "HTTP %d from %.60s", status, url);
            total = -1;
        }
    }
    esp_http_client_cleanup(c);
    return total;
}

static void url_encode(const char *in, char *out, size_t n)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; *in && o + 4 < n; in++) {
        unsigned char ch = (unsigned char)*in;
        if (isalnum(ch) || ch == '-' || ch == '.' || ch == '_') {
            out[o++] = (char)ch;
        } else {
            out[o++] = '%';
            out[o++] = hex[ch >> 4];
            out[o++] = hex[ch & 15];
        }
    }
    out[o] = '\0';
}

static float num(cJSON *obj, const char *key, float dflt)
{
    cJSON *v = cJSON_GetObjectItem(obj, key);
    return cJSON_IsNumber(v) ? (float)v->valuedouble : dflt;
}

/* ── fetching ─────────────────────────────────────────────────────── */

static void set_error(const char *msg)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    snprintf(s_data.error, sizeof(s_data.error), "%s", msg);
    xSemaphoreGive(s_lock);
}

/* Look a place up by name. Fills lat/lon and a "City, CC" label. */
static bool geocode_lookup(const char *query, char *buf, float *lat, float *lon, char *label, size_t n)
{
    char enc[128], url[256];
    url_encode(query, enc, sizeof(enc));
    snprintf(url, sizeof(url),
             "http://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=%s", enc);
    if (http_get(url, buf, HTTP_BUF) < 0) return false;
    cJSON *root = cJSON_Parse(buf);
    cJSON *res = root ? cJSON_GetArrayItem(cJSON_GetObjectItem(root, "results"), 0) : NULL;
    if (res) {
        cJSON *name = cJSON_GetObjectItem(res, "name");
        cJSON *country = cJSON_GetObjectItem(res, "country_code");
        *lat = num(res, "latitude", 0);
        *lon = num(res, "longitude", 0);
        snprintf(label, n, "%s%s%s", cJSON_IsString(name) ? name->valuestring : query,
                 cJSON_IsString(country) ? ", " : "", cJSON_IsString(country) ? country->valuestring : "");
    }
    cJSON_Delete(root);
    return res != NULL;
}

static bool geocode(const char *query, char *buf)
{
    char enc[128], url[256];
    url_encode(query, enc, sizeof(enc));
    snprintf(url, sizeof(url),
             "http://geocoding-api.open-meteo.com/v1/search?count=1&language=en&format=json&name=%s", enc);
    if (http_get(url, buf, HTTP_BUF) < 0) {
        printf("weather: city lookup failed (network)\n");
        return false;
    }
    cJSON *root = cJSON_Parse(buf);
    cJSON *res = root ? cJSON_GetArrayItem(cJSON_GetObjectItem(root, "results"), 0) : NULL;
    bool ok = false;
    if (res) {
        cJSON *name = cJSON_GetObjectItem(res, "name");
        cJSON *country = cJSON_GetObjectItem(res, "country_code");
        s_loc.lat = num(res, "latitude", s_loc.lat);
        s_loc.lon = num(res, "longitude", s_loc.lon);
        snprintf(s_loc.name, sizeof(s_loc.name), "%s", cJSON_IsString(name) ? name->valuestring : query);
        printf("weather: location set to %s%s%s (%.4f, %.4f)\n", s_loc.name,
               cJSON_IsString(country) ? ", " : "", cJSON_IsString(country) ? country->valuestring : "",
               s_loc.lat, s_loc.lon);
        s_loc.auto_loc = false;
        save_location();
        ok = true;
    } else {
        printf("weather: no place found for \"%s\"\n", query);
    }
    cJSON_Delete(root);
    return ok;
}

/* Approximate location of the board's public IP (city level) from
 * ip-api.com: free, no key, plain HTTP. Sends only the request itself. */
static bool ip_locate(char *buf)
{
    if (http_get("http://ip-api.com/json/?fields=status,message,city,countryCode,lat,lon",
                 buf, HTTP_BUF) < 0) {
        ESP_LOGW(TAG, "IP location lookup failed");
        return false;
    }
    cJSON *root = cJSON_Parse(buf);
    cJSON *status = root ? cJSON_GetObjectItem(root, "status") : NULL;
    bool ok = cJSON_IsString(status) && strcmp(status->valuestring, "success") == 0;
    if (ok) {
        cJSON *city = cJSON_GetObjectItem(root, "city");
        cJSON *cc = cJSON_GetObjectItem(root, "countryCode");
        s_loc.lat = num(root, "lat", s_loc.lat);
        s_loc.lon = num(root, "lon", s_loc.lon);
        snprintf(s_loc.name, sizeof(s_loc.name), "%s", cJSON_IsString(city) ? city->valuestring : "Here");
        ESP_LOGI(TAG, "location from public IP: %s, %s (%.3f, %.3f)", s_loc.name,
                 cJSON_IsString(cc) ? cc->valuestring : "?", s_loc.lat, s_loc.lon);
        save_location();
    } else {
        cJSON *msg = root ? cJSON_GetObjectItem(root, "message") : NULL;
        ESP_LOGW(TAG, "IP location: %s", cJSON_IsString(msg) ? msg->valuestring : "bad reply");
    }
    cJSON_Delete(root);
    return ok;
}

static bool fetch(char *buf)
{
    char url[384];
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min"
             "&timezone=auto&forecast_days=%d",
             s_loc.lat, s_loc.lon, WEATHER_DAYS);
    if (http_get(url, buf, HTTP_BUF) < 0) {
        set_error("no connection to open-meteo");
        return false;
    }
    cJSON *root = cJSON_Parse(buf);
    cJSON *cur = root ? cJSON_GetObjectItem(root, "current") : NULL;
    cJSON *daily = root ? cJSON_GetObjectItem(root, "daily") : NULL;
    if (!cur || !daily) {
        cJSON_Delete(root);
        set_error("bad weather data");
        return false;
    }
    weather_t w = { 0 };
    w.valid = true;
    snprintf(w.place, sizeof(w.place), "%s", s_loc.name);
    w.temp = num(cur, "temperature_2m", 0);
    w.code = (int)num(cur, "weather_code", 0);
    w.is_day = num(cur, "is_day", 1) != 0;
    w.humidity = (int)num(cur, "relative_humidity_2m", 0);
    w.wind = num(cur, "wind_speed_10m", 0);
    cJSON *tmax = cJSON_GetObjectItem(daily, "temperature_2m_max");
    cJSON *tmin = cJSON_GetObjectItem(daily, "temperature_2m_min");
    cJSON *dcode = cJSON_GetObjectItem(daily, "weather_code");
    for (int i = 0; i < WEATHER_DAYS; i++) {
        cJSON *a = cJSON_GetArrayItem(tmax, i), *b = cJSON_GetArrayItem(tmin, i), *c = cJSON_GetArrayItem(dcode, i);
        w.tmax[i] = cJSON_IsNumber(a) ? (float)a->valuedouble : 0;
        w.tmin[i] = cJSON_IsNumber(b) ? (float)b->valuedouble : 0;
        w.dcode[i] = cJSON_IsNumber(c) ? c->valueint : -1;
    }
    w.updated = time(NULL);
    cJSON_Delete(root);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_data = w;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "%s: %.1f C, %s", w.place, w.temp, weather_text(w.code));
    return true;
}

static void weather_task(void *arg)
{
    char *buf = heap_caps_malloc(HTTP_BUF, MALLOC_CAP_SPIRAM);
    if (!buf) {
        ESP_LOGE(TAG, "no memory");
        vTaskDelete(NULL);
        return;
    }
    load_location();
    vTaskDelay(pdMS_TO_TICKS(3000));    /* let Wi-Fi and DNS settle */
    for (;;) {
        if (s_geo_query[0]) {
            char q[sizeof(s_geo_query)];
            snprintf(q, sizeof(q), "%s", s_geo_query);
            s_geo_query[0] = '\0';
            geocode(q, buf);
        }
        int64_t now = esp_timer_get_time();
        if (s_loc.auto_loc && (s_ip_now || !s_ip_at || now - s_ip_at > IP_LOOKUP_US)) {
            s_ip_now = false;
            if (ip_locate(buf)) s_ip_at = now;
        }
        bool ok = fetch(buf);
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ok ? REFRESH_OK_MS : REFRESH_FAIL_MS));
    }
}

/* ── public API ───────────────────────────────────────────────────── */

void weather_start(void)
{
    if (s_task) return;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (xTaskCreate(weather_task, "weather", TASK_STACK, NULL, 3, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
        s_task = NULL;
    }
}

void weather_get(weather_t *out)
{
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_data;
    xSemaphoreGive(s_lock);
}

void weather_refresh(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

const char *weather_text(int code)
{
    switch (code) {
    case 0: return "Clear";
    case 1: return "Mainly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: return "Light snow";
    case 73: return "Snow";
    case 75: return "Heavy snow";
    case 77: return "Snow grains";
    case 80: case 81: case 82: return "Rain showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorm";
    case 96: case 99: return "Thunder, hail";
    default: return "-";
    }
}

/* ── agent tool: get_weather ──────────────────────────────────────── */

static esp_err_t forecast_text(float lat, float lon, const char *place, int days,
                               char *buf, char *out, size_t n)
{
    char url[448];
    snprintf(url, sizeof(url),
             "http://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=temperature_2m,apparent_temperature,relative_humidity_2m,weather_code,wind_speed_10m,is_day"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_sum,"
             "precipitation_probability_max,sunrise,sunset"
             "&timezone=auto&forecast_days=%d",
             lat, lon, days);
    if (http_get(url, buf, HTTP_BUF) < 0) {
        snprintf(out, n, "Error: could not reach the weather service (open-meteo.com).");
        return ESP_FAIL;
    }
    cJSON *root = cJSON_Parse(buf);
    cJSON *cur = root ? cJSON_GetObjectItem(root, "current") : NULL;
    cJSON *daily = root ? cJSON_GetObjectItem(root, "daily") : NULL;
    if (!cur || !daily) {
        cJSON_Delete(root);
        snprintf(out, n, "Error: unexpected reply from the weather service.");
        return ESP_FAIL;
    }
    cJSON *tz = cJSON_GetObjectItem(root, "timezone");
    cJSON *ctime = cJSON_GetObjectItem(cur, "time");
    size_t o = 0;
    o += snprintf(out + o, n - o, "Weather for %s (%.2f, %.2f), timezone %s\n", place, lat, lon,
                  cJSON_IsString(tz) ? tz->valuestring : "?");
    o += snprintf(out + o, n - o, "Now (%s): %.1f C (feels %.1f C), %s, humidity %d%%, wind %.0f km/h, %s\n",
                  cJSON_IsString(ctime) ? ctime->valuestring : "-",
                  num(cur, "temperature_2m", 0), num(cur, "apparent_temperature", 0),
                  weather_text((int)num(cur, "weather_code", -1)), (int)num(cur, "relative_humidity_2m", 0),
                  num(cur, "wind_speed_10m", 0), num(cur, "is_day", 1) ? "day" : "night");
    cJSON *date = cJSON_GetObjectItem(daily, "time");
    cJSON *code = cJSON_GetObjectItem(daily, "weather_code");
    cJSON *tmax = cJSON_GetObjectItem(daily, "temperature_2m_max");
    cJSON *tmin = cJSON_GetObjectItem(daily, "temperature_2m_min");
    cJSON *rain = cJSON_GetObjectItem(daily, "precipitation_sum");
    cJSON *prob = cJSON_GetObjectItem(daily, "precipitation_probability_max");
    cJSON *rise = cJSON_GetObjectItem(daily, "sunrise");
    cJSON *set = cJSON_GetObjectItem(daily, "sunset");
    for (int i = 0; i < days && o < n - 1; i++) {
        cJSON *d = cJSON_GetArrayItem(date, i), *r = cJSON_GetArrayItem(rise, i), *s = cJSON_GetArrayItem(set, i);
        cJSON *c = cJSON_GetArrayItem(code, i), *hi = cJSON_GetArrayItem(tmax, i), *lo = cJSON_GetArrayItem(tmin, i);
        cJSON *p = cJSON_GetArrayItem(rain, i), *pp = cJSON_GetArrayItem(prob, i);
        const char *rs = cJSON_IsString(r) ? r->valuestring : "", *ss = cJSON_IsString(s) ? s->valuestring : "";
        o += snprintf(out + o, n - o,
                      "%s: %s, %.0f..%.0f C, precipitation %.1f mm (%d%% chance), sunrise %s, sunset %s\n",
                      cJSON_IsString(d) ? d->valuestring : "?",
                      weather_text(cJSON_IsNumber(c) ? c->valueint : -1),
                      cJSON_IsNumber(lo) ? lo->valuedouble : 0, cJSON_IsNumber(hi) ? hi->valuedouble : 0,
                      cJSON_IsNumber(p) ? p->valuedouble : 0, cJSON_IsNumber(pp) ? pp->valueint : 0,
                      strlen(rs) > 11 ? rs + 11 : rs, strlen(ss) > 11 ? ss + 11 : ss);
    }
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t weather_tool_execute(const char *input_json, char *output, size_t output_size)
{
    char location[64] = "";
    int days = 3;
    cJSON *in = cJSON_Parse(input_json ? input_json : "{}");
    if (in) {
        cJSON *l = cJSON_GetObjectItem(in, "location");
        cJSON *d = cJSON_GetObjectItem(in, "days");
        if (cJSON_IsString(l)) snprintf(location, sizeof(location), "%s", l->valuestring);
        if (cJSON_IsNumber(d)) days = d->valueint;
        cJSON_Delete(in);
    }
    if (days < 1) days = 1;
    if (days > 7) days = 7;

    char *buf = heap_caps_malloc(HTTP_BUF, MALLOC_CAP_SPIRAM);
    if (!buf) {
        snprintf(output, output_size, "Error: out of memory");
        return ESP_ERR_NO_MEM;
    }
    float lat = 0, lon = 0;
    char place[96] = "";
    esp_err_t err = ESP_OK;
    if (location[0]) {
        if (!geocode_lookup(location, buf, &lat, &lon, place, sizeof(place))) {
            snprintf(output, output_size, "Error: no place found for \"%s\". Try a bigger nearby city.", location);
            err = ESP_ERR_NOT_FOUND;
        }
    } else {
        if (!s_task) load_location();               /* display not running: read the saved place */
        lat = s_loc.lat;
        lon = s_loc.lon;
        snprintf(place, sizeof(place), "%s (the user's location, %s)", s_loc.name,
                 s_loc.auto_loc ? "from public IP" : "set by the user");
    }
    if (err == ESP_OK) err = forecast_text(lat, lon, place, days, buf, output, output_size);
    free(buf);
    return err;
}

/* ── console ──────────────────────────────────────────────────────── */

static int cmd_weather(int argc, char **argv)
{
    weather_t w;
    weather_get(&w);
    printf("location: %s (%.4f, %.4f), %s\n", s_loc.name, s_loc.lat, s_loc.lon,
           s_loc.auto_loc ? "automatic from public IP" : "set by hand");
    if (w.valid) {
        printf("now: %.1f C, %s, humidity %d%%, wind %.0f km/h\n", w.temp, weather_text(w.code), w.humidity, w.wind);
        for (int i = 0; i < WEATHER_DAYS; i++) {
            printf("day %d: %.0f / %.0f C, %s\n", i, w.tmax[i], w.tmin[i], weather_text(w.dcode[i]));
        }
    }
    if (w.error[0]) printf("last error: %s\n", w.error);
    weather_refresh();
    printf("refreshing...\n");
    return 0;
}

static int cmd_weather_loc(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: weather_loc auto | <city name> | <lat> <lon> [name]\n");
        return 1;
    }
    if (argc == 2 && strcmp(argv[1], "auto") == 0) {
        s_loc.auto_loc = true;
        s_ip_now = true;
        save_location();
        printf("weather: location will follow the public IP\n");
        weather_refresh();
        return 0;
    }
    char *end1, *end2;
    float lat = argc >= 3 ? strtof(argv[1], &end1) : 0;
    float lon = argc >= 3 ? strtof(argv[2], &end2) : 0;
    if (argc >= 3 && *end1 == '\0' && *end2 == '\0' && lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180) {
        s_loc.lat = lat;
        s_loc.lon = lon;
        snprintf(s_loc.name, sizeof(s_loc.name), "%s", argc >= 4 ? argv[3] : "Here");
        s_loc.auto_loc = false;
        save_location();
        printf("weather: location set to %s (%.4f, %.4f)\n", s_loc.name, lat, lon);
    } else {
        /* join the words into one city query; the task looks it up */
        size_t o = 0;
        for (int i = 1; i < argc && o < sizeof(s_geo_query) - 2; i++) {
            o += snprintf(s_geo_query + o, sizeof(s_geo_query) - o, "%s%s", i > 1 ? " " : "", argv[i]);
        }
        printf("weather: looking up \"%s\"...\n", s_geo_query);
    }
    weather_refresh();
    return 0;
}

void weather_register_cli(void)
{
    const esp_console_cmd_t w = {
        .command = "weather", .help = "Show the Home-tab weather and refresh it", .func = &cmd_weather,
    };
    esp_console_cmd_register(&w);
    const esp_console_cmd_t l = {
        .command = "weather_loc",
        .help = "Weather location: weather_loc auto | <city> | <lat> <lon> [name]",
        .func = &cmd_weather_loc,
    };
    esp_console_cmd_register(&l);
}
