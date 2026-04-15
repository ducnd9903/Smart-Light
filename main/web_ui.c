#include "web_ui.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "driver/ledc.h"

/* ------------------------------------------------------------------ */
/*  Config                                                              */
/* ------------------------------------------------------------------ */
#define TAG             "web_ui"

#define LIGHT_GPIO      2                   /* GPIO for PWM output      */
#define LEDC_TIMER      LEDC_TIMER_0
#define LEDC_MODE       LEDC_LOW_SPEED_MODE
#define LEDC_CHANNEL    LEDC_CHANNEL_0
#define LEDC_DUTY_RES   LEDC_TIMER_8_BIT    /* 0-255                    */
#define LEDC_FREQ_HZ    5000

#define NVS_NAMESPACE   "smart_light"
#define NVS_KEY_SSID    "wifi_ssid"
#define NVS_KEY_PASS    "wifi_pass"

/* Embedded HTML file (built via EMBED_TXTFILES in CMakeLists.txt) */
extern const uint8_t web_ui_html_start[] asm("_binary_web_ui_html_start");
extern const uint8_t web_ui_html_end[]   asm("_binary_web_ui_html_end");

/* ------------------------------------------------------------------ */
/*  State                                                               */
/* ------------------------------------------------------------------ */
static httpd_handle_t s_server     = NULL;
static ui_mode_t      s_mode       = UI_MODE_PROVISION;
static bool           s_light_on   = false;
static int            s_brightness = 100;   /* 0-100 % */

/* ------------------------------------------------------------------ */
/*  Light / PWM helpers                                                 */
/* ------------------------------------------------------------------ */
void web_ui_light_init(void)
{
    ledc_timer_config_t timer_cfg = {
        .speed_mode      = LEDC_MODE,
        .timer_num       = LEDC_TIMER,
        .duty_resolution = LEDC_DUTY_RES,
        .freq_hz         = LEDC_FREQ_HZ,
        .clk_cfg         = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_cfg));

    ledc_channel_config_t ch_cfg = {
        .speed_mode = LEDC_MODE,
        .channel    = LEDC_CHANNEL,
        .timer_sel  = LEDC_TIMER,
        .intr_type  = LEDC_INTR_DISABLE,
        .gpio_num   = LIGHT_GPIO,
        .duty       = 0,
        .hpoint     = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_cfg));
    ESP_LOGI(TAG, "LEDC init OK – GPIO %d, %d Hz, 8-bit", LIGHT_GPIO, LEDC_FREQ_HZ);
}

static void apply_light(void)
{
    uint32_t duty = s_light_on ? (uint32_t)(s_brightness * 255 / 100) : 0;
    ledc_set_duty(LEDC_MODE, LEDC_CHANNEL, duty);
    ledc_update_duty(LEDC_MODE, LEDC_CHANNEL);
    ESP_LOGI(TAG, "Light: %s  brightness: %d%%  duty: %lu",
             s_light_on ? "ON" : "OFF", s_brightness, (unsigned long)duty);
}

/* ------------------------------------------------------------------ */
/*  Minimal JSON helpers (avoids cJSON dependency for small payloads)  */
/* ------------------------------------------------------------------ */
static bool json_get_string(const char *json, const char *key,
                             char *out, size_t out_len)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if (*p != '"') return false;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i < out_len - 1) {
        if (*p == '\\') p++;   /* skip escape character */
        out[i++] = *p++;
    }
    out[i] = '\0';
    return (i > 0 || *p == '"');
}

static bool json_get_int(const char *json, const char *key, int *out)
{
    char needle[64];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = strstr(json, needle);
    if (!p) return false;
    p += strlen(needle);
    while (*p == ' ' || *p == ':' || *p == '\t') p++;
    if ((*p < '0' || *p > '9') && *p != '-') return false;
    *out = (int)strtol(p, NULL, 10);
    return true;
}

/* ------------------------------------------------------------------ */
/*  HTTP Handlers                                                       */
/* ------------------------------------------------------------------ */

/* GET / – serve the single-page UI */
static esp_err_t handle_index(httpd_req_t *req)
{
    size_t len = (size_t)(web_ui_html_end - web_ui_html_start);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, (const char *)web_ui_html_start, (ssize_t)len);
    return ESP_OK;
}

/* GET /api/info – return current mode & light state as JSON */
static esp_err_t handle_api_info(httpd_req_t *req)
{
    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"mode\":\"%s\",\"light_on\":%s,\"brightness\":%d}",
             s_mode == UI_MODE_PROVISION ? "provision" : "control",
             s_light_on ? "true" : "false",
             s_brightness);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* Deferred restart – cannot call esp_restart() inside an HTTP handler */
static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

/* POST /api/provision  body: {"ssid":"...","pass":"..."} */
static esp_err_t handle_provision(httpd_req_t *req)
{
    char body[320] = {0};
    int  received  = httpd_req_recv(req, body, sizeof(body) - 1);

    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    body[received] = '\0';

    char ssid[32] = {0};
    char pass[64] = {0};

    if (!json_get_string(body, "ssid", ssid, sizeof(ssid)) || strlen(ssid) == 0) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"SSID kh\\u00f4ng h\\u1ee3p l\\u1ec7\"}");
        return ESP_OK;
    }
    json_get_string(body, "pass", pass, sizeof(pass));

    /* Save credentials to NVS */
    nvs_handle_t nvs;
    esp_err_t    err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        nvs_set_str(nvs, NVS_KEY_SSID, ssid);
        nvs_set_str(nvs, NVS_KEY_PASS, pass);
        nvs_commit(nvs);
        nvs_close(nvs);
        ESP_LOGI(TAG, "Saved WiFi credentials  ssid=\"%s\"", ssid);
    } else {
        ESP_LOGE(TAG, "NVS open failed: %s", esp_err_to_name(err));
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"NVS error\"}");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return ESP_OK;
}

/* POST /api/light/toggle */
static esp_err_t handle_toggle(httpd_req_t *req)
{
    s_light_on = !s_light_on;
    apply_light();

    char buf[64];
    snprintf(buf, sizeof(buf),
             "{\"light_on\":%s,\"brightness\":%d}",
             s_light_on ? "true" : "false", s_brightness);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* POST /api/light/brightness  body: {"brightness":<0-100>} */
static esp_err_t handle_brightness(httpd_req_t *req)
{
    char body[64] = {0};
    int  received = httpd_req_recv(req, body, sizeof(body) - 1);
    if (received <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty body");
        return ESP_FAIL;
    }
    body[received] = '\0';

    int val = s_brightness;
    json_get_int(body, "brightness", &val);
    if (val < 0)   val = 0;
    if (val > 100) val = 100;
    s_brightness = val;
    apply_light();

    char buf[64];
    snprintf(buf, sizeof(buf),
             "{\"light_on\":%s,\"brightness\":%d}",
             s_light_on ? "true" : "false", s_brightness);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, buf);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/*  Server start / stop                                                 */
/* ------------------------------------------------------------------ */
esp_err_t web_ui_start(ui_mode_t mode)
{
    s_mode = mode;

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 8;

    ESP_LOGI(TAG, "Starting HTTP server (mode=%s)",
             mode == UI_MODE_PROVISION ? "provision" : "control");

    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server");
        return ESP_FAIL;
    }

    /* Always register index and info */
    static const httpd_uri_t uri_index = {
        .uri = "/", .method = HTTP_GET, .handler = handle_index
    };
    static const httpd_uri_t uri_info = {
        .uri = "/api/info", .method = HTTP_GET, .handler = handle_api_info
    };
    httpd_register_uri_handler(s_server, &uri_index);
    httpd_register_uri_handler(s_server, &uri_info);

    if (mode == UI_MODE_PROVISION) {
        static const httpd_uri_t uri_prov = {
            .uri = "/api/provision", .method = HTTP_POST, .handler = handle_provision
        };
        httpd_register_uri_handler(s_server, &uri_prov);
    } else {
        static const httpd_uri_t uri_toggle = {
            .uri = "/api/light/toggle", .method = HTTP_POST, .handler = handle_toggle
        };
        static const httpd_uri_t uri_bright = {
            .uri = "/api/light/brightness", .method = HTTP_POST, .handler = handle_brightness
        };
        httpd_register_uri_handler(s_server, &uri_toggle);
        httpd_register_uri_handler(s_server, &uri_bright);
    }

    return ESP_OK;
}

esp_err_t web_ui_stop(void)
{
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;
    }
    return ESP_OK;
}
